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
 * Discord Bot Gateway v10 双向指令与 ActionRow 交互按钮监听器。
 *
 * - 严守零静默联网红线：仅在 `discordCommandListenerEnabled == true` 且 Bot Token 非空时连接；
 * - 复用 [QqBotWebSocketConnector]，零额外网络依赖；
 * - 支持 `MESSAGE_CREATE` 文本指令与 `INTERACTION_CREATE`（`type = 3` 按钮点击）；
 * - 全部回复采用 Discord Rich Embed（语义色条 + `allowed_mentions.parse = []`）+ 原生 ActionRow 按钮（每行最多 5 钮）。
 */
class DiscordCommandListener(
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
                val token = settings.discordBotToken.trim()
                val ownerId = settings.discordUserId.trim()
                connJob = launch { connectLoop(token, ownerId) }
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

    private suspend fun connectLoop(botToken: String, ownerUserId: String) {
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
                val closedSignal = kotlinx.coroutines.CompletableDeferred<Unit>()
                var heartbeatJob: Job? = null
                var lastSeq: Long? = null
                val wsUrl = if ('?' in gatewayUrl) "$gatewayUrl&v=10&encoding=json" else "$gatewayUrl?v=10&encoding=json"
                val session = wsConnector.connect(
                    url = wsUrl,
                    listener = object : QqBotWebSocketListener {
                        override fun onOpen() {
                            _running.value = true
                        }

                        override fun onMessage(text: String) {
                            val root = runCatching { json.parseToJsonElement(text).jsonObject }.getOrNull() ?: return
                            root["s"]?.jsonPrimitive?.longOrNull?.let { lastSeq = it }
                            val op = root["op"]?.jsonPrimitive?.intOrNull ?: return
                            when (op) {
                                OP_HELLO -> {
                                    val interval = root["d"]?.jsonObject?.get("heartbeat_interval")
                                        ?.jsonPrimitive?.longOrNull ?: 41_250L
                                    heartbeatJob?.cancel()
                                    heartbeatJob = appScope.launch {
                                        while (isActive) {
                                            delay(interval)
                                            val hb = buildJsonObject {
                                                put("op", OP_HEARTBEAT)
                                                val s = lastSeq
                                                if (s != null) put("d", s) else put("d", null as String?)
                                            }.toString()
                                            activeSession?.send(hb)
                                        }
                                    }
                                    activeSession?.send(buildIdentifyPayload(botToken))
                                }

                                OP_DISPATCH -> {
                                    val eventType = root["t"]?.jsonPrimitive?.contentOrNull.orEmpty()
                                    val data = root["d"] as? JsonObject ?: return
                                    appScope.launch {
                                        handleGatewayEvent(eventType, data, botToken, ownerUserId)
                                    }
                                }
                            }
                        }

                        override fun onClosing(code: Int, reason: String) {
                            heartbeatJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }

                        override fun onClosed(code: Int, reason: String) {
                            heartbeatJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }

                        override fun onFailure(error: Throwable, httpCode: Int?) {
                            heartbeatJob?.cancel()
                            _running.value = false
                            closedSignal.complete(Unit)
                        }
                    },
                )
                activeSession = session
                try {
                    closedSignal.await()
                } finally {
                    heartbeatJob?.cancel()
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
                    ),
                ) ?: return null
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
                    ),
                ) ?: return null
                sendInteractionCallback(botToken, interactionId, interactionToken, reply)
                reply
            }

            else -> null
        }
    }

    private suspend fun fetchGatewayUrl(botToken: String): String? = try {
        httpClient.get(
            url = "$API_BASE/gateway/bot",
            headers = authHeaders(botToken),
        ).use { resp ->
            if (!resp.isSuccessful) return@use null
            val obj = json.parseToJsonElement(resp.body.string()).jsonObject
            obj["url"]?.jsonPrimitive?.contentOrNull
        }
    } catch (ce: CancellationException) {
        throw ce
    } catch (t: Throwable) {
        Timber.w("DiscordCommandListener: gateway fetch failed %s", t.javaClass.simpleName)
        null
    }

    private suspend fun sendChannelReply(
        botToken: String,
        channelId: String,
        reply: RemoteCommandReply,
    ) {
        val payload = buildReplyPayloadJson(reply)
        runCatching {
            httpClient.post(
                url = "$API_BASE/channels/$channelId/messages",
                body = payload,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("DiscordCommandListener: channel reply HTTP %d", resp.code)
                }
            }
        }
    }

    private suspend fun sendInteractionCallback(
        botToken: String,
        interactionId: String,
        interactionToken: String,
        reply: RemoteCommandReply,
    ) {
        val payload = buildInteractionCallbackJson(reply)
        runCatching {
            httpClient.post(
                url = "$API_BASE/interactions/$interactionId/$interactionToken/callback",
                body = payload,
                headers = authHeaders(botToken),
            ).use { resp ->
                if (!resp.isSuccessful) {
                    Timber.w("DiscordCommandListener: interaction callback HTTP %d", resp.code)
                }
            }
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
        private val json = Json { ignoreUnknownKeys = true }

        fun shouldListen(settings: NotificationSettings): Boolean =
            settings.discordCommandListenerEnabled.toPrefBoolean() &&
                settings.discordBotToken.isNotBlank()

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
