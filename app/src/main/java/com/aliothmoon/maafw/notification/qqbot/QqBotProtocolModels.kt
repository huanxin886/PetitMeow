package com.aliothmoon.maafw.notification.qqbot

import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotForegroundBridge
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.bot.BotSessionState
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketListener
import com.aliothmoon.maafw.bot.BotWebSocketSession
import com.aliothmoon.maafw.bot.OkHttpBotWebSocketConnector
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/**
 * QQ 机器人开放平台 API v2 端点与常量（对齐 2026-08-10 统一域名规范 `api.bot.qq.com`）。
 */
object QqBotApiEndpoints {
    const val PROVIDER_ID: String = "QQBot"
    const val DEFAULT_TOKEN_URL: String = "https://api.bot.qq.com/app/getAppAccessToken"
    const val DEFAULT_API_BASE_URL: String = "https://api.bot.qq.com"
    const val SANDBOX_API_BASE_URL: String = "https://sandbox.api.sgroup.qq.com"

    /** GROUP_AND_C2C_EVENT (1 << 25 = 33554432)，覆盖单聊 `C2C_MESSAGE_CREATE` 事件。 */
    const val INTENT_GROUP_AND_C2C: Int = 1 shl 25

    const val MSG_TYPE_PLAIN: Int = 0
    const val MSG_TYPE_MARKDOWN: Int = 2

    fun resolveApiBaseUrl(sandbox: Boolean, overrideBaseUrl: String? = null): String {
        val custom = overrideBaseUrl?.trim()?.trimEnd('/')
        if (!custom.isNullOrEmpty()) return custom
        return if (sandbox) SANDBOX_API_BASE_URL else DEFAULT_API_BASE_URL
    }
}

/** QQ Bot 排版模式：默认优先发送原生 Markdown，遇权限/格式拒收自动降级为精排纯文本。 */
enum class QqBotMarkdownMode(val wire: String) {
    AUTO("auto"),
    PLAIN("plain"),
    TEMPLATE("template"),
    ;

    companion object {
        fun fromWire(raw: String?): QqBotMarkdownMode = when (raw?.trim()?.lowercase()) {
            "plain" -> PLAIN
            "template" -> TEMPLATE
            else -> AUTO
        }
    }
}

/** 内部传递的 QQ Bot 鉴权凭据；重写 [toString] 彻底阻断日志回显密钥。 */
data class QqBotCredentials(
    val appId: String,
    val appSecret: String,
    val secretFingerprint: String,
) {
    override fun toString(): String =
        "QqBotCredentials(appId=${appId.take(4)}***, fp=${secretFingerprint.take(6)})"
}

/** 专用宽容 JSON 编解码器：`explicitNulls = false` 避免向 QQ API 发出多余 `null` 字段。 */
@OptIn(ExperimentalSerializationApi::class)
internal val qqBotJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = false
    explicitNulls = false
    isLenient = true
}

@Serializable
internal data class QqBotTokenRequest(
    val appId: String,
    val clientSecret: String,
)

@Serializable
internal data class QqBotMarkdownParam(
    val key: String,
    val values: List<String>,
)

@Serializable
internal data class QqBotMarkdownBody(
    val content: String? = null,
    @SerialName("custom_template_id") val customTemplateId: String? = null,
    val params: List<QqBotMarkdownParam>? = null,
)

@Serializable
internal data class QqBotSendMessageRequest(
    val content: String? = null,
    @SerialName("msg_type") val msgType: Int,
    val markdown: QqBotMarkdownBody? = null,
    val keyboard: JsonObject? = null,
    @SerialName("msg_id") val msgId: String? = null,
    @SerialName("msg_seq") val msgSeq: Int? = null,
    @SerialName("event_id") val eventId: String? = null,
)

@Serializable
internal data class QqBotGatewayResponse(
    val url: String = "",
    val code: Int? = null,
    val message: String? = null,
)

/** QQ Bot OpenAPI / Token 错误码常量（来源于官方 API v2 错误码表）。 */
object QqBotErrorCodes {
    const val TOKEN_RATE_LIMITED: Int = 100001
    const val TOKEN_BOT_NOT_FOUND: Int = 10004
    const val TOKEN_APPID_INVALID: Int = 100007
    const val TOKEN_SECRET_INVALID: Int = 100016

    const val AUTH_TOKEN_INVALID: Int = 11243
    const val AUTH_APPID_INVALID: Int = 11251
    const val NO_APP_PERMISSION: Int = 11253
    const val IP_NOT_IN_WHITELIST: Int = 11298
    const val IP_NOT_IN_WHITELIST_V2: Int = 40023002

    const val RATE_LIMITED_V2: Int = 40034100
    const val PROACTIVE_NO_PERMISSION: Int = 40034105
    const val NOT_FRIEND: Int = 40054004
    const val MESSAGE_DEDUPLICATED: Int = 40054005
    const val USER_REJECTED_PROACTIVE: Int = 40054013

