package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketConnector
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketListener
import com.aliothmoon.maafw.notification.qqbot.QqBotWebSocketSession
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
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
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber

/**
 * KOOK Bot WebSocket 双向指令与 CardMessage 快捷按钮监听器（`compress=0`）。
 *
 * - 严守零静默联网红线：仅在 `kookCommandListenerEnabled == true` 且 Bot Token 非空时连接；
 * - 复用 [QqBotWebSocketConnector]，自动维护 `s=2` Ping 心跳；
 * - 支持文本/KMarkdown 消息（`type = 1` / `9`）与按钮点击系统事件（`type = 255` + `extra.type == "message_btn_click"`）；
 * - 全部回复优先输出 `type = 10` CardMessage（`header` + `kmarkdown` + `divider` + `action-group` 按钮，`<= 50` 模块），
 *   超限时自动回落 `type = 9` KMarkdown。
 */
class KookCommandListener(
    private val httpClient: HttpClientHelper,
    private val wsConnector: QqBotWebSocketConnector,
    private val settingsManager: NotificationSettingsManager,
    private val engine: RemoteCommandEngine,
    private val appScope: CoroutineScope,
) {
    private val _running = MutableStateFlow(false)
    val running: StateFlow<Boolean> = _running.asStateFlow()

    private var watchJob: Job? = null
    private var connJob: Job? = null
    private var activeSession: QqBotWebSocketSession? = null

    fun startWatching() {
        if (watchJob != null) return
        watchJob = appScope.launch {
            settingsManager.settings.collectLatest { settings ->
                closeActive()
                if (!shouldListen(settings)) return@collectLatest
                val token = settings.kookBotToken.trim()
                val ownerTargetId = settings.kookTargetId.trim()
                val direct = settings.kookDirectMessage.toPrefBoolean()
                connJob = launch { connectLoop(token, ownerTargetId, direct) }
            }
        }
    }

    fun stop() {
        watchJob?.cancel()
        watchJob = null
        closeActive()
    }

    private fun closeActive() {
        connJob?.cancel()
        connJob = null
        activeSession?.close(1000, "stopped")
        activeSession = null
        _running.value = false
    }

    private suspend fun connectLoop(
        botToken: String,
        ownerTargetId: String,
        directMessage: Boolean,
    ) {
        var backoffMs = 2_000L
        try {
            while (appScope.isActive) {
                val gatewayUrl = fetchGatewayUrl(botToken)
                if (gatewayUrl == null) {
                    delay(backoffMs)
                    backoffMs = (backoffMs * 2).coerceAtMost(30_000L)
                    continue
                }
                backoffMs = 2_000L
                val closedSignal = CompletableDeferred<Unit>()
                var pingJob: Job? = null
                var lastSn = 0
                val session = wsConnector.connect(
                    url = gatewayUrl,
                    listener = object : QqBotWebSocketListener {
                        override fun onOpen() {
                            _running.value = true
                        }

                        override fun onMessage(text: String) {
                            val root = runCatching { json.parseToJsonElement(text).jsonObject }.getOrNull() ?: return
                            val s = root["s"]?.jsonPrimitive?.intOrNull ?: return
                            root["sn"]?.jsonPrimitive?.intOrNull?.let { if (it > lastSn) lastSn = it }
                            when (s) {
                                SIGNAL_HELLO -> {
                                    pingJob?.cancel()
                                    pingJob = appScope.launch {
                                        while (isActive) {
                                            delay(PING_INTERVAL_MS)
                                            val ping = buildJsonObject {
                                                put("s", SIGNAL_PING)
                                                put("sn", lastSn)
                                            }.toString()
                                            activeSession?.send(ping)
                                        }
                                    }
                                }

                                SIGNAL_EVENT -> {
                                    val data = root["d"] as? JsonObject ?: return
                                    appScope.launch {
                                        handleEventPayload(data, botToken, ownerTargetId, directMessage)
                                    }
                                }
                            }
                        }

                        override fun onClosing(code: Int, reason: String) {
                            pingJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }

                        override fun onClosed(code: Int, reason: String) {
                            pingJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }

                        override fun onFailure(error: Throwable, httpCode: Int?) {
                            pingJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }
                    },
                )
                activeSession = session
                try {
                    closedSignal.await()
                } finally {
                    pingJob?.cancel()
                    session.close(1000, "stopped")
                    if (activeSession === session) {
                        activeSession = null
                    }
                }
                delay(backoffMs)
            }
        } finally {
            _running.value = false
        }
    }

    /** 单条 KOOK 事件载荷分发入口（文本/KMarkdown 与 `message_btn_click` 按钮点击，纯协程可离线单测）。 */
    suspend fun handleEventPayload(
        data: JsonObject,
        botToken: String,
        ownerTargetId: String,
        directMessage: Boolean,
    ): RemoteCommandReply? {
        val type = data["type"]?.jsonPrimitive?.intOrNull ?: return null
        val channelType = data["channel_type"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val isPerson = channelType.equals("PERSON", ignoreCase = true)

        if (type == MSG_TYPE_SYSTEM) {
            val extra = data["extra"] as? JsonObject ?: return null
            if (extra["type"]?.jsonPrimitive?.contentOrNull != "message_btn_click") return null
            val body = extra["body"] as? JsonObject ?: return null
            val value = body["value"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val userId = body["user_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val msgId = body["msg_id"]?.jsonPrimitive?.contentOrNull
                ?: data["msg_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val targetId = body["target_id"]?.jsonPrimitive?.contentOrNull
                ?: data["target_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
            if (value.isBlank() || userId.isEmpty()) return null
            val effectiveSender = if (directMessage || isPerson) userId else targetId
            val reply = engine.handle(
                RemoteCommandRequest(
                    messageId = "kook_btn_${msgId}_$value",
                    senderId = effectiveSender,
                    ownerId = ownerTargetId,
                    rawContent = value,
                    isBotSender = false,
                    channelOnline = true,
                ),
            ) ?: return null
            val replyDirect = directMessage || isPerson
            val replyTarget = if (replyDirect) userId else targetId.ifBlank { ownerTargetId }
            sendReply(botToken, replyTarget, replyDirect, reply)
            return reply
        }

        if (type != MSG_TYPE_TEXT && type != MSG_TYPE_KMARKDOWN) return null
        val msgId = data["msg_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val authorId = data["author_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val targetId = data["target_id"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val content = data["content"]?.jsonPrimitive?.contentOrNull.orEmpty()
        val isBot = data["extra"]?.jsonObject?.get("author")?.jsonObject?.get("bot")
            ?.jsonPrimitive?.booleanOrNull == true
        if (msgId.isEmpty() || authorId.isEmpty() || content.isBlank()) return null

        val replyDirect = directMessage || isPerson
        val effectiveSender = if (replyDirect) authorId else targetId
        val reply = engine.handle(
            RemoteCommandRequest(
                messageId = "kook_msg_$msgId",
                senderId = effectiveSender,
                ownerId = ownerTargetId,
                rawContent = content,
                isBotSender = isBot,
                channelOnline = true,
            ),
        ) ?: return null
        val replyTarget = if (replyDirect) authorId else targetId
        sendReply(botToken, replyTarget, replyDirect, reply)
        return reply
    }

    private suspend fun fetchGatewayUrl(botToken: String): String? = try {
        httpClient.get(
            url = GATEWAY_URL,
            headers = authHeaders(botToken),
        ).use { resp ->
            if (!resp.isSuccessful) return@use null
            val root = json.parseToJsonElement(resp.body.string()).jsonObject
            if (root["code"]?.jsonPrimitive?.intOrNull != 0) return@use null
            root["data"]?.jsonObject?.get("url")?.jsonPrimitive?.contentOrNull
        }
    } catch (ce: CancellationException) {
        throw ce
    } catch (t: Throwable) {
        Timber.w("KookCommandListener: gateway fetch failed %s", t.javaClass.simpleName)
        null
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
        runCatching {
            httpClient.post(
                url = if (direct) DIRECT_CREATE_URL else CHANNEL_CREATE_URL,
                body = body,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("KookCommandListener: send reply HTTP %d", resp.code)
                }
            }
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
        private val json = Json { ignoreUnknownKeys = true }

        fun shouldListen(settings: NotificationSettings): Boolean =
            settings.kookCommandListenerEnabled.toPrefBoolean() &&
                settings.kookBotToken.isNotBlank()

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
