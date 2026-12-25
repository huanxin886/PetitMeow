package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotBridge
import com.aliothmoon.maafw.bot.BotCapabilities
import com.aliothmoon.maafw.bot.BotCommandOutcome
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotTransportMode
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.bot.constantTimeEquals
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.pausedAutoProviderIds
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.flow.update
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber
import java.util.concurrent.atomic.AtomicLong

/**
 * Telegram Bot 双向指令与 Inline Keyboard 按钮监听器（`getUpdates` 长轮询，实现 [BotBridge]）。
 *
 * - 严守零静默联网红线：仅在 `telegramCommandListenerEnabled == true` 且凭据非空时启动，
 *   配置关闭或 App 退出时立即取消协程；
 * - 优先从 Keystore [NotificationSecretStore] 读取令牌，老用户未迁移前自动无损回落旧 DataStore 字段；
 * - 支持文本消息与 `callback_query` 按钮回调（自动 `answerCallbackQuery` 消除转圈）；
 * - 全部回复采用 `parse_mode = "HTML"`（长列表自动折叠为 `<blockquote expandable>`）并附带 `inline_keyboard`。
 */
class TelegramCommandListener(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
    private val tokenStore: NotificationSecretStore? = null,
) : BotBridge {
    override val platformId: String = BotPlatformIds.TELEGRAM

    override val capabilities: BotCapabilities = BotCapabilities(
        transportMode = BotTransportMode.LONG_POLLING,
        supportsButtons = true,
        supportsProactivePush = true,
        supportsPassiveReply = true,
    )

    private class Config(
        val botToken: String,
        val ownerChatId: String,
        val topicId: String?,
        val adminUserId: String,
        val generation: Long,
        var nextOffset: Long = 0L,
    )

    private val stateLock = Any()

    @Volatile
    private var lastLoopGeneration: Long = 0L

    private val commandCounter = AtomicLong(0L)
    private val _statusFlow = MutableStateFlow(BotSessionSnapshot(platformId = platformId))
    override val statusFlow: StateFlow<BotSessionSnapshot> = _statusFlow.asStateFlow()

    private val combinedSettingsFlow = combine(
        settingsManager.settings,
        tokenStore?.secretFingerprintFlow ?: flowOf(""),
    ) { settings, _ -> settings }

    private val runner: ReconnectingCommandListenerRunner<NotificationSettings, Config> =
        ReconnectingCommandListenerRunner(
            tag = "TelegramCommandListener",
            settingsFlow = combinedSettingsFlow,
            appScope = appScope,
            extractConfig = { settings ->
                val gen = runner.stopGeneration
                val enabled = settings.telegramCommandListenerEnabled.toPrefBoolean()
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
                            ownerChatId = settings.telegramChatId.trim(),
                            topicId = settings.telegramTopicId.trim().takeIf(String::isNotEmpty),
                            adminUserId = settings.telegramAdminUserId.trim(),
                            generation = gen,
                        )
                    }
                }
            },
            onLoopStart = { config ->
                lastLoopGeneration = config.generation
                publishStateForGen(config.generation, BotSessionState.CONNECTING)
                runner.setRunning(true)
                registerSlashCommands(config.botToken)
            },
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
            runStep = ::pollUpdatesOnce,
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
            ?: settings.telegramBotToken.trim()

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

    private suspend fun pollUpdatesOnce(config: Config): ListenerStepOutcome {
        val url = buildString {
            append(API_BASE).append(config.botToken).append("/getUpdates?timeout=")
                .append(POLL_TIMEOUT_SECONDS)
                .append("&allowed_updates=%5B%22message%22%2C%22callback_query%22%5D")
            if (config.nextOffset > 0L) append("&offset=").append(config.nextOffset)
        }
        var httpFailureCode: Int? = null
        val body = try {
            httpClient.get(url).use { resp ->
                if (!resp.isSuccessful) {
                    httpFailureCode = resp.code
                    Timber.w("TelegramCommandListener: getUpdates HTTP %d", resp.code)
                    null
                } else {
                    resp.body.string()
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("TelegramCommandListener: poll error %s", e.javaClass.simpleName)
            null
        }

        if (body == null) {
            if (httpFailureCode == 401 || httpFailureCode == 403) {
                publishStateForGen(
                    config.generation,
                    BotSessionState.REVOKED,
                    errorCode = "http_$httpFailureCode",
                    closeCode = httpFailureCode,
                )
                return ListenerStepOutcome.STOP
            }
            publishStateForGen(
                config.generation,
                BotSessionState.RECONNECTING,
                errorCode = httpFailureCode?.let { "http_$it" } ?: "network_error",
                closeCode = httpFailureCode,
            )
            return ListenerStepOutcome.RETRY_WITH_BACKOFF
        }

        val root = runCatching { json.parseToJsonElement(body).jsonObject }.getOrNull()
        if (root == null) {
            publishStateForGen(config.generation, BotSessionState.RECONNECTING, errorCode = "invalid_json")
            return ListenerStepOutcome.RETRY_WITH_BACKOFF
        }
        if (root["ok"]?.jsonPrimitive?.booleanOrNull != true) {
            val apiErrorCode = root["error_code"]?.jsonPrimitive?.intOrNull
            if (apiErrorCode == 401 || apiErrorCode == 403) {
                publishStateForGen(
                    config.generation,
                    BotSessionState.REVOKED,
                    errorCode = "http_$apiErrorCode",
                    closeCode = apiErrorCode,
                )
                return ListenerStepOutcome.STOP
            }
            publishStateForGen(
                config.generation,
                BotSessionState.RECONNECTING,
                errorCode = apiErrorCode?.let { "api_$it" } ?: "api_not_ok",
                closeCode = apiErrorCode,
            )
            return ListenerStepOutcome.RETRY_WITH_BACKOFF
        }
        publishStateForGen(config.generation, BotSessionState.ONLINE)
        val updates = root["result"]?.jsonArray
            ?: return ListenerStepOutcome.CONTINUE_IMMEDIATELY
        for (elem in updates) {
            val obj = elem as? JsonObject ?: continue
            val updateId = obj["update_id"]?.jsonPrimitive?.longOrNull ?: continue
            if (updateId >= config.nextOffset) config.nextOffset = updateId + 1
            processUpdate(
                update = obj,
                botToken = config.botToken,
                ownerChatId = config.ownerChatId,
                topicId = config.topicId,
                adminUserId = config.adminUserId,
            )
        }
        return ListenerStepOutcome.CONTINUE_IMMEDIATELY
    }

    /**
     * 单条 Update 处理入口（纯协程可离线单测）。
     *
     * 安全红线（P1-09）：
     * - 文本与按钮回调始终以真实发送者 `from.id` 鉴权，绝不把群组 `chat.id` 当作 `senderId`；
     * - 私聊场景保持向后兼容（未填 `adminUserId` 时沿用正数私聊 `ownerChatId`），
     *   群组 / Supergroup / Forum 必须校验 `adminUserId` 白名单，未配置时默认 Fail-Closed；
     * - `answerCallbackQuery` 严格后移至参数判空与管理员鉴权通过之后调用，未授权绝不响应。
     */
    suspend fun processUpdate(
        update: JsonObject,
        botToken: String,
        ownerChatId: String,
        topicId: String? = null,
        adminUserId: String = "",
    ): RemoteCommandReply? {
        val trimmedOwnerChat = ownerChatId.trim()
        val callback = update["callback_query"] as? JsonObject
        if (callback != null) {
            val callbackId = callback["id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
            val data = callback["data"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val msg = callback["message"] as? JsonObject
            val chatObj = msg?.get("chat") as? JsonObject
            val chatId = chatObj?.get("id")?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
            val fromObj = callback["from"] as? JsonObject
            val fromUserId = fromObj?.get("id")?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
            val isBot = fromObj?.get("is_bot")?.jsonPrimitive?.booleanOrNull == true
            val hasThreadId = msg?.get("message_thread_id")?.let { it !is JsonNull } == true ||
                msg?.get("is_topic_message")?.jsonPrimitive?.booleanOrNull == true
            if (callbackId.isEmpty() || chatId.isEmpty() || fromUserId.isEmpty() || data.isBlank() || isBot) {
                return null
            }

            val isPrivateChat = isPrivateChatContext(
                chatObj = chatObj,
                chatId = chatId,
                fromUserId = fromUserId,
                ownerChatId = trimmedOwnerChat,
                topicId = topicId,
                hasThreadId = hasThreadId,
            )
            if (!isPrivateChat && trimmedOwnerChat.isNotEmpty() && !constantTimeEquals(trimmedOwnerChat, chatId)) {
                return null
            }
            val effectiveOwnerId = resolveEffectiveAdminIds(
                ownerChatId = trimmedOwnerChat,
                adminUserId = adminUserId,
                isPrivateChat = isPrivateChat,
                topicId = topicId,
            )
            if (!isPrivateChat && effectiveOwnerId.isEmpty() &&
                BotCommandRouter.parseCommand(data).token in BotCommandRouter.PRIVILEGED_COMMANDS
            ) {
                Timber.w(
                    "TelegramCommandListener: group/forum callback requires telegramAdminUserId whitelist; denying (fail-closed)",
                )
            }
            val reply = engine.handle(
                RemoteCommandRequest(
                    messageId = "tg_cb_$callbackId",
                    senderId = fromUserId,
                    ownerId = effectiveOwnerId,
                    rawContent = data,
                    isBotSender = isBot,
                    channelOnline = true,
                    platformId = BotPlatformIds.TELEGRAM,
                ),
            ) ?: return null

            val isAuthorizedCallback = BotCommandRouter.isAuthorizedSender(effectiveOwnerId, fromUserId) &&
                reply.outcome != BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED &&
                reply.outcome != BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED
            if (isAuthorizedCallback) {
                answerCallbackQuery(botToken, callbackId)
            }
            if (reply.outcome.countsAsHandledCommand) {
                val total = commandCounter.incrementAndGet()
                _statusFlow.update { it.copy(receivedCommands = total) }
            }
            sendHtmlReply(botToken, chatId, if (isPrivateChat) null else topicId, reply)
            return reply
        }

        val message = update["message"] as? JsonObject ?: return null
        val text = message["text"]?.jsonPrimitive?.contentOrNull.orEmpty()
        if (text.isBlank()) return null
        val messageId = message["message_id"]?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val chatObj = message["chat"] as? JsonObject
        val chatId = chatObj?.get("id")?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val fromObj = message["from"] as? JsonObject
        val fromUserId = fromObj?.get("id")?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
        val isBot = fromObj?.get("is_bot")?.jsonPrimitive?.booleanOrNull == true
        val hasThreadId = message["message_thread_id"]?.let { it !is JsonNull } == true ||
            message["is_topic_message"]?.jsonPrimitive?.booleanOrNull == true
        if (messageId.isEmpty() || chatId.isEmpty() || fromUserId.isEmpty() || isBot) return null

        val isPrivateChat = isPrivateChatContext(
            chatObj = chatObj,
            chatId = chatId,
            fromUserId = fromUserId,
            ownerChatId = trimmedOwnerChat,
            topicId = topicId,
            hasThreadId = hasThreadId,
        )
        if (!isPrivateChat && trimmedOwnerChat.isNotEmpty() && !constantTimeEquals(trimmedOwnerChat, chatId)) {
            return null
        }

        val normalizedText = stripBotMention(text)
        val effectiveOwnerId = resolveEffectiveAdminIds(
            ownerChatId = trimmedOwnerChat,
            adminUserId = adminUserId,
            isPrivateChat = isPrivateChat,
            topicId = topicId,
        )
        if (!isPrivateChat && effectiveOwnerId.isEmpty()) {
            if (!BotCommandRouter.isRecognizedCommand(normalizedText)) {
                return null
            }
            if (BotCommandRouter.parseCommand(normalizedText).token in BotCommandRouter.PRIVILEGED_COMMANDS) {
                Timber.w(
                    "TelegramCommandListener: group/forum command requires telegramAdminUserId whitelist; denying (fail-closed)",
                )
            }
        }
        val reply = engine.handle(
            RemoteCommandRequest(
                messageId = "tg_msg_${chatId}_$messageId",
                senderId = fromUserId,
                ownerId = effectiveOwnerId,
                rawContent = normalizedText,
                isBotSender = isBot,
                channelOnline = true,
                platformId = BotPlatformIds.TELEGRAM,
            ),
        ) ?: return null
        if (reply.outcome.countsAsHandledCommand) {
            val total = commandCounter.incrementAndGet()
            _statusFlow.update { it.copy(receivedCommands = total) }
        }
        sendHtmlReply(botToken, chatId, if (isPrivateChat) null else topicId, reply)
        return reply
    }

    private suspend fun registerSlashCommands(botToken: String) {
        val payload = buildSetMyCommandsJson()
        try {
            httpClient.post("$API_BASE$botToken/setMyCommands", payload).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.d("TelegramCommandListener: setMyCommands HTTP %d", resp.code)
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("TelegramCommandListener: setMyCommands failed %s", e.javaClass.simpleName)
        }
    }

    private suspend fun answerCallbackQuery(botToken: String, callbackQueryId: String) {
        val payload = buildJsonObject {
            put("callback_query_id", callbackQueryId)
        }.toString()
        try {
            httpClient.post("$API_BASE$botToken/answerCallbackQuery", payload).close()
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("TelegramCommandListener: answerCallbackQuery failed %s", e.javaClass.simpleName)
        }
    }

    private suspend fun sendHtmlReply(
        botToken: String,
        chatId: String,
        topicId: String?,
        reply: RemoteCommandReply,
    ) {
        val payload = buildSendMessageJson(chatId, topicId, reply)
        try {
            httpClient.post("$API_BASE$botToken/sendMessage", payload).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("TelegramCommandListener: sendMessage HTTP %d", resp.code)
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("TelegramCommandListener: sendMessage failed %s", t.javaClass.simpleName)
        }
    }

    companion object {
        private const val API_BASE = "https://api.telegram.org/bot"
        private const val POLL_TIMEOUT_SECONDS = 25
        private const val MAX_CALLBACK_DATA_BYTES = 64
        private val BOT_MENTION_RE = Regex("""^(/[a-zA-Z0-9_\u4E00-\u9FFF]+)@[a-zA-Z0-9_]+""")
        private val json = Json { ignoreUnknownKeys = true }

        fun shouldListen(settings: NotificationSettings, hasStoredToken: Boolean = false): Boolean =
            settings.telegramCommandListenerEnabled.toPrefBoolean() &&
                (hasStoredToken || settings.telegramBotToken.isNotBlank())

        internal fun stripBotMention(raw: String): String =
            raw.trim().replace(BOT_MENTION_RE, "$1")

        internal fun isGroupChatId(chatId: String): Boolean =
            chatId.trim().startsWith("-")

        internal fun isPrivateChatContext(
            chatObj: JsonObject?,
            chatId: String,
            fromUserId: String,
            ownerChatId: String,
            topicId: String?,
            hasThreadId: Boolean,
        ): Boolean {
            val chatType = chatObj?.get("type")?.jsonPrimitive?.contentOrNull?.trim().orEmpty()
            if (chatType.isNotEmpty()) {
                return chatType.equals("private", ignoreCase = true) && !isGroupChatId(chatId) && !hasThreadId
            }
            // 未携带 chat.type 时保守判定：仅正数 chatId == fromUserId 且非 Forum 话题才视为私聊
            return !isGroupChatId(chatId) &&
                !isGroupChatId(ownerChatId) &&
                topicId.isNullOrBlank() &&
                !hasThreadId &&
                constantTimeEquals(chatId, fromUserId)
        }

        /**
         * 解析 Telegram 有效管理员用户 ID 白名单：
         * - 显式配置了 `telegramAdminUserId` 时始终优先使用；
         * - 私聊场景且 `ownerChatId` 为正数非 Forum 群 ID 时，向后兼容沿用 `ownerChatId`；
         * - 群组 / Supergroup / Forum 未配置 `telegramAdminUserId` 时返回空串（Fail-Closed）。
         */
        internal fun resolveEffectiveAdminIds(
            ownerChatId: String,
            adminUserId: String,
            isPrivateChat: Boolean,
            topicId: String?,
        ): String {
            if (BotCommandRouter.parseOwnerAllowlist(adminUserId).isNotEmpty()) {
                return adminUserId.trim()
            }
            val trimmedChat = ownerChatId.trim()
            return if (isPrivateChat && trimmedChat.isNotEmpty() && !isGroupChatId(trimmedChat) && topicId.isNullOrBlank()) {
                trimmedChat
            } else {
                ""
            }
        }

        fun buildSetMyCommandsJson(): String = buildJsonObject {
            putJsonArray("commands") {
                addJsonObject { put("command", "menu"); put("description", "Interactive control menu") }
                addJsonObject { put("command", "status"); put("description", "Current status & queue") }
                addJsonObject { put("command", "profiles"); put("description", "List all profiles") }
                addJsonObject { put("command", "flow"); put("description", "Inspect task flow") }
                addJsonObject { put("command", "start"); put("description", "Start automation flow") }
                addJsonObject { put("command", "stop"); put("description", "Stop current run") }
                addJsonObject { put("command", "progress"); put("description", "Live fishing progress") }
                addJsonObject { put("command", "summary"); put("description", "Today's fishing summary") }
                addJsonObject { put("command", "info"); put("description", "Chat ID & binding info") }
            }
        }.toString()

        fun buildSendMessageJson(
            chatId: String,
            topicId: String?,
            reply: RemoteCommandReply,
        ): String = buildJsonObject {
            put("chat_id", chatId)
            put("text", reply.telegramHtml)
            put("parse_mode", "HTML")
            topicId?.takeIf(String::isNotBlank)?.let { put("message_thread_id", it) }
            if (reply.actionRows.isNotEmpty()) {
                putJsonObject("reply_markup") {
                    put(
                        "inline_keyboard",
                        buildJsonArray {
                            for (row in reply.actionRows.take(5)) {
                                add(
                                    buildJsonArray {
                                        for (btn in row.take(5)) {
                                            addJsonObject {
                                                put("text", btn.label.take(32))
                                                put(
                                                    "callback_data",
                                                    NotificationTextSanitizer.safeTruncateUtf8(
                                                        btn.command,
                                                        MAX_CALLBACK_DATA_BYTES,
                                                        suffix = "",
                                                    ),
                                                )
                                            }
                                        }
                                    },
                                )
                            }
                        },
                    )
                }
            }
        }.toString()
    }
}
