package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.provider.DeliveryAbortedByGuardException
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonObject
import timber.log.Timber
import java.io.IOException
import java.net.URLEncoder
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicInteger

/**
 * 针对同一 `msg_id` 递增分配 `msg_seq`（1, 2, 3...），规避 QQ API `40054005` 去重拒收。
 *
 * `msg_id` 官方有效期 60 分钟；这里保留 65 分钟 TTL 并在超容时按最旧条目淘汰。
 */
class MsgSeqAllocator(
    private val clock: () -> Long = System::currentTimeMillis,
    private val ttlMs: Long = DEFAULT_TTL_MS,
    private val maxEntries: Int = DEFAULT_MAX_ENTRIES,
) {
    private data class Entry(
        val counter: AtomicInteger,
        var lastTouchedMs: Long,
    )

    private val lock = Any()
    private val entries = LinkedHashMap<String, Entry>(64, 0.75f, true)

    fun nextSeq(msgId: String): Int {
        val key = msgId.trim()
        if (key.isEmpty()) return 1
        val now = clock()
        return synchronized(lock) {
            pruneLocked(now)
            val existing = entries[key]
            if (existing != null) {
                existing.lastTouchedMs = now
                existing.counter.incrementAndGet()
            } else {
                val created = Entry(AtomicInteger(1), now)
                entries[key] = created
                pruneOverflowLocked()
                1
            }
        }
    }

    private fun pruneLocked(nowMs: Long) {
        val it = entries.entries.iterator()
        while (it.hasNext()) {
            val entry = it.next().value
            if (nowMs - entry.lastTouchedMs > ttlMs) {
                it.remove()
            } else {
                // LinkedHashMap 按访问序排列，首个未过期节点后的项均更新
                break
            }
        }
    }

    private fun pruneOverflowLocked() {
        val it = entries.entries.iterator()
        while (entries.size > maxEntries && it.hasNext()) {
            it.next()
            it.remove()
        }
    }

    companion object {
        const val DEFAULT_TTL_MS: Long = 65L * 60L * 1_000L
        const val DEFAULT_MAX_ENTRIES: Int = 1024
    }
}

