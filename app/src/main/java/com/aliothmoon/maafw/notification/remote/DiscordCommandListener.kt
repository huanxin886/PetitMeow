package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotBridge
import com.aliothmoon.maafw.bot.BotCapabilities
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotTransportMode
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketSession
import com.aliothmoon.maafw.bot.NotificationSecretStore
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
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber

/**
 * Discord Bot Gateway v10 双向指令与 ActionRow 交互按钮监听器（实现统一 [BotBridge]）。
 *
 * - 严守零静默联网红线：仅在 `discordCommandListenerEnabled == true` 且 Bot Token 非空时连接；
 * - 复用 `bot/` 通用 [BotWebSocketConnector]，彻底消除对 `notification/qqbot/` 的反向依赖；
 * - 优先从 Keystore [NotificationSecretStore] 读取令牌，老用户未迁移前自动无损回落旧 DataStore 字段；
 * - 支持 `MESSAGE_CREATE` 文本指令与 `INTERACTION_CREATE`（`type = 3` 按钮点击）；
 * - 全部回复采用 Discord Rich Embed（语义色条 + `allowed_mentions.parse = []`）+ 原生 ActionRow 按钮。
 */
class DiscordCommandListener(
    private val httpClient: HttpClientHelper,
    private val wsConnector: BotWebSocketConnector,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
    private val tokenStore: NotificationSecretStore? = null,
) : BotBridge {
    override val platformId: String = BotPlatformIds.DISCORD

    override val capabilities: BotCapabilities = BotCapabilities(
        transportMode = BotTransportMode.WEBSOCKET,
        supportsButtons = true,
        supportsProactivePush = true,
        supportsPassiveReply = true,
    )

    private data class Config(
        val botToken: String,
        val ownerUserId: String,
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
            tag = "DiscordCommandListener",
            settingsFlow = combinedSettingsFlow,
            appScope = appScope,
            extractConfig = { settings ->
                val gen = runner.stopGeneration
                val enabled = settings.discordCommandListenerEnabled.toPrefBoolean()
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
                            ownerUserId = settings.discordUserId.trim(),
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
            ?: settings.discordBotToken.trim()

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
        val wsUrl = if ('?' in gatewayUrl) "$gatewayUrl&v=10&encoding=json" else "$gatewayUrl?v=10&encoding=json"
        var heartbeatJob: Job? = null
        var lastSeq: Long? = null
        val end = runner.awaitWebSocketSession(
            wsConnector = wsConnector,
            wsUrl = wsUrl,
            activeSessionRef = activeSessionRef,
            onOpen = { publishStateForGen(config.generation, BotSessionState.ONLINE) },
        ) { text, send, sessionScope ->
            val root = runCatching { json.parseToJsonElement(text).jsonObject }.getOrNull() ?: return@awaitWebSocketSession
            root["s"]?.jsonPrimitive?.longOrNull?.let { lastSeq = it }
            val op = root["op"]?.jsonPrimitive?.intOrNull ?: return@awaitWebSocketSession
            when (op) {
                OP_HELLO -> {
                    val interval = (
                        root["d"]?.jsonObject?.get("heartbeat_interval")
                            ?.jsonPrimitive?.longOrNull ?: 41_250L
                        ).coerceIn(MIN_HEARTBEAT_INTERVAL_MS, MAX_HEARTBEAT_INTERVAL_MS)
                    heartbeatJob?.cancel()
                    heartbeatJob = sessionScope.launch {
                        while (isActive) {
                            delay(interval)
                            val hb = buildJsonObject {
                                put("op", OP_HEARTBEAT)
                                val s = lastSeq
                                if (s != null) put("d", s) else put("d", null as String?)
                            }.toString()
                            send(hb)
                        }
                    }
                    send(buildIdentifyPayload(config.botToken))
                }

                OP_DISPATCH -> {
                    val eventType = root["t"]?.jsonPrimitive?.contentOrNull.orEmpty()
                    val data = root["d"] as? JsonObject ?: return@awaitWebSocketSession
                    sessionScope.launch {
                        handleGatewayEvent(eventType, data, config.botToken, config.ownerUserId)
                    }
                }
            }
        }
        val isFatalClose = end.closeCode in FATAL_WS_CLOSE_CODES || end.httpCode == 401 || end.httpCode == 403
        if (isFatalClose) {
            val code = end.closeCode ?: end.httpCode
            val errTag = end.closeCode?.let { "ws_$it" } ?: "http_${end.httpCode}"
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

    /** 网关事件分发入口（`MESSAGE_CREATE` / `INTERACTION_CREATE`，纯协程可离线单测）。 */
    suspend fun handleGatewayEvent(
        eventType: String,
        data: JsonObject,
        botToken: String,
        ownerUserId: String,
    ): RemoteCommandReply? {
        return when (eventType) {
            "MESSAGE_CREATE" -> {
                val author = data["author"] as? JsonObject ?: return null
                val isBot = author["bot"]?.jsonPrimitive?.booleanOrNull == true
                val senderId = author["id"]?.jsonPrimitive?.contentOrNull.orEmpty()
                val msgId = data["id"]?.jsonPrimitive?.contentOrNull.orEmpty()
                val channelId = data["channel_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
                val content = data["content"]?.jsonPrimitive?.contentOrNull.orEmpty()
                if (channelId.isEmpty() || content.isBlank()) return null

                val reply = engine.handle(
                    RemoteCommandRequest(
                        messageId = "dc_msg_$msgId",
                        senderId = senderId,
                        ownerId = ownerUserId,
                        rawContent = content,
                        isBotSender = isBot,
                        channelOnline = true,
                        platformId = BotPlatformIds.DISCORD,
                    ),
                ) ?: return null
                if (reply.outcome.countsAsHandledCommand) {
                    val total = commandCounter.incrementAndGet()
                    _statusFlow.update { it.copy(receivedCommands = total) }
                }
                sendChannelReply(botToken, channelId, reply)
                reply
            }

            "INTERACTION_CREATE" -> {
                val type = data["type"]?.jsonPrimitive?.intOrNull ?: return null
                if (type != INTERACTION_MESSAGE_COMPONENT) return null
                val interactionId = data["id"]?.jsonPrimitive?.contentOrNull.orEmpty()
                val interactionToken = data["token"]?.jsonPrimitive?.contentOrNull.orEmpty()
                val customId = data["data"]?.jsonObject?.get("custom_id")?.jsonPrimitive?.contentOrNull.orEmpty()
                val userObj = (data["user"] as? JsonObject)
                    ?: (data["member"]?.jsonObject?.get("user") as? JsonObject)
                val senderId = userObj?.get("id")?.jsonPrimitive?.contentOrNull.orEmpty()
                val isBot = userObj?.get("bot")?.jsonPrimitive?.booleanOrNull == true
                if (interactionId.isEmpty() || interactionToken.isEmpty() || customId.isBlank()) return null

                val reply = engine.handle(
                    RemoteCommandRequest(
                        messageId = "dc_int_$interactionId",
                        senderId = senderId,
                        ownerId = ownerUserId,
                        rawContent = customId,
                        isBotSender = isBot,
                        channelOnline = true,
                        platformId = BotPlatformIds.DISCORD,
                    ),
                ) ?: return null
                if (reply.outcome.countsAsHandledCommand) {
                    val total = commandCounter.incrementAndGet()
                    _statusFlow.update { it.copy(receivedCommands = total) }
                }
                sendInteractionCallback(botToken, interactionId, interactionToken, reply)
                reply
            }

            else -> null
        }
    }

    private suspend fun fetchGatewayUrl(botToken: String): GatewayFetchResult = try {
        httpClient.get(
            url = "$API_BASE/gateway/bot",
            headers = authHeaders(botToken),
        ).use { resp ->
            if (resp.code == 401 || resp.code == 403) return@use GatewayFetchResult.Revoked(resp.code)
            if (!resp.isSuccessful) return@use GatewayFetchResult.Transient(resp.code)
            val obj = json.parseToJsonElement(resp.body.string()).jsonObject
            val url = obj["url"]?.jsonPrimitive?.contentOrNull
            if (url.isNullOrBlank()) GatewayFetchResult.Transient(resp.code) else GatewayFetchResult.Ready(url)
        }
    } catch (ce: CancellationException) {
        throw ce
    } catch (t: Throwable) {
        Timber.w("DiscordCommandListener: gateway fetch failed %s", t.javaClass.simpleName)
        GatewayFetchResult.Transient()
    }

    private suspend fun sendChannelReply(
        botToken: String,
        channelId: String,
        reply: RemoteCommandReply,
    ) {
        val payload = buildReplyPayloadJson(reply)
        try {
            httpClient.post(
                url = "$API_BASE/channels/$channelId/messages",
                body = payload,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("DiscordCommandListener: channel reply HTTP %d", resp.code)
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("DiscordCommandListener: channel reply failed %s", e.javaClass.simpleName)
        }
    }

    private suspend fun sendInteractionCallback(
        botToken: String,
        interactionId: String,
        interactionToken: String,
        reply: RemoteCommandReply,
    ) {
        val payload = buildInteractionCallbackJson(reply)
        try {
            httpClient.post(
                url = "$API_BASE/interactions/$interactionId/$interactionToken/callback",
                body = payload,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("DiscordCommandListener: interaction callback HTTP %d", resp.code)
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("DiscordCommandListener: interaction callback failed %s", e.javaClass.simpleName)
        }
    }

    companion object {
        private const val API_BASE = "https://discord.com/api/v10"
        private const val OP_DISPATCH = 0
        private const val OP_HEARTBEAT = 1
        private const val OP_IDENTIFY = 2
        private const val OP_HELLO = 10
        private const val INTERACTION_MESSAGE_COMPONENT = 3
        private const val INTERACTION_RESPONSE_MESSAGE = 4
        private const val INTENTS_DM_AND_CONTENT = (1 shl 12) or (1 shl 15)
        private const val DISCORD_TITLE_MAX = 256
        private const val DISCORD_DESC_MAX = 3_900
        private const val MIN_HEARTBEAT_INTERVAL_MS = 50L
        private const val MAX_HEARTBEAT_INTERVAL_MS = 120_000L
        private val FATAL_WS_CLOSE_CODES = setOf(4004, 4010, 4011, 4012, 4013, 4014)
        private val json = Json { ignoreUnknownKeys = true }

        fun shouldListen(settings: NotificationSettings, hasStoredToken: Boolean = false): Boolean =
            settings.discordCommandListenerEnabled.toPrefBoolean() &&
                (hasStoredToken || settings.discordBotToken.isNotBlank())

        private fun authHeaders(botToken: String): Map<String, String> = mapOf(
            "Authorization" to "Bot $botToken",
        )

        private fun buildIdentifyPayload(botToken: String): String = buildJsonObject {
            put("op", OP_IDENTIFY)
            putJsonObject("d") {
                put("token", botToken)
                put("intents", INTENTS_DM_AND_CONTENT)
                putJsonObject("properties") {
                    put("os", "android")
                    put("browser", "PetitMeow")
                    put("device", "PetitMeow")
                }
            }
        }.toString()

        fun buildReplyPayloadJson(reply: RemoteCommandReply): String = buildJsonObject {
            putJsonObject("allowed_mentions") {
                put("parse", JsonArray(emptyList()))
            }
            put("embeds", buildJsonArray { add(buildEmbedObject(reply)) })
            if (reply.actionRows.isNotEmpty()) {
                put("components", buildComponentsArray(reply.actionRows))
            }
        }.toString()

        fun buildInteractionCallbackJson(reply: RemoteCommandReply): String = buildJsonObject {
            put("type", INTERACTION_RESPONSE_MESSAGE)
            putJsonObject("data") {
                putJsonObject("allowed_mentions") {
                    put("parse", JsonArray(emptyList()))
                }
                put("embeds", buildJsonArray { add(buildEmbedObject(reply)) })
                if (reply.actionRows.isNotEmpty()) {
                    put("components", buildComponentsArray(reply.actionRows))
                }
            }
        }.toString()

        private fun buildEmbedObject(reply: RemoteCommandReply): JsonObject = buildJsonObject {
            put("title", NotificationTextSanitizer.safeTruncateChars(reply.title, DISCORD_TITLE_MAX))
            put("description", NotificationTextSanitizer.safeTruncateChars(reply.markdown, DISCORD_DESC_MAX))
            put(
                "color",
                when (reply.severity) {
                    RemoteReplySeverity.SUCCESS -> 0x22C55E
                    RemoteReplySeverity.INFO -> 0x3B82F6
                    RemoteReplySeverity.WARNING -> 0xF59E0B
                    RemoteReplySeverity.ERROR -> 0xEF4444
                },
            )
        }

        private fun buildComponentsArray(rows: List<List<RemoteActionButton>>): JsonArray = buildJsonArray {
            for (row in rows.take(5)) {
                addJsonObject {
                    put("type", 1)
                    putJsonArray("components") {
                        for (btn in row.take(5)) {
                            addJsonObject {
                                put("type", 2)
                                put(
                                    "style",
                                    when (btn.style) {
                                        RemoteButtonStyle.PRIMARY -> 1
                                        RemoteButtonStyle.SECONDARY -> 2
                                        RemoteButtonStyle.DANGER -> 4
                                    },
                                )
                                put("label", btn.label.take(80))
                                put("custom_id", btn.command.take(100))
                            }
                        }
                    }
                }
            }
        }
    }
}
