package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import timber.log.Timber

/** 单条微信 ClawBot 入站消息。 */
data class WeChatInboundMessage(
    val messageId: String,
    val senderId: String,
    val text: String,
    val isBot: Boolean = false,
    /** 可选服务端创建时间戳（Unix 毫秒），用于 3 分钟新鲜度过滤。 */
    val timestampMs: Long? = null,
)

/** 单次 `getupdates` 轮询结果。 */
data class WeChatUpdatesResult(
    val ok: Boolean,
    val nextCursor: String,
    val messages: List<WeChatInboundMessage> = emptyList(),
    val revoked: Boolean = false,
    val httpCode: Int = 0,
)

/** 单次 `sendmessage` 发送结果。 */
data class WeChatSendResult(
    val ok: Boolean,
    val messageId: String? = null,
    val revoked: Boolean = false,
    val httpCode: Int = 0,
    val errorCode: String? = null,
    val evidence: DeliveryEvidence = if (ok) DeliveryEvidence.Accepted else DeliveryEvidence.Failed(errorCode ?: "send_failed"),
)

/**
 * 微信 ClawBot HTTP 协议客户端（复用项目 [HttpClientHelper]，保留系统代理）。
 *
 * - 响应中 `get_updates_buf` 为空时不覆盖已有游标；
 * - 检测到 `REVOKED` 状态时向上层报告以立即挂起本地绑定；
 * - `sendmessage` 兼容仅返回 `message_id` 字段的成功响应；
 * - 严禁在日志中输出原始聊天文本、Access Token 或用户敏感信息。
 */