/** Gateway 地址获取结果。 */
sealed interface QqBotGatewayUrlResult {
    data class Success(val url: String) : QqBotGatewayUrlResult
    data class Failed(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotGatewayUrlResult

    data class Transient(
        val message: UiText,
        val errCode: Int? = null,
        val httpCode: Int = 0,
        val rawReason: String = "",
    ) : QqBotGatewayUrlResult
}

/**
 * QQ 官方 Bot API v2 客户端。
 *
 * 能力边界：
 * - `GET /gateway` 获取 WebSocket 接入地址；
 * - `POST /v2/users/{openid}/messages` 发送私聊主动推送或被动回复（带 `msg_id` + 递增 `msg_seq`）；
 * - `AUTO` / `TEMPLATE` 模式下优先发送 `msg_type = 2` 原生/模板 Markdown，命中权限或语法拒收码
 *   （[QqBotErrorCodes.MARKDOWN_FALLBACK_CODES]）时**自动递增 `msg_seq` 无感降级为 `msg_type = 0` 精排纯文本**；
 * - 遇 HTTP 401 或 `11243` 自动作废旧 Token、单飞刷新后重试一次；
 * - 对 IP 白名单错误（`11298`/`40023002`）与拒收主动消息（`40054013`/`40034105`）映射精准可操作指引。
 */
class QqBotApiClient(
    private val httpClient: HttpClientHelper,
    private val tokenManager: QqBotTokenManager,
    private val seqAllocator: MsgSeqAllocator = MsgSeqAllocator(),
    private val apiBaseUrlOverride: String? = null,
) {
    /** 请求 `GET /gateway` 获取 WSS 入口地址。 */
    suspend fun getGatewayUrl(
        credentials: QqBotCredentials,
        sandbox: Boolean = false,
    ): QqBotGatewayUrlResult {
        return when (val tokenRes = tokenManager.getAccessToken(credentials)) {
            is QqBotTokenResult.Failed -> QqBotGatewayUrlResult.Failed(
                message = tokenRes.message,
                errCode = tokenRes.errCode,
                httpCode = tokenRes.httpCode,
                rawReason = tokenRes.rawReason,
            )

            is QqBotTokenResult.Transient -> QqBotGatewayUrlResult.Transient(
                message = tokenRes.message,
                errCode = tokenRes.errCode,
                httpCode = tokenRes.httpCode,
                rawReason = tokenRes.rawReason,
            )

            is QqBotTokenResult.Success -> executeGetGatewayUrl(
                credentials = credentials,
                accessToken = tokenRes.accessToken,
                sandbox = sandbox,
                allowTokenRetry = true,
            )
        }
    }

    /**
     * 发送单聊消息（支持主动推送、带 [replyToMsgId] 的被动回复及可选 Inline [keyboard] 快捷按钮）。
     *
     * 阶梯无感降级（非 `PLAIN` 模式下，严格递增 `msg_seq` 规避 `40054005`）：
     * 1. `msg_type = 2`（Markdown）+ `keyboard`（若有）；
     * 2. 命中平台键盘/权限拒收码 -> 剥离 `keyboard` 降级为 `msg_type = 2`（纯 Markdown）；
     * 3. 再命中 Markdown 权限/语法拒收码 -> 降级为 `msg_type = 0`（精排纯文本，剥离 `keyboard`）。
     */
    suspend fun sendC2CMessage(
        credentials: QqBotCredentials,
        targetOpenId: String,
        markdownContent: String,
        plainContent: String,
        markdownMode: QqBotMarkdownMode = QqBotMarkdownMode.AUTO,
        templateId: String = "",
        sandbox: Boolean = false,
        replyToMsgId: String? = null,
        keyboard: JsonObject? = null,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ): QqBotSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val openId = targetOpenId.trim()
        if (openId.isEmpty()) {
            return QqBotSendResult.Failed(uiTextOf(R.string.notification_err_qqbot_openid_empty))
        }
        val token = when (val tokenRes = tokenManager.getAccessToken(credentials)) {
            is QqBotTokenResult.Failed -> return QqBotSendResult.Failed(
                message = tokenRes.message,
                errCode = tokenRes.errCode,
                httpCode = tokenRes.httpCode,
                rawReason = tokenRes.rawReason,
            )

            is QqBotTokenResult.Transient -> return QqBotSendResult.Transient(
                message = tokenRes.message,
                errCode = tokenRes.errCode,
                httpCode = tokenRes.httpCode,
                rawReason = tokenRes.rawReason,
            )

            is QqBotTokenResult.Success -> tokenRes.accessToken
        }

        val normalizedReplyId = replyToMsgId?.trim()?.takeIf(String::isNotEmpty)
        val cleanTemplateId = templateId.trim()
        // PLAIN 模式绝不附带 keyboard 或 markdown 字段
        val effectiveKeyboard = if (markdownMode == QqBotMarkdownMode.PLAIN) null else keyboard
        val firstPayload = buildMessageRequest(
            mode = markdownMode,
            markdownContent = markdownContent,
            plainContent = plainContent,
            templateId = cleanTemplateId,
            replyToMsgId = normalizedReplyId,
            keyboard = effectiveKeyboard,
        )

        var lastError = when (
            val firstAttempt = postMessageWithTokenRetry(
                credentials = credentials,
                initialToken = token,
                openId = openId,
                sandbox = sandbox,
                deliveryGuard = deliveryGuard,
                segmentIndex = 0,
                requestBuilder = { firstPayload },
            )
        ) {
            is AttemptOutcome.Success ->
                return QqBotSendResult.Success(
                    messageId = firstAttempt.messageId,
                    degradedToPlain = false,
                    degradedKeyboard = false,
                )

            is AttemptOutcome.Error -> firstAttempt
        }

        var keyboardStripped = false
        val shouldFallbackStripKeyboard = firstPayload.msgType == QqBotApiEndpoints.MSG_TYPE_MARKDOWN &&
            effectiveKeyboard != null &&
            lastError.errCode in QqBotErrorCodes.KEYBOARD_FALLBACK_CODES

        if (shouldFallbackStripKeyboard) {
            if (deliveryGuard != null && !deliveryGuard.canDeliver(1)) {
                throw DeliveryAbortedByGuardException()
            }
            keyboardStripped = true
            Timber.i(
                "QqBotApiClient: markdown+keyboard rejected (errCode=%s), degrading to markdown without keyboard",
                lastError.errCode,
            )
            val mdOnlyPayload = buildMessageRequest(
                mode = markdownMode,
                markdownContent = markdownContent,
                plainContent = plainContent,
                templateId = cleanTemplateId,
                replyToMsgId = normalizedReplyId,
                keyboard = null,
            )
            val freshToken = (tokenManager.getAccessToken(credentials) as? QqBotTokenResult.Success)?.accessToken ?: token
            when (
                val mdOnlyAttempt = postMessageWithTokenRetry(
                    credentials = credentials,
                    initialToken = freshToken,
                    openId = openId,
                    sandbox = sandbox,
                    deliveryGuard = deliveryGuard,
                    segmentIndex = 1,
                    requestBuilder = { mdOnlyPayload },
                )
            ) {
                is AttemptOutcome.Success ->
                    return QqBotSendResult.Success(
                        messageId = mdOnlyAttempt.messageId,
                        degradedToPlain = false,
                        degradedKeyboard = true,
                    )

                is AttemptOutcome.Error -> lastError = mdOnlyAttempt
            }
        }

        val shouldFallbackToPlain = firstPayload.msgType == QqBotApiEndpoints.MSG_TYPE_MARKDOWN &&
            lastError.errCode in QqBotErrorCodes.MARKDOWN_FALLBACK_CODES

        if (!shouldFallbackToPlain) {
            return lastError.toSendResult()
        }

        if (deliveryGuard != null && !deliveryGuard.canDeliver(2)) {
            throw DeliveryAbortedByGuardException()
        }

        Timber.i(
            "QqBotApiClient: markdown rejected (errCode=%s), auto-degrading to plain text card",
            lastError.errCode,
        )

        // 自动降级为 msg_type = 0 纯文本卡片；被动回复必须递增 msg_seq 避免 40054005 去重
        val fallbackPayload = QqBotSendMessageRequest(
            content = plainContent,
            msgType = QqBotApiEndpoints.MSG_TYPE_PLAIN,
            keyboard = null,
            msgId = normalizedReplyId,
            msgSeq = normalizedReplyId?.let(seqAllocator::nextSeq),
        )
        val freshToken = (tokenManager.getAccessToken(credentials) as? QqBotTokenResult.Success)?.accessToken ?: token
        val fallbackAttempt = postMessageWithTokenRetry(
            credentials = credentials,
            initialToken = freshToken,
            openId = openId,
            sandbox = sandbox,
            deliveryGuard = deliveryGuard,
            segmentIndex = 2,
            requestBuilder = { fallbackPayload },
        )
        return when (fallbackAttempt) {
            is AttemptOutcome.Success -> QqBotSendResult.Success(
                messageId = fallbackAttempt.messageId,
                degradedToPlain = true,
                degradedKeyboard = keyboardStripped,
            )

            is AttemptOutcome.Error -> fallbackAttempt.toSendResult()
        }
    }

