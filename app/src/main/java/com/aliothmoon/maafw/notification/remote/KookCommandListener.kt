package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotBridge
import com.aliothmoon.maafw.bot.BotCapabilities
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotTransportMode
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketSession
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.bot.constantTimeEquals
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.pausedAutoProviderIds
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber

/**
 * KOOK Bot WebSocket 双向指令与 CardMessage 快捷按钮监听器（`compress=0`，实现统一 [BotBridge]）。
 *
 * - 严守零静默联网红线：仅在 `kookCommandListenerEnabled == true` 且 Bot Token 非空时连接；
 * - 复用 `bot/` 通用 [BotWebSocketConnector]，彻底消除对 `notification/qqbot/` 的反向依赖；
 * - 优先从 Keystore [NotificationSecretStore] 读取令牌，老用户未迁移前自动无损回落旧 DataStore 字段；
 * - 支持文本/KMarkdown 消息（`type = 1` / `9`）与按钮点击系统事件（`type = 255` + `message_btn_click`）；
 * - 全部回复优先输出 `type = 10` CardMessage，超限时自动回落 `type = 9` KMarkdown。
 */
class KookCommandListener(
    private val httpClient: HttpClientHelper,
    private val wsConnector: BotWebSocketConnector,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
    private val tokenStore: NotificationSecretStore? = null,
) : BotBridge {
    override val platformId: String = BotPlatformIds.KOOK

    override val capabilities: BotCapabilities = BotCapabilities(
        transportMode = BotTransportMode.WEBSOCKET,
        supportsButtons = true,
        supportsProactivePush = true,
        supportsPassiveReply = true,
    )

    private data class Config(
        val botToken: String,
        val ownerTargetId: String,
        val directMessage: Boolean,
        val adminUserId: String,
        val generation: Long,
    )

    private val stateLock = Any()

    @Volatile
    private var lastLoopGeneration: Long = 0L

    private val activeSessionRef = AtomicReference<BotWebSocketSession?>(null)
    private val commandCounter = AtomicLong(0L)
    private val _statusFlow = MutableStateFlow(BotSessionSnapshot(platformId = platformId))
    override val statusFlow: StateFlow<BotSessionSnapshot> = _statusFlow.asStateFlow()

    private val combinedSettingsFlow = combine(
        settingsManager.settings,
        tokenStore?.secretFingerprintFlow ?: flowOf(""),
    ) { settings, _ -> settings }

    private val runner: ReconnectingCommandListenerRunner<NotificationSettings, Config> =
        ReconnectingCommandListenerRunner(
            tag = "KookCommandListener",
            settingsFlow = combinedSettingsFlow,
            appScope = appScope,
            extractConfig = { settings ->
                val gen = runner.stopGeneration
                val enabled = settings.kookCommandListenerEnabled.toPrefBoolean()
                val token = resolveEffectiveToken(settings)
                when {
                    !enabled -> {
                        val idleState = if (platformId in settings.pausedAutoProviderIds() && token.isNotEmpty()) {
                            BotSessionState.PAUSED
                        } else {
                            BotSessionState.DISABLED
                        }
                        publishStateForGen(gen, idleState)
                        null
                    }
                    token.isEmpty() -> {
                        publishStateForGen(gen, BotSessionState.MISSING_CONFIG, errorCode = "token_empty")
                        null
                    }
                    else -> {
                        lastLoopGeneration = gen
                        Config(
                            botToken = token,
                            ownerTargetId = settings.kookTargetId.trim(),
                            directMessage = settings.kookDirectMessage.toPrefBoolean(),
                            adminUserId = settings.kookAdminUserId.trim(),
                            generation = gen,
                        )
                    }
                }
            },
            onLoopStart = { config ->
                lastLoopGeneration = config.generation
                publishStateForGen(config.generation, BotSessionState.CONNECTING)
            },
            onForceClose = { activeSessionRef.getAndSet(null)?.close(1000, "stopped") },
            onCleanup = {
                val cleanupGen = lastLoopGeneration
                val cur = _statusFlow.value.state
                if (cur != BotSessionState.REVOKED &&
                    cur != BotSessionState.ERROR &&
                    cur != BotSessionState.MISSING_CONFIG &&
                    cur != BotSessionState.PAUSED
                ) {
                    publishStateForGen(cleanupGen, BotSessionState.DISABLED)
                }
            },
            onStepStateChanged = { nextState ->
                val stepGen = lastLoopGeneration
                if (nextState == BotSessionState.CONNECTING || _statusFlow.value.state != BotSessionState.REVOKED) {
                    publishStateForGen(stepGen, nextState)
                }
            },
            runStep = ::runGatewayAttempt,
        )

    val running: StateFlow<Boolean> = runner.running

    override fun start() = startWatching()

    fun startWatching() = runner.startWatching()

    override fun disableByUser() {
        runner.disconnectActive()
        synchronized(stateLock) {
            publishStateLocked(BotSessionState.DISABLED)
        }
    }

    override fun stop() {
        runner.stop()
        synchronized(stateLock) {
            publishStateLocked(BotSessionState.DISABLED)
        }
    }

    override fun reconnect() = runner.reconnect()

    private fun resolveEffectiveToken(settings: NotificationSettings): String =
        tokenStore?.readSecretOrNull()?.trim()?.takeIf(String::isNotEmpty)
            ?: settings.kookBotToken.trim()

    private fun publishStateForGen(
        expectedGeneration: Long,
        state: BotSessionState,
        errorCode: String? = null,
        closeCode: Int? = null,
    ) {
        synchronized(stateLock) {
            if (expectedGeneration != runner.stopGeneration) return
            publishStateLocked(state, errorCode, closeCode)
        }
    }

    private fun publishStateLocked(
        state: BotSessionState,
        errorCode: String? = null,
        closeCode: Int? = null,
    ) {
        val clearOldDiagnostics = state == BotSessionState.ONLINE ||
            state == BotSessionState.DISABLED ||
            state == BotSessionState.PAUSED ||
            state == BotSessionState.MISSING_CONFIG ||
            state == BotSessionState.CONNECTING
        _statusFlow.update {
            it.copy(
                state = state,
                errorCode = if (clearOldDiagnostics) errorCode else (errorCode ?: it.errorCode),
                closeCode = if (clearOldDiagnostics) closeCode else (closeCode ?: it.closeCode),
                receivedCommands = commandCounter.get(),
                updatedAtMs = System.currentTimeMillis(),
            )
        }
    }

    private sealed interface GatewayFetchResult {
        data class Ready(val url: String) : GatewayFetchResult
        data class Revoked(val httpCode: Int) : GatewayFetchResult
        data class Transient(val httpCode: Int? = null) : GatewayFetchResult
    }

    private suspend fun runGatewayAttempt(config: Config): ListenerStepOutcome {
        val gatewayUrl = when (val fetched = fetchGatewayUrl(config.botToken)) {
            is GatewayFetchResult.Ready -> fetched.url
            is GatewayFetchResult.Revoked -> {
                publishStateForGen(
                    config.generation,
                    BotSessionState.REVOKED,
                    errorCode = "http_${fetched.httpCode}",
                    closeCode = fetched.httpCode,
                )
                return ListenerStepOutcome.STOP
            }
            is GatewayFetchResult.Transient -> {
                publishStateForGen(
                    config.generation,
                    BotSessionState.RECONNECTING,
                    errorCode = fetched.httpCode?.let { "http_$it" } ?: "gateway_fetch_failed",
                    closeCode = fetched.httpCode,
                )
                return ListenerStepOutcome.RETRY_WITH_BACKOFF
            }
        }
        var pingJob: Job? = null
        var lastSn = 0
        var fatalHelloCode: Int? = null
        val end = runner.awaitWebSocketSession(
            wsConnector = wsConnector,
            wsUrl = gatewayUrl,
            activeSessionRef = activeSessionRef,
            onOpen = { publishStateForGen(config.generation, BotSessionState.ONLINE) },
        ) { text, send, sessionScope ->
            val root = runCatching { json.parseToJsonElement(text).jsonObject }.getOrNull() ?: return@awaitWebSocketSession
            val s = root["s"]?.jsonPrimitive?.intOrNull ?: return@awaitWebSocketSession
            root["sn"]?.jsonPrimitive?.intOrNull?.let { if (it > lastSn) lastSn = it }
            when (s) {
                SIGNAL_HELLO -> {
                    val helloCode = root["d"]?.jsonObject?.get("code")?.jsonPrimitive?.intOrNull
                    if (helloCode != null && helloCode in FATAL_HELLO_CODES) {
                        fatalHelloCode = helloCode
                        activeSessionRef.get()?.close(4004, "hello_auth_failed")
                        return@awaitWebSocketSession
                    }
                    pingJob?.cancel()
                    pingJob = sessionScope.launch {
                        while (isActive) {
                            delay(PING_INTERVAL_MS)
                            val ping = buildJsonObject {
                                put("s", SIGNAL_PING)
                                put("sn", lastSn)
                            }.toString()
                            send(ping)
                        }
                    }
                }

                SIGNAL_EVENT -> {
                    val data = root["d"] as? JsonObject ?: return@awaitWebSocketSession
                    sessionScope.launch {
                        handleEventPayload(
                            data = data,
                            botToken = config.botToken,
                            ownerTargetId = config.ownerTargetId,
                            directMessage = config.directMessage,
                            adminUserId = config.adminUserId,
                        )
                    }
                }
            }
        }
        val effectiveFatalCode = fatalHelloCode ?: end.closeCode?.takeIf { it in FATAL_WS_CLOSE_CODES }
        val isFatalClose = effectiveFatalCode != null || end.httpCode == 401 || end.httpCode == 403
        if (isFatalClose) {
            val code = effectiveFatalCode ?: end.httpCode
            val errTag = if (fatalHelloCode != null) {
                "hello_$fatalHelloCode"
            } else {
                end.closeCode?.let { "ws_$it" } ?: "http_${end.httpCode}"
            }
            publishStateForGen(config.generation, BotSessionState.REVOKED, errorCode = errTag, closeCode = code)
            return ListenerStepOutcome.STOP
        }
        val isCleanClose = end.opened && end.closeCode == 1000 && end.error == null
        if (isCleanClose) {
            publishStateForGen(config.generation, BotSessionState.RECONNECTING)
            return ListenerStepOutcome.RESET_AND_DELAY
        }
        val errTag = end.closeCode?.let { "ws_$it" }
            ?: end.httpCode?.let { "http_$it" }
            ?: end.error?.javaClass?.simpleName
            ?: "ws_disconnected"
        publishStateForGen(
            config.generation,
            BotSessionState.RECONNECTING,
            errorCode = errTag,
            closeCode = end.closeCode ?: end.httpCode,
        )
        return ListenerStepOutcome.RETRY_WITH_BACKOFF
    }

    /**
     * 单条 KOOK 事件载荷分发入口（文本/KMarkdown 与 `message_btn_click` 按钮点击，纯协程可离线单测）。
     *
     * 安全红线（P1-08）：
     * - 文本与按钮事件始终以真实用户 ID（`author_id` / `user_id`）作为 `senderId`，绝不回退为频道 `target_id`；
     * - 按钮回调显式解析 `body.user_info.bot`（及 `extra.author.bot` 兜底），拒绝其他机器人触发；
     * - 频道模式未配置 `adminUserId` 白名单时默认 Fail-Closed 拒绝控制指令（仅保留 `/info` 返回自身用户 ID 引导绑定）。
     */
    suspend fun handleEventPayload(
        data: JsonObject,
        botToken: String,
        ownerTargetId: String,
        directMessage: Boolean,
        adminUserId: String = "",
    ): RemoteCommandReply? {
        val type = data["type"]?.jsonPrimitive?.intOrNull ?: return null
        val channelType = data["channel_type"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val isPerson = channelType.equals("PERSON", ignoreCase = true)
        val trimmedOwnerTarget = ownerTargetId.trim()
        val effectiveOwnerId = resolveEffectiveAdminIds(trimmedOwnerTarget, directMessage, adminUserId)

        if (type == MSG_TYPE_SYSTEM) {
            val extra = data["extra"] as? JsonObject ?: return null
            if (extra["type"]?.jsonPrimitive?.contentOrNull != "message_btn_click") return null
            val body = extra["body"] as? JsonObject ?: return null
            val value = body["value"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val userId = body["user_id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
            val msgId = body["msg_id"]?.jsonPrimitive?.contentOrNull
                ?: data["msg_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val targetId = (
                body["target_id"]?.jsonPrimitive?.contentOrNull
                    ?: data["target_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
                ).trim()
            val isBot = (body["user_info"] as? JsonObject)?.get("bot")?.jsonPrimitive?.booleanOrNull == true ||
                (extra["author"] as? JsonObject)?.get("bot")?.jsonPrimitive?.booleanOrNull == true
            if (value.isBlank() || userId.isEmpty() || isBot) return null
            if (!isPerson && !directMessage && trimmedOwnerTarget.isNotEmpty() && targetId.isNotEmpty() &&
                !constantTimeEquals(trimmedOwnerTarget, targetId)
            ) {
                return null
            }
            if (!directMessage && effectiveOwnerId.isEmpty() &&
                BotCommandRouter.parseCommand(value).token in BotCommandRouter.PRIVILEGED_COMMANDS
            ) {
                Timber.w(
                    "KookCommandListener: channel mode has no kookAdminUserId configured; denying button command (fail-closed)",
                )
            }
            val reply = engine.handle(
                RemoteCommandRequest(
                    messageId = "kook_btn_${msgId}_$value",
                    senderId = userId,
                    ownerId = effectiveOwnerId,
                    rawContent = value,
                    isBotSender = isBot,
                    channelOnline = true,
                    platformId = BotPlatformIds.KOOK,
                ),
            ) ?: return null
            if (reply.outcome.countsAsHandledCommand) {
                val total = commandCounter.incrementAndGet()
                _statusFlow.update { it.copy(receivedCommands = total) }
            }
            val replyDirect = directMessage || isPerson
            val replyTarget = if (replyDirect) userId else targetId.ifBlank { trimmedOwnerTarget }
            if (replyTarget.isNotEmpty()) {
                sendReply(botToken, replyTarget, replyDirect, reply)
            }
            return reply
        }

        if (type != MSG_TYPE_TEXT && type != MSG_TYPE_KMARKDOWN) return null
        val msgId = data["msg_id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val authorId = data["author_id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val targetId = data["target_id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val content = data["content"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val isBot = ((data["extra"] as? JsonObject)?.get("author") as? JsonObject)
            ?.get("bot")?.jsonPrimitive?.booleanOrNull == true
        if (msgId.isEmpty() || authorId.isEmpty() || content.isBlank() || isBot) return null
        if (!isPerson && !directMessage && trimmedOwnerTarget.isNotEmpty() && targetId.isNotEmpty() &&
            !constantTimeEquals(trimmedOwnerTarget, targetId)
        ) {
            return null
        }

        val replyDirect = directMessage || isPerson
        if (!directMessage && effectiveOwnerId.isEmpty()) {
            if (!isPerson && !BotCommandRouter.isRecognizedCommand(content)) {
                return null
            }
            if (BotCommandRouter.parseCommand(content).token in BotCommandRouter.PRIVILEGED_COMMANDS) {
                Timber.w(
                    "KookCommandListener: channel mode has no kookAdminUserId configured; denying command (fail-closed)",
                )
            }
        }
        val reply = engine.handle(
            RemoteCommandRequest(
                messageId = "kook_msg_$msgId",
                senderId = authorId,
                ownerId = effectiveOwnerId,
                rawContent = content,
                isBotSender = isBot,
                channelOnline = true,
                platformId = BotPlatformIds.KOOK,
            ),
        ) ?: return null
        if (reply.outcome.countsAsHandledCommand) {
            val total = commandCounter.incrementAndGet()
            _statusFlow.update { it.copy(receivedCommands = total) }
        }
        val replyTarget = if (replyDirect) authorId else targetId.ifBlank { trimmedOwnerTarget }
        if (replyTarget.isNotEmpty()) {
            sendReply(botToken, replyTarget, replyDirect, reply)
        }
        return reply
    }

    private suspend fun fetchGatewayUrl(botToken: String): GatewayFetchResult = try {
        httpClient.get(
            url = GATEWAY_URL,
            headers = authHeaders(botToken),
        ).use { resp ->
            if (resp.code == 401 || resp.code == 403) return@use GatewayFetchResult.Revoked(resp.code)
            if (!resp.isSuccessful) return@use GatewayFetchResult.Transient(resp.code)
            val root = json.parseToJsonElement(resp.body.string()).jsonObject
            val bizCode = root["code"]?.jsonPrimitive?.intOrNull
            if (bizCode == 401) return@use GatewayFetchResult.Revoked(401)
            if (bizCode != 0) return@use GatewayFetchResult.Transient(bizCode)
            val url = root["data"]?.jsonObject?.get("url")?.jsonPrimitive?.contentOrNull
            if (url.isNullOrBlank()) GatewayFetchResult.Transient(resp.code) else GatewayFetchResult.Ready(url)
        }
    } catch (ce: CancellationException) {
        throw ce
    } catch (t: Throwable) {
        Timber.w("KookCommandListener: gateway fetch failed %s", t.javaClass.simpleName)
        GatewayFetchResult.Transient()
    }

    private suspend fun sendReply(
        botToken: String,
        targetId: String,
        direct: Boolean,
        reply: RemoteCommandReply,
    ) {
        val (msgType, content) = buildCardMessagePayload(reply)
        val body = buildJsonObject {
            put("type", msgType)
            put("target_id", targetId)
            put("content", content)
        }.toString()
        try {
            httpClient.post(
                url = if (direct) DIRECT_CREATE_URL else CHANNEL_CREATE_URL,
                body = body,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("KookCommandListener: send reply HTTP %d", resp.code)
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("KookCommandListener: send reply failed %s", e.javaClass.simpleName)
        }
    }

    companion object {
        private const val GATEWAY_URL = "https://www.kookapp.cn/api/v3/gateway/index?compress=0"
        private const val DIRECT_CREATE_URL = "https://www.kookapp.cn/api/v3/direct-message/create"
        private const val CHANNEL_CREATE_URL = "https://www.kookapp.cn/api/v3/message/create"
        private const val SIGNAL_EVENT = 0
        private const val SIGNAL_HELLO = 1
        private const val SIGNAL_PING = 2
        private const val MSG_TYPE_TEXT = 1
        private const val MSG_TYPE_KMARKDOWN = 9
        private const val MSG_TYPE_CARD = 10
        private const val MSG_TYPE_SYSTEM = 255
        private const val PING_INTERVAL_MS = 30_000L
        private const val KOOK_CARD_MAX_CHARS = 7_500
        private const val KOOK_KMD_MAX_CHARS = 8_000
        private val FATAL_WS_CLOSE_CODES = setOf(4004, 4007, 4009, 40101, 40102, 40103)
        private val FATAL_HELLO_CODES = setOf(40101, 40102, 40103)
        private val json = Json { ignoreUnknownKeys = true }

        fun shouldListen(settings: NotificationSettings, hasStoredToken: Boolean = false): Boolean =
            settings.kookCommandListenerEnabled.toPrefBoolean() &&
                (hasStoredToken || settings.kookBotToken.isNotBlank())

        /**
         * 解析 KOOK 有效管理员用户 ID 白名单：
         * - 显式配置了 `kookAdminUserId` 时优先使用；
         * - 未配置时仅在私聊模式（`directMessage == true`）下向后兼容沿用 `ownerTargetId`（此时其本身是用户 ID）；
         * - 频道模式未配置 `kookAdminUserId` 一律返回空串（Fail-Closed），绝不把频道 ID 当管理员。
         */
        internal fun resolveEffectiveAdminIds(
            ownerTargetId: String,
            directMessage: Boolean,
            adminUserId: String,
        ): String {
            if (BotCommandRouter.parseOwnerAllowlist(adminUserId).isNotEmpty()) {
                return adminUserId.trim()
            }
            return if (directMessage) ownerTargetId.trim() else ""
        }

        private fun authHeaders(botToken: String): Map<String, String> = mapOf(
            "Authorization" to "Bot $botToken",
        )

        /**
         * 构建 KOOK `type = 10` CardMessage（含 `action-group` 快捷按钮）；
         * 若超过 7500 字符则自动回落 `type = 9` KMarkdown。
         */
        fun buildCardMessagePayload(reply: RemoteCommandReply): Pair<Int, String> {
            val theme = when (reply.severity) {
                RemoteReplySeverity.SUCCESS -> "success"
                RemoteReplySeverity.INFO -> "info"
                RemoteReplySeverity.WARNING -> "warning"
                RemoteReplySeverity.ERROR -> "danger"
            }
            val cardJson = buildJsonArray {
                addJsonObject {
                    put("type", "card")
                    put("theme", theme)
                    put("size", "lg")
                    putJsonArray("modules") {
                        addJsonObject {
                            put("type", "header")
                            putJsonObject("text") {
                                put("type", "plain-text")
                                put("content", NotificationTextSanitizer.safeTruncateChars(reply.title, 100))
                            }
                        }
                        addJsonObject {
                            put("type", "section")
                            putJsonObject("text") {
                                put("type", "kmarkdown")
                                put("content", NotificationTextSanitizer.safeTruncateChars(reply.markdown, 3_500))
                            }
                        }
                        if (reply.actionRows.isNotEmpty()) {
                            addJsonObject { put("type", "divider") }
                            for (row in reply.actionRows.take(3)) {
                                addJsonObject {
                                    put("type", "action-group")
                                    putJsonArray("elements") {
                                        for (btn in row.take(4)) {
                                            addJsonObject {
                                                put("type", "button")
                                                put(
                                                    "theme",
                                                    when (btn.style) {
                                                        RemoteButtonStyle.PRIMARY -> "primary"
                                                        RemoteButtonStyle.SECONDARY -> "secondary"
                                                        RemoteButtonStyle.DANGER -> "danger"
                                                    },
                                                )
                                                put("value", btn.command.take(128))
                                                put("click", "return-val")
                                                putJsonObject("text") {
                                                    put("type", "plain-text")
                                                    put("content", btn.label.take(32))
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }.toString()

            return if (cardJson.length <= KOOK_CARD_MAX_CHARS) {
                MSG_TYPE_CARD to cardJson
            } else {
                MSG_TYPE_KMARKDOWN to NotificationTextSanitizer.safeTruncateChars(reply.markdown, KOOK_KMD_MAX_CHARS)
            }
        }
    }
}