    /** 命中这些错误码时自动递增 `msg_seq` 无感降级为 `msg_type = 0` 精排纯文本卡片。 */
    val MARKDOWN_FALLBACK_CODES: Set<Int> = setOf(
        11253,
        22006,
        304014,
        304036,
        40034011,
        40034124,
        40034127,
        50055,
        50056,
    )

    /** 命中这些错误码时自动递增 `msg_seq` 剥离 `keyboard` 降级为纯 Markdown（随后必要时再降级纯文本）。 */
    val KEYBOARD_FALLBACK_CODES: Set<Int> = MARKDOWN_FALLBACK_CODES + setOf(
        304045,
        304046,
        40034012,
        40034128,
        40034129,
        50057,
    )

    val AUTH_FAILURE_CODES: Set<Int> = setOf(
        TOKEN_BOT_NOT_FOUND,
        TOKEN_APPID_INVALID,
        TOKEN_SECRET_INVALID,
        AUTH_TOKEN_INVALID,
        AUTH_APPID_INVALID,
    )

    val IP_WHITELIST_CODES: Set<Int> = setOf(
        IP_NOT_IN_WHITELIST,
        IP_NOT_IN_WHITELIST_V2,
    )

    val PROACTIVE_REJECTED_CODES: Set<Int> = setOf(
        USER_REJECTED_PROACTIVE,
        PROACTIVE_NO_PERMISSION,
    )
}

/** QQ Bot C2C 消息发送结果，统一区分成功、明确失败与瞬态可重试故障。 */
sealed interface QqBotSendResult {
    data class Success(
        val messageId: String? = null,
        val degradedToPlain: Boolean = false,
        val degradedKeyboard: Boolean = false,
    ) : QqBotSendResult

