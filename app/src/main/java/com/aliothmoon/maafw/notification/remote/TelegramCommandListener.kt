package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber

/**
 * Telegram Bot 双向指令与 Inline Keyboard 按钮监听器（`getUpdates` 长轮询）。
 *
 * - 严守零静默联网红线：仅在 `telegramCommandListenerEnabled == true` 且凭据非空时启动，
 *   配置关闭或 App 退出时立即取消协程；
 * - 支持文本消息与 `callback_query` 按钮回调（自动 `answerCallbackQuery` 消除转圈）；
 * - 首次启动时调用 `setMyCommands` 注册斜杠菜单；
 * - 全部回复采用 `parse_mode = "HTML"`（长列表自动折叠为 `<blockquote expandable>`）并附带 `inline_keyboard`。
 */
class TelegramCommandListener(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
) {
    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()

    private var watchJob: Job? = null
    private var pollJob: Job? = null

    fun startWatching() {
        if (watchJob != null) return
        watchJob = appScope.launch {
            settingsManager.settings.collectLatest { settings ->
                pollJob?.cancel()
                pollJob = null
                _running.value = false
                if (!shouldListen(settings)) return@collectLatest
                val token = settings.telegramBotToken.trim()
                val ownerChatId = settings.telegramChatId.trim()
                val topicId = settings.telegramTopicId.trim().takeIf(String::isNotEmpty)
                pollJob = launch {
                    runPollingLoop(token, ownerChatId, topicId)
                }
            }
        }
    }

    fun stop() {
        watchJob?.cancel()
        watchJob = null
        pollJob?.cancel()
        pollJob = null
        _running.value = false
    }

    private suspend fun runPollingLoop(
        botToken: String,
        ownerChatId: String,
        topicId: String?,
    ) {
        _running.value = true
        registerSlashCommands(botToken)
        var nextOffset = 0L
        var backoffMs = 2_000L
        try {
            while (appScope.isActive) {
                val url = buildString {
                    append(API_BASE).append(botToken).append("/getUpdates?timeout=")
                        .append(POLL_TIMEOUT_SECONDS)
                        .append("&allowed_updates=%5B%22message%22%2C%22callback_query%22%5D")
                    if (nextOffset > 0L) append("&offset=").append(nextOffset)
                }
                val body = try {
                    httpClient.get(url).use { resp ->
                        if (!resp.isSuccessful) {
                            Timber.w("TelegramCommandListener: getUpdates HTTP %d", resp.code)
                            null
                        } else {
                            resp.body.string()
                        }
                    }
                } catch (ce: CancellationException) {
                    throw ce
                } catch (t: Throwable) {
                    Timber.w("TelegramCommandListener: poll error %s", t.javaClass.simpleName)
                    null
                }
                if (body == null) {
                    delay(backoffMs)
                    backoffMs = (backoffMs * 2).coerceAtMost(30_000L)
                    continue
                }
                backoffMs = 2_000L
                val root = runCatching { json.parseToJsonElement(body).jsonObject }.getOrNull() ?: continue
                if (root["ok"]?.jsonPrimitive?.booleanOrNull != true) continue
                val updates = root["result"]?.jsonArray ?: continue
                for (elem in updates) {
                    val obj = elem as? JsonObject ?: continue
                    val updateId = obj["update_id"]?.jsonPrimitive?.longOrNull ?: continue
                    if (updateId >= nextOffset) nextOffset = updateId + 1
                    processUpdate(
                        update = obj,
                        botToken = botToken,
                        ownerChatId = ownerChatId,
                        topicId = topicId,
                    )
                }
            }
        } finally {
            _running.value = false
        }
    }

    /** 单条 Update 处理入口（纯协程可离线单测）。 */
    suspend fun processUpdate(
        update: JsonObject,
        botToken: String,
        ownerChatId: String,
        topicId: String? = null,
    ): RemoteCommandReply? {
        val callback = update["callback_query"] as? JsonObject
        if (callback != null) {
            val callbackId = callback["id"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val data = callback["data"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val msg = callback["message"] as? JsonObject
            val chatId = msg?.get("chat")?.jsonObject?.get("id")?.jsonPrimitive?.contentOrNull
                ?: callback["from"]?.jsonObject?.get("id")?.jsonPrimitive?.contentOrNull.orEmpty()
            val isBot = callback["from"]?.jsonObject?.get("is_bot")?.jsonPrimitive?.booleanOrNull == true
            if (callbackId.isNotEmpty()) {
                answerCallbackQuery(botToken, callbackId)
            }
            if (chatId.isEmpty() || data.isBlank()) return null
            val reply = engine.handle(
                RemoteCommandRequest(
                    messageId = "tg_cb_$callbackId",
                    senderId = chatId,
                    ownerId = ownerChatId,
                    rawContent = data,
                    isBotSender = isBot,
                    channelOnline = true,
                ),
            ) ?: return null
            sendHtmlReply(botToken, chatId, topicId, reply)
            return reply
        }

        val message = update["message"] as? JsonObject ?: return null
        val text = message["text"]?.jsonPrimitive?.contentOrNull.orEmpty()
        if (text.isBlank()) return null
        val messageId = message["message_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val chatId = message["chat"]?.jsonObject?.get("id")?.jsonPrimitive?.contentOrNull.orEmpty()
        val isBot = message["from"]?.jsonObject?.get("is_bot")?.jsonPrimitive?.booleanOrNull == true
        if (messageId.isEmpty() || chatId.isEmpty()) return null

        val normalizedText = stripBotMention(text)
        val reply = engine.handle(
            RemoteCommandRequest(
                messageId = "tg_msg_${chatId}_$messageId",
                senderId = chatId,
                ownerId = ownerChatId,
                rawContent = normalizedText,
                isBotSender = isBot,
                channelOnline = true,
            ),
        ) ?: return null
        sendHtmlReply(botToken, chatId, topicId, reply)
        return reply
    }

    private suspend fun registerSlashCommands(botToken: String) {
        val payload = buildSetMyCommandsJson()
        runCatching {
            httpClient.post("$API_BASE$botToken/setMyCommands", payload).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.d("TelegramCommandListener: setMyCommands HTTP %d", resp.code)
                }
            }
        }
    }

    private suspend fun answerCallbackQuery(botToken: String, callbackQueryId: String) {
        val payload = buildJsonObject {
            put("callback_query_id", callbackQueryId)
        }.toString()
        runCatching {
            httpClient.post("$API_BASE$botToken/answerCallbackQuery", payload).close()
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

        fun shouldListen(settings: NotificationSettings): Boolean =
            settings.telegramCommandListenerEnabled.toPrefBoolean() &&
                settings.telegramBotToken.isNotBlank()

        internal fun stripBotMention(raw: String): String =
            raw.trim().replace(BOT_MENTION_RE, "$1")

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