class WeChatClawBotApiClient(
    private val httpClient: HttpClientHelper,
) {
    private val json = Json { ignoreUnknownKeys = true }

    /** 拉取新消息；若响应 `get_updates_buf` 为空，原样保留 [currentCursor]。 */
    suspend fun fetchUpdates(
        baseUrl: String,
        botToken: String,
        currentCursor: String,
    ): WeChatUpdatesResult {
        val endpoint = normalizeEndpoint(baseUrl, "getupdates") ?: return WeChatUpdatesResult(
            ok = false,
            nextCursor = currentCursor,
        )
        val payload = buildJsonObject {
            put("get_updates_buf", currentCursor)
        }.toString()
        val headers = mapOf("Authorization" to "Bearer $botToken")

        return try {
            httpClient.post(url = endpoint, body = payload, headers = headers).use { resp ->
                val rawBody = resp.body.string()
                if (!resp.isSuccessful) {
                    val isRevoked = resp.code == 401 || resp.code == 403 || rawBody.contains("REVOKED", ignoreCase = true)
                    Timber.w("WeChatClawBotApiClient: getupdates HTTP %d revoked=%s", resp.code, isRevoked)
                    return WeChatUpdatesResult(
                        ok = false,
                        nextCursor = currentCursor,
                        revoked = isRevoked,
                        httpCode = resp.code,
                    )
                }
                parseUpdatesBody(rawBody, currentCursor, resp.code)
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("WeChatClawBotApiClient: getupdates error %s", t.javaClass.simpleName)
            WeChatUpdatesResult(ok = false, nextCursor = currentCursor)
        }
    }

    /** 发送回复消息；发包前先校验 Unicode 标量数上限（>1800 拒绝为 `weixin_too_long`），兼容仅返回 `message_id` 的成功响应。 */
    suspend fun sendMessage(
        baseUrl: String,
        botToken: String,
        recipientId: String,
        text: String,
        noRedirectNoRetry: Boolean = false,
    ): WeChatSendResult {
        val scalarCount = text.codePointCount(0, text.length)
        if (scalarCount > MAX_TEXT_SCALAR_COUNT) {
            Timber.w("WeChatClawBotApiClient: sendmessage rejected preflight errorCode=%s", ERROR_CODE_TOO_LONG)
            return WeChatSendResult(
                ok = false,
                errorCode = ERROR_CODE_TOO_LONG,
                evidence = DeliveryEvidence.Failed(ERROR_CODE_TOO_LONG),
            )
        }
        val endpoint = normalizeEndpoint(baseUrl, "sendmessage") ?: return WeChatSendResult(
            ok = false,
            errorCode = "invalid_endpoint",
            evidence = DeliveryEvidence.Failed("invalid_endpoint"),
        )
        val payload = buildJsonObject {
            put("to_user_id", recipientId)
            put("text", text)
        }.toString()
        val headers = mapOf("Authorization" to "Bearer $botToken")

        return try {
            val response = if (noRedirectNoRetry) {
                httpClient.postNoRedirectNoRetry(url = endpoint, body = payload, headers = headers)
            } else {
                httpClient.post(url = endpoint, body = payload, headers = headers)
            }
            response.use { resp ->
                val rawBody = resp.body.string()
                if (!resp.isSuccessful) {
                    val isRevoked = resp.code == 401 || resp.code == 403 || rawBody.contains("REVOKED", ignoreCase = true)
                    Timber.w("WeChatClawBotApiClient: sendmessage HTTP %d revoked=%s", resp.code, isRevoked)
                    val code = if (isRevoked) "revoked" else "http_${resp.code}"
                    return WeChatSendResult(
                        ok = false,
                        revoked = isRevoked,
                        httpCode = resp.code,
                        errorCode = code,
                        evidence = DeliveryEvidence.Failed(code),
                    )
                }
                parseSendBody(rawBody, resp.code)
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("WeChatClawBotApiClient: sendmessage error %s", t.javaClass.simpleName)
            WeChatSendResult(
                ok = false,
                errorCode = "network_error",
                evidence = DeliveryEvidence.Unknown,
            )
        }
    }

    internal fun parseUpdatesBody(rawBody: String, currentCursor: String, httpCode: Int = 200): WeChatUpdatesResult {
        val root = runCatching { json.parseToJsonElement(rawBody).jsonObject }.getOrNull()
            ?: return WeChatUpdatesResult(ok = false, nextCursor = currentCursor, httpCode = httpCode)

        val statusStr = root.stringField("status")
        if (statusStr.equals("REVOKED", ignoreCase = true)) {
            return WeChatUpdatesResult(
                ok = false,
                nextCursor = currentCursor,
                revoked = true,
                httpCode = httpCode,
            )
        }

        // 关键兼容：空 get_updates_buf 绝不覆盖已有游标
        val returnedCursor = root.stringField("get_updates_buf")
        val nextCursor = if (returnedCursor.isNotEmpty()) returnedCursor else currentCursor

        val rawMsgs = (root["messages"] as? JsonArray)
            ?: (root["updates"] as? JsonArray)
            ?: (root["msgs"] as? JsonArray)
        val messages = rawMsgs.orEmpty().mapNotNull { el ->
            val obj = el as? JsonObject ?: return@mapNotNull null
            val msgId = obj.stringField("message_id")
                .ifBlank { obj.stringField("msg_id") }
                .ifBlank { obj.stringField("id") }
            val senderId = obj.stringField("sender_id")
                .ifBlank { obj.stringField("from_user_id") }
                .ifBlank { obj.stringField("user_id") }
            val text = obj.stringField("text").ifBlank { obj.stringField("content") }
            val isBot = (obj["is_bot"] as? JsonPrimitive)?.booleanOrNull ?: false
            if (senderId.isBlank() || (msgId.isBlank() && text.isBlank())) return@mapNotNull null
            WeChatInboundMessage(
                messageId = msgId,
                senderId = senderId,
                text = text,
                isBot = isBot,
                timestampMs = extractTimestampMs(obj),
            )
        }
        return WeChatUpdatesResult(
            ok = true,
            nextCursor = nextCursor,
            messages = messages,
            revoked = false,
            httpCode = httpCode,
        )
    }

    internal fun parseSendBody(rawBody: String, httpCode: Int = 200): WeChatSendResult {
        val root = runCatching { json.parseToJsonElement(rawBody).jsonObject }.getOrNull()
            ?: return WeChatSendResult(
                ok = false,
                httpCode = httpCode,
                errorCode = "invalid_json",
                evidence = DeliveryEvidence.Failed("invalid_json"),
            )

        val statusStr = root.stringField("status")
        if (statusStr.equals("REVOKED", ignoreCase = true)) {
            return WeChatSendResult(
                ok = false,
                revoked = true,
                httpCode = httpCode,
                errorCode = "revoked",
                evidence = DeliveryEvidence.Failed("revoked"),
            )
        }

        val messageId = root.stringField("message_id").takeIf(String::isNotEmpty)
        val okFlag = (root["ok"] as? JsonPrimitive)?.booleanOrNull
        val errCode = (root["errcode"] as? JsonPrimitive)?.intOrNull

        // 关键兼容：即使响应缺少 ok/errcode，只要返回了非空 message_id 且未报错即视为成功
        val isSuccess = when {
            errCode != null -> errCode == 0
            okFlag != null -> okFlag
            messageId != null -> true
            else -> false
        }
        val failureCode = if (isSuccess) null else (errCode?.let { "errcode_$it" } ?: "send_failed")
        return WeChatSendResult(
            ok = isSuccess,
            messageId = messageId,
            revoked = false,
            httpCode = httpCode,
            errorCode = failureCode,
            evidence = if (isSuccess) DeliveryEvidence.Accepted else DeliveryEvidence.Failed(failureCode ?: "send_failed"),
        )
    }

    private fun normalizeEndpoint(baseUrl: String, action: String): String? {
        val trimmed = baseUrl.trim().trimEnd('/')
        if (trimmed.isEmpty()) return null
        if (!trimmed.startsWith("https://") && !trimmed.startsWith("http://")) return null
        return "$trimmed/$action"
    }

    private fun JsonObject.stringField(key: String): String {
        return (this[key] as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
    }

    private fun extractTimestampMs(obj: JsonObject): Long? {
        for (key in TIMESTAMP_KEYS) {
            val prim = obj[key] as? JsonPrimitive ?: continue
            val raw = prim.longOrNull ?: prim.contentOrNull?.trim()?.toLongOrNull() ?: continue
            if (raw >= 1_000_000_000_000L) return raw
            if (raw >= 1_000_000_000L) return raw * 1_000L
        }
        return null
    }

    companion object {
        private val TIMESTAMP_KEYS = arrayOf(
            "create_time_ms",
            "create_time",
            "timestamp",
            "send_time_ms",
            "send_time",
        )
        const val MAX_CHUNK_CHARS: Int = 1800
        const val MAX_TEXT_SCALAR_COUNT: Int = 1800
        const val ERROR_CODE_TOO_LONG: String = "weixin_too_long"

        /** 按微信长文本上限（默认 1800 Unicode 标量）切分回复，优先在换行处断开。 */
        fun chunkReplyText(text: String, maxChars: Int = MAX_CHUNK_CHARS): List<String> {
            val safeLimit = maxChars.coerceAtLeast(1)
            if (text.isEmpty()) return emptyList()
            if (text.codePointCount(0, text.length) <= safeLimit) return listOf(text)

            val chunks = mutableListOf<String>()
            var start = 0
            while (start < text.length) {
                var end = start
                var scalars = 0
                while (end < text.length && scalars < safeLimit) {
                    val cp = text.codePointAt(end)
                    end += Character.charCount(cp)
                    scalars++
                }
                if (end == text.length) {
                    chunks.add(text.substring(start, end))
                    break
                }
                val newlineIdx = text.lastIndexOf('\n', end - 1)
                val splitAt = if (newlineIdx > start + (end - start) / 2) newlineIdx + 1 else end
                chunks.add(text.substring(start, splitAt))
                start = splitAt
            }
            return chunks
        }
    }
}