    data class Failed(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotSendResult

    data class Transient(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotSendResult
}

/** QQ WebSocket Gateway Opcode 常量。 */
object QqBotWsOpcode {
    const val DISPATCH: Int = 0
    const val HEARTBEAT: Int = 1
    const val IDENTIFY: Int = 2
    const val RESUME: Int = 6
    const val RECONNECT: Int = 7
    const val INVALID_SESSION: Int = 9
    const val HELLO: Int = 10
    const val HEARTBEAT_ACK: Int = 11
}

/** QQ WebSocket Close Code 分类常量。 */
object QqBotWsCloseCode {
    const val INVALID_OPCODE: Int = 4001
    const val INVALID_PAYLOAD: Int = 4002
    const val INVALID_SESSION_ID: Int = 4006
    const val INVALID_SEQ: Int = 4007
    const val RATE_LIMITED: Int = 4008
    const val SESSION_EXPIRED: Int = 4009
    const val INVALID_SHARD: Int = 4010
    const val INVALID_API_VERSION: Int = 4012
    const val INVALID_INTENTS: Int = 4013
    const val DISALLOWED_INTENTS: Int = 4014
    const val BOT_OFFLINE_SANDBOX_ONLY: Int = 4914
    const val BOT_BANNED: Int = 4915

    /** 不可恢复关闭码：收到后必须停止自动重连并在 UI 展示明确告警。 */
    val FATAL_NON_RECOVERABLE: Set<Int> = setOf(
        INVALID_OPCODE,
        INVALID_PAYLOAD,
        INVALID_SHARD,
        INVALID_API_VERSION,
        INVALID_INTENTS,
        DISALLOWED_INTENTS,
        BOT_OFFLINE_SANDBOX_ONLY,
        BOT_BANNED,
    )
}

@Serializable
internal data class QqBotWsPayload(
    val op: Int,
    val d: JsonElement? = null,
    val s: Long? = null,
    val t: String? = null,
    val id: String? = null,
)

@Serializable
data class QqBotC2CAuthor(
    val id: String = "",
    @SerialName("user_openid") val userOpenId: String = "",
    @SerialName("union_openid") val unionOpenId: String = "",
    val bot: Boolean = false,
) {
    /** 优先取标准单聊 `user_openid`，缺失时回落 `id`。 */
    fun effectiveOpenId(): String = userOpenId.trim().ifEmpty { id.trim() }
}

@Serializable
data class QqBotC2CMessageEvent(
    val id: String = "",
    val author: QqBotC2CAuthor = QqBotC2CAuthor(),
    val content: String = "",
    val timestamp: String = "",
)

/** 预留 `INTERACTION_CREATE` 事件安全解析模型（不强依赖回调型高危权限）。 */
@Serializable
data class QqBotInteractionData(
    val resolved: JsonObject? = null,
    @SerialName("button_data") val buttonData: String = "",
    @SerialName("button_id") val buttonId: String = "",
)

@Serializable
data class QqBotInteractionEvent(
    val id: String = "",
    @SerialName("chat_type") val chatType: Int = 0,
    @SerialName("user_openid") val userOpenId: String = "",
    val data: QqBotInteractionData? = null,
)

/** QQ WebSocket Gateway 协议控制帧与致命关闭码文案映射（拆出以保持 GatewayManager 体积精简）。 */
internal object QqBotWsFrames {
    fun buildIdentifyPayload(accessToken: String): String = buildJsonObject {
        put("op", QqBotWsOpcode.IDENTIFY)
        put(
            "d",
            buildJsonObject {
                put("token", "QQBot $accessToken")
                put("intents", QqBotApiEndpoints.INTENT_GROUP_AND_C2C)
                put(
                    "shard",
                    buildJsonArray {
                        add(JsonPrimitive(0))
                        add(JsonPrimitive(1))
                    },
                )
                put(
                    "properties",
                    buildJsonObject {
                        put("\$os", "android")
                        put("\$browser", "PetitMeow")
                        put("\$device", "PetitMeow")
                    },
                )
            },
        )
    }.toString()

    fun buildResumePayload(accessToken: String, sessionId: String, seq: Long): String = buildJsonObject {
        put("op", QqBotWsOpcode.RESUME)
        put(
            "d",
            buildJsonObject {
                put("token", "QQBot $accessToken")
                put("session_id", sessionId)
                put("seq", seq)
            },
        )
    }.toString()

    fun buildHeartbeatPayload(lastSeq: Long?): String = buildJsonObject {
        put("op", QqBotWsOpcode.HEARTBEAT)
        if (lastSeq != null) {
            put("d", lastSeq)
        } else {
            put("d", JsonNull)
        }
    }.toString()

    fun mapFatalCloseCode(code: Int): UiText = when (code) {
        QqBotWsCloseCode.DISALLOWED_INTENTS -> uiTextOf(R.string.qqbot_gateway_err_disallowed_intent)
        QqBotWsCloseCode.BOT_OFFLINE_SANDBOX_ONLY -> uiTextOf(R.string.qqbot_gateway_err_sandbox_only)
        QqBotWsCloseCode.BOT_BANNED -> uiTextOf(R.string.qqbot_gateway_err_bot_banned)
        else -> uiTextOf(R.string.qqbot_gateway_err_protocol_fmt, code)
    }
}

/** QQ Bot WebSocket Gateway 生命周期阶段。 */
enum class QqBotGatewayPhase {
    DISABLED,
    MISSING_CONFIG,
    CONNECTING,
    CONNECTED,
    RECONNECTING,
    ERROR_STOPPED,
    ;

    fun toBotSessionState(): BotSessionState = when (this) {
        DISABLED -> BotSessionState.DISABLED
        MISSING_CONFIG -> BotSessionState.MISSING_CONFIG
        CONNECTING -> BotSessionState.CONNECTING
        CONNECTED -> BotSessionState.ONLINE
        RECONNECTING -> BotSessionState.RECONNECTING
        ERROR_STOPPED -> BotSessionState.ERROR
    }
}

/** 对外暴露给设置页与前台服务通知栏的不可变运行态快照（绝不含任何密钥或 Token）。 */
@Immutable
data class QqBotGatewayState(
    val phase: QqBotGatewayPhase = QqBotGatewayPhase.DISABLED,
    val fgsActive: Boolean = false,
    val fgsDegraded: Boolean = false,
    val lastError: UiText? = null,
    val closeCode: Int? = null,
    val receivedCommands: Long = 0L,
) {
    val isOnline: Boolean get() = phase == QqBotGatewayPhase.CONNECTED
    val isActiveOrConnecting: Boolean
        get() = phase == QqBotGatewayPhase.CONNECTING ||
            phase == QqBotGatewayPhase.CONNECTED ||
            phase == QqBotGatewayPhase.RECONNECTING

    fun toBotSessionSnapshot(updatedAtMs: Long = System.currentTimeMillis()): BotSessionSnapshot =
        BotSessionSnapshot(
            platformId = BotPlatformIds.QQ,
            state = phase.toBotSessionState(),
            lastError = lastError,
            closeCode = closeCode,
            receivedCommands = receivedCommands,
            fgsActive = fgsActive,
            fgsDegraded = fgsDegraded,
            updatedAtMs = updatedAtMs,
        )
}

/** Phase U4 兼容别名：通用 WS 与前台服务抽象已抽离至 `com.aliothmoon.maafw.bot`。 */
typealias QqBotGatewayForegroundBridge = BotForegroundBridge
typealias QqBotWebSocketSession = BotWebSocketSession
typealias QqBotWebSocketListener = BotWebSocketListener
typealias QqBotWebSocketConnector = BotWebSocketConnector
typealias OkHttpQqBotWebSocketConnector = OkHttpBotWebSocketConnector
