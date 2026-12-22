package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.StateFlow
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
    private class Config(
        val botToken: String,
        val ownerChatId: String,
        val topicId: String?,
        var nextOffset: Long = 0L,
    )

    private val runner: ReconnectingCommandListenerRunner<NotificationSettings, Config> =
        ReconnectingCommandListenerRunner(
            tag = "TelegramCommandListener",
            settingsFlow = settingsManager.settings,
            appScope = appScope,
            extractConfig = { settings ->
                if (shouldListen(settings)) {
                    Config(
                        botToken = settings.telegramBotToken.trim(),
                        ownerChatId = settings.telegramChatId.trim(),
                        topicId = settings.telegramTopicId.trim().takeIf(String::isNotEmpty),
                    )
                } else {
                    null
                }
            },
            onLoopStart = { config ->
                setRunnerActive()
                registerSlashCommands(config.botToken)
            },
            runStep = ::pollUpdatesOnce,
        )

    val running: StateFlow<Boolean> = runner.running

    private fun setRunnerActive() {
        runner.setRunning(true)
    }

    fun startWatching() = runner.startWatching()

    fun stop() = runner.stop()

    private suspend fun pollUpdatesOnce(config: Config): ListenerStepOutcome {
        val url = buildString {
            append(API_BASE).append(config.botToken).append("/getUpdates?timeout=")
                .append(POLL_TIMEOUT_SECONDS)
                .append("&allowed_updates=%5B%22message%22%2C%22callback_query%22%5D")
            if (config.nextOffset > 0L) append("&offset=").append(config.nextOffset)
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
        } catch (e: Exception) {
            Timber.w("TelegramCommandListener: poll error %s", e.javaClass.simpleName)
            null
        } ?: return ListenerStepOutcome.RETRY_WITH_BACKOFF

        val root = runCatching { json.parseToJsonElement(body).jsonObject }.getOrNull()
            ?: return ListenerStepOutcome.CONTINUE_IMMEDIATELY
        if (root["ok"]?.jsonPrimitive?.booleanOrNull != true) {
            return ListenerStepOutcome.CONTINUE_IMMEDIATELY
        }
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
            )
        }
        return ListenerStepOutcome.CONTINUE_IMMEDIATELY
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