    private suspend fun executeGetGatewayUrl(
        credentials: QqBotCredentials,
        accessToken: String,
        sandbox: Boolean,
        allowTokenRetry: Boolean,
    ): QqBotGatewayUrlResult {
        val url = "${QqBotApiEndpoints.resolveApiBaseUrl(sandbox, apiBaseUrlOverride)}/gateway"
        val response = try {
            httpClient.get(
                url = url,
                headers = mapOf("Authorization" to "QQBot $accessToken"),
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: IOException) {
            return QqBotGatewayUrlResult.Transient(
                message = uiTextOf(R.string.notification_err_network),
                rawReason = e.javaClass.simpleName,
            )
        } catch (t: Throwable) {
            return QqBotGatewayUrlResult.Transient(
                message = uiTextOf(R.string.notification_err_network),
                rawReason = t.javaClass.simpleName,
            )
        }

        val httpCode = response.code
        val rawBody = try {
            response.readBody()
        } catch (e: CancellationException) {
            throw e
        } catch (_: Throwable) {
            ""
        }
        val parsed = runCatching { qqBotJson.parseToJsonElement(rawBody) as? JsonObject }.getOrNull()
        val errCode = parsed?.readInt("err_code") ?: parsed?.readInt("code")
        val errMsg = parsed?.readString("message") ?: parsed?.readString("msg")

        if (allowTokenRetry && isTokenExpiredError(httpCode, errCode)) {
            tokenManager.invalidate(accessToken)
            return when (val refreshed = tokenManager.getAccessToken(credentials, forceRefresh = true)) {
                is QqBotTokenResult.Success -> executeGetGatewayUrl(
                    credentials = credentials,
                    accessToken = refreshed.accessToken,
                    sandbox = sandbox,
                    allowTokenRetry = false,
                )

                is QqBotTokenResult.Failed -> QqBotGatewayUrlResult.Failed(
                    message = refreshed.message,
                    errCode = refreshed.errCode,
                    httpCode = refreshed.httpCode,
                    rawReason = refreshed.rawReason,
                )

                is QqBotTokenResult.Transient -> QqBotGatewayUrlResult.Transient(
                    message = refreshed.message,
                    errCode = refreshed.errCode,
                    httpCode = refreshed.httpCode,
                    rawReason = refreshed.rawReason,
                )
            }
        }

        if (errCode != null && errCode != 0) {
            val mapped = mapApiError(httpCode, errCode, errMsg)
            return when (mapped) {
                is QqBotSendResult.Transient -> QqBotGatewayUrlResult.Transient(
                    message = mapped.message,
                    errCode = mapped.errCode,
                    httpCode = mapped.httpCode,
                    rawReason = mapped.rawReason,
                )

                is QqBotSendResult.Failed -> QqBotGatewayUrlResult.Failed(
                    message = mapped.message,
                    errCode = mapped.errCode,
                    httpCode = mapped.httpCode,
                    rawReason = mapped.rawReason,
                )

                is QqBotSendResult.Success -> QqBotGatewayUrlResult.Failed(
                    message = uiTextOf(R.string.notification_err_network),
                )
            }
        }

        val wsUrl = parsed?.readString("url")?.trim().orEmpty()
        if (httpCode in 200..299 && wsUrl.startsWith("ws")) {
            return QqBotGatewayUrlResult.Success(wsUrl)
        }

        val mapped = mapApiError(httpCode, errCode, errMsg)
        return when (mapped) {
            is QqBotSendResult.Transient -> QqBotGatewayUrlResult.Transient(
                message = mapped.message,
                errCode = mapped.errCode,
                httpCode = mapped.httpCode,
                rawReason = mapped.rawReason,
            )

            is QqBotSendResult.Failed -> QqBotGatewayUrlResult.Failed(
                message = mapped.message,
                errCode = mapped.errCode,
                httpCode = mapped.httpCode,
                rawReason = mapped.rawReason,
            )

            is QqBotSendResult.Success -> QqBotGatewayUrlResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_gateway_invalid),
                httpCode = httpCode,
                rawReason = "invalid_gateway_url",
            )
        }
    }

    private fun buildMessageRequest(
        mode: QqBotMarkdownMode,
        markdownContent: String,
        plainContent: String,
        templateId: String,
        replyToMsgId: String?,
        keyboard: JsonObject? = null,
    ): QqBotSendMessageRequest {
        val seq = replyToMsgId?.let(seqAllocator::nextSeq)
        return when (mode) {
            QqBotMarkdownMode.PLAIN -> QqBotSendMessageRequest(
                content = plainContent,
                msgType = QqBotApiEndpoints.MSG_TYPE_PLAIN,
                keyboard = null,
                msgId = replyToMsgId,
                msgSeq = seq,
            )

            QqBotMarkdownMode.TEMPLATE -> if (templateId.isNotEmpty()) {
                QqBotSendMessageRequest(
                    msgType = QqBotApiEndpoints.MSG_TYPE_MARKDOWN,
                    markdown = QqBotMarkdownBody(
                        customTemplateId = templateId,
                        params = listOf(QqBotMarkdownParam(key = "content", values = listOf(plainContent))),
                    ),
                    keyboard = keyboard,
                    msgId = replyToMsgId,
                    msgSeq = seq,
                )
            } else {
                QqBotSendMessageRequest(
                    msgType = QqBotApiEndpoints.MSG_TYPE_MARKDOWN,
                    markdown = QqBotMarkdownBody(content = markdownContent),
                    keyboard = keyboard,
                    msgId = replyToMsgId,
                    msgSeq = seq,
                )
            }

            QqBotMarkdownMode.AUTO -> QqBotSendMessageRequest(
                msgType = QqBotApiEndpoints.MSG_TYPE_MARKDOWN,
                markdown = QqBotMarkdownBody(content = markdownContent),
                keyboard = keyboard,
                msgId = replyToMsgId,
                msgSeq = seq,
            )
        }
    }

    private suspend fun postMessageWithTokenRetry(
        credentials: QqBotCredentials,
        initialToken: String,
        openId: String,
        sandbox: Boolean,
        deliveryGuard: NotificationDeliveryGuard? = null,
        segmentIndex: Int = 0,
        requestBuilder: () -> QqBotSendMessageRequest,
    ): AttemptOutcome {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(segmentIndex)) {
            throw DeliveryAbortedByGuardException()
        }
        val noRedirectNoRetry = deliveryGuard != null
        val payload = requestBuilder()
        val first = postSingleMessage(
            accessToken = initialToken,
            openId = openId,
            sandbox = sandbox,
            payload = payload,
            noRedirectNoRetry = noRedirectNoRetry,
        )
        if (first is AttemptOutcome.Error && isTokenExpiredError(first.httpCode, first.errCode)) {
            if (deliveryGuard != null && !deliveryGuard.canDeliver(segmentIndex)) {
                throw DeliveryAbortedByGuardException()
            }
            tokenManager.invalidate(initialToken)
            val refreshed = tokenManager.getAccessToken(credentials, forceRefresh = true)
            return when (refreshed) {
                is QqBotTokenResult.Success -> {
                    if (deliveryGuard != null && !deliveryGuard.canDeliver(segmentIndex)) {
                        throw DeliveryAbortedByGuardException()
                    }
                    postSingleMessage(
                        accessToken = refreshed.accessToken,
                        openId = openId,
                        sandbox = sandbox,
                        payload = payload,
                        noRedirectNoRetry = noRedirectNoRetry,
                    )
                }

                is QqBotTokenResult.Failed -> AttemptOutcome.Error(
                    httpCode = refreshed.httpCode,
                    errCode = refreshed.errCode,
                    rawMessage = refreshed.rawReason,
                    transient = false,
                    overrideUiText = refreshed.message,
                )

                is QqBotTokenResult.Transient -> AttemptOutcome.Error(
                    httpCode = refreshed.httpCode,
                    errCode = refreshed.errCode,
                    rawMessage = refreshed.rawReason,
                    transient = true,
                    overrideUiText = refreshed.message,
                )
            }
        }
        return first
    }

    private suspend fun postSingleMessage(
        accessToken: String,
        openId: String,
        sandbox: Boolean,
        payload: QqBotSendMessageRequest,
        noRedirectNoRetry: Boolean = false,
    ): AttemptOutcome {
        val encodedOpenId = URLEncoder.encode(openId, StandardCharsets.UTF_8.name())
        val baseUrl = QqBotApiEndpoints.resolveApiBaseUrl(sandbox, apiBaseUrlOverride)
        val url = "$baseUrl/v2/users/$encodedOpenId/messages"
        val bodyJson = qqBotJson.encodeToString(payload)
        val response = try {
            val headers = mapOf("Authorization" to "QQBot $accessToken")
            if (noRedirectNoRetry) {
                httpClient.postNoRedirectNoRetry(
                    url = url,
                    body = bodyJson,
                    headers = headers,
                )
            } else {
                httpClient.post(
                    url = url,
                    body = bodyJson,
                    headers = headers,
                )
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: IOException) {
            return AttemptOutcome.Error(
                httpCode = 0,
                errCode = null,
                rawMessage = e.javaClass.simpleName,
                transient = true,
                overrideUiText = uiTextOf(R.string.notification_err_network),
            )
        } catch (t: Throwable) {
            return AttemptOutcome.Error(
                httpCode = 0,
                errCode = null,
                rawMessage = t.javaClass.simpleName,
                transient = true,
                overrideUiText = uiTextOf(R.string.notification_err_network),
            )
        }

        val httpCode = response.code
        val rawBody = try {
            response.readBody()
        } catch (e: CancellationException) {
            throw e
        } catch (_: Throwable) {
            ""
        }
        val parsed = runCatching { qqBotJson.parseToJsonElement(rawBody) as? JsonObject }.getOrNull()
        val errCode = parsed?.readInt("err_code") ?: parsed?.readInt("code")
        val errMsg = parsed?.readString("message") ?: parsed?.readString("msg")

        if (httpCode in 200..299 && (errCode == null || errCode == 0)) {
            return AttemptOutcome.Success(messageId = parsed?.readString("id"))
        }

        val isTransient = httpCode == 429 || httpCode >= 500 ||
            errCode == QqBotErrorCodes.RATE_LIMITED_V2 ||
            errCode == QqBotErrorCodes.TOKEN_RATE_LIMITED
        return AttemptOutcome.Error(
            httpCode = httpCode,
            errCode = errCode,
            rawMessage = errMsg,
            transient = isTransient,
        )
    }

    private fun isTokenExpiredError(httpCode: Int, errCode: Int?): Boolean =
        httpCode == 401 || errCode == QqBotErrorCodes.AUTH_TOKEN_INVALID

    private fun mapApiError(httpCode: Int, errCode: Int?, rawMessage: String?): QqBotSendResult {
        val reason = sanitizeReason(rawMessage, "HTTP $httpCode")
        return when {
            errCode in QqBotErrorCodes.IP_WHITELIST_CODES -> QqBotSendResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_ip_whitelist),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            errCode in QqBotErrorCodes.PROACTIVE_REJECTED_CODES -> QqBotSendResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_proactive_rejected),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            errCode == QqBotErrorCodes.NOT_FRIEND -> QqBotSendResult.Failed(
                message = uiTextOf(R.string.notification_err_qqbot_not_friend),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            errCode in QqBotErrorCodes.AUTH_FAILURE_CODES || httpCode == 401 || httpCode == 403 ->
                QqBotSendResult.Failed(
                    message = uiTextOf(R.string.notification_err_qqbot_auth_failed),
                    errCode = errCode,
                    httpCode = httpCode,
                    rawReason = reason,
                )

            errCode == QqBotErrorCodes.RATE_LIMITED_V2 ||
                errCode == QqBotErrorCodes.TOKEN_RATE_LIMITED ||
                httpCode == 429 ->
                QqBotSendResult.Transient(
                    message = uiTextOf(R.string.notification_err_qqbot_rate_limited),
                    errCode = errCode,
                    httpCode = httpCode,
                    rawReason = reason,
                )

            httpCode >= 500 || httpCode == 0 -> QqBotSendResult.Transient(
                message = uiTextOf(R.string.notification_err_network),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )

            else -> QqBotSendResult.Failed(
                message = uiTextOf(
                    R.string.notification_err_qqbot_api_error,
                    (errCode ?: httpCode).toString(),
                    reason,
                ),
                errCode = errCode,
                httpCode = httpCode,
                rawReason = reason,
            )
        }
    }

    private sealed interface AttemptOutcome {
        data class Success(val messageId: String?) : AttemptOutcome
        data class Error(
            val httpCode: Int,
            val errCode: Int?,
            val rawMessage: String?,
            val transient: Boolean,
            val overrideUiText: UiText? = null,
        ) : AttemptOutcome
    }

    private fun AttemptOutcome.toSendResult(): QqBotSendResult = when (this) {
        is AttemptOutcome.Success -> QqBotSendResult.Success(messageId = messageId)
        is AttemptOutcome.Error -> if (overrideUiText != null) {
            if (transient) {
                QqBotSendResult.Transient(
                    message = overrideUiText,
                    errCode = errCode,
                    httpCode = httpCode,
                    rawReason = sanitizeReason(rawMessage, "HTTP $httpCode"),
                )
            } else {
                QqBotSendResult.Failed(
                    message = overrideUiText,
                    errCode = errCode,
                    httpCode = httpCode,
                    rawReason = sanitizeReason(rawMessage, "HTTP $httpCode"),
                )
            }
        } else {
            mapApiError(httpCode = httpCode, errCode = errCode, rawMessage = rawMessage)
        }
    }
}
