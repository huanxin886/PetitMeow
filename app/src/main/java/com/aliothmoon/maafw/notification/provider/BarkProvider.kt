package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber
import java.net.URI

/**
 * Bark 推送级别归一化工具（对应 MaaPetit #1647）
 *
 * 省略、空白与显式 `"active"` 为等价默认级别；非白名单值安全回落 `"active"`，
 * 避免非法 level 被 Bark/APNs 拒收或在配置比对中产生伪变更。
 */
object BarkLevel {
    const val ACTIVE = "active"
    const val CRITICAL = "critical"
    const val TIME_SENSITIVE = "timeSensitive"
    const val PASSIVE = "passive"

    private val CANONICAL_BY_LOWER = mapOf(
        "active" to ACTIVE,
        "critical" to CRITICAL,
        "timesensitive" to TIME_SENSITIVE,
        "passive" to PASSIVE,
    )

    /** 归一化为合法 Bark level；空白或未知值回落 [ACTIVE] */
    fun canonicalize(raw: String?): String {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return ACTIVE
        return CANONICAL_BY_LOWER[trimmed.lowercase()] ?: ACTIVE
    }

    /** 省略、空白与显式 `"active"` 均等价于 Bark 默认级别 */
    fun isDefault(raw: String?): Boolean {
        val trimmed = raw?.trim().orEmpty()
        return trimmed.isEmpty() || trimmed.equals(ACTIVE, ignoreCase = true)
    }

    /** 配置比对/指纹用的规范化表示：默认级别统一映射为空串，非默认保留规范名 */
    fun normalizeForFingerprint(raw: String?): String =
        if (isDefault(raw)) "" else canonicalize(raw)
}

class BarkProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
    private val delayFn: suspend (Long) -> Unit = ::delay,
    private val maxRateLimitRetries: Int = DEFAULT_MAX_429_RETRIES,
    private val maxBackoffMs: Long = DEFAULT_MAX_BACKOFF_MS,
) : NotificationProvider {

    override val id = "Bark"

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val (url, sendKey) = resolveTarget(settings) ?: return validateTargetFailure(settings)
        val body = providerJson.encodeToString(
            BarkRequest(
                title = title,
                body = content.fitUtf8(MAX_BODY_BYTES),
                deviceKey = sendKey,
                level = BarkLevel.canonicalize(null),
            ),
        )
        return postPush(url, body, deliveryGuard = null)
    }

    override suspend fun send(
        report: NotificationReport,
        image: NotificationImage?,
        frozenSettings: NotificationSettings?,
        canAttachImage: (suspend () -> Boolean)?,
    ): NotificationSendResult = send(
        report = report,
        image = image,
        frozenSettings = frozenSettings,
        canAttachImage = canAttachImage,
        deliveryGuard = null,
    )

    override suspend fun send(
        report: NotificationReport,
        image: NotificationImage?,
        frozenSettings: NotificationSettings?,
        canAttachImage: (suspend () -> Boolean)?,
        deliveryGuard: NotificationDeliveryGuard?,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val settings = frozenSettings ?: settingsManager.current()
        val (url, sendKey) = resolveTarget(settings) ?: return validateTargetFailure(settings)
        val payload = NotificationChannelFormatters.formatBark(report, deviceKey = sendKey)
        return postPush(url, payload.requestJson, deliveryGuard = deliveryGuard)
    }

    private fun resolveTarget(settings: NotificationSettings): Pair<String, String>? {
        val barkServer = settings.barkServer.trim().takeIf { it.isNotEmpty() } ?: return null
        val sendKey = settings.barkSendKey.trim().takeIf { it.isNotEmpty() } ?: return null
        val baseUri = runCatching { URI.create(barkServer.trimEnd('/') + "/") }.getOrNull() ?: return null
        val scheme = baseUri.scheme?.lowercase()
        if (scheme != "http" && scheme != "https") return null
        if (baseUri.host.isNullOrBlank()) return null
        // 自建服务可能挂在子路径上，用 resolve 而不是拼串：末尾没有斜杠时 resolve 会吃掉最后一段
        val url = runCatching { baseUri.resolve("push").toString() }.getOrNull() ?: return null
        return url to sendKey
    }

    private fun validateTargetFailure(settings: NotificationSettings): NotificationSendResult {
        if (settings.barkServer.isBlank()) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_bark_server_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        }
        if (settings.barkSendKey.isBlank()) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_bark_key_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        }
        return NotificationSendResult.Failed(
            uiTextOf(R.string.notification_err_bark_server_invalid),
            evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
        )
    }

    private suspend fun postPush(
        url: String,
        body: String,
        deliveryGuard: NotificationDeliveryGuard?,
    ): NotificationSendResult {
        var attempt = 0
        while (true) {
            if (attempt > 0 && deliveryGuard != null && !deliveryGuard.canDeliver(attempt)) {
                throw DeliveryAbortedByGuardException()
            }
            val step = try {
                httpClient.post(url, body).use { response ->
                    val retryAfterSec = parseRetryAfterSeconds(response.header("Retry-After"))
                    val responseBody = response.body.string()
                    val parsedCode = runCatching {
                        providerJson.decodeFromString<BarkResponse>(responseBody).code
                    }.getOrDefault(-1)
                    when {
                        response.code == HTTP_TOO_MANY_REQUESTS ->
                            AttemptOutcome.RateLimited(retryAfterSec = retryAfterSec, isHttpStatus = true)

                        response.isSuccessful && parsedCode == 200 ->
                            AttemptOutcome.Done(NotificationSendResult.Success)

                        parsedCode == HTTP_TOO_MANY_REQUESTS ->
                            AttemptOutcome.RateLimited(retryAfterSec = retryAfterSec, isHttpStatus = false)

                        else -> {
                            Timber.w("Bark rejected: HTTP %d, apiCode=%d", response.code, parsedCode)
                            AttemptOutcome.Done(
                                NotificationSendResult.Failed(
                                    uiTextOf(R.string.notification_err_http_status, response.code),
                                    evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                                ),
                            )
                        }
                    }
                }
            } catch (ce: CancellationException) {
                throw ce
            } catch (abort: DeliveryAbortedByGuardException) {
                throw abort
            } catch (t: Throwable) {
                Timber.w("Bark send failed (%s)", t.javaClass.simpleName)
                return NotificationSendResult.Transient(
                    uiTextOf(R.string.notification_err_network),
                    evidenceOverride = DeliveryEvidence.Unknown,
                )
            }

            when (step) {
                is AttemptOutcome.Done -> return step.result
                is AttemptOutcome.RateLimited -> {
                    Timber.w(
                        "Bark rate limited (%s), retryAfter=%s, attempt=%d/%d",
                        if (step.isHttpStatus) "HTTP 429" else "code 429",
                        step.retryAfterSec?.toString() ?: "-",
                        attempt,
                        maxRateLimitRetries,
                    )
                    val waitMs = computeBackoffMs(step.retryAfterSec, attempt, maxBackoffMs)
                    if (attempt < maxRateLimitRetries && waitMs != null) {
                        delayFn(waitMs)
                        attempt++
                        continue
                    }
                    return rateLimitedResult(retryAfterSec = step.retryAfterSec, isHttpStatus = step.isHttpStatus)
                }
            }
        }
    }

    private sealed interface AttemptOutcome {
        data class Done(val result: NotificationSendResult) : AttemptOutcome
        data class RateLimited(val retryAfterSec: Long?, val isHttpStatus: Boolean) : AttemptOutcome
    }

    @Serializable
    private data class BarkRequest(
        val title: String,
        val body: String,
        @SerialName("device_key") val deviceKey: String,
        /** 同一分组在 iOS 通知中心里会折叠成一摞，不至于把整屏刷满 */
        val group: String = TaskNotificationTemplateEngine.DEFAULT_BRAND,
        val level: String = BarkLevel.ACTIVE,
    )

    @Serializable
    private data class BarkResponse(val code: Int = -1)

    internal companion object {
        /** APNs 整个载荷上限 4096 字节，超了 bark-server 回 500 PayloadTooLarge；标题与转义同在载荷里，正文只给 3000 */
        const val MAX_BODY_BYTES = 3000
        const val HTTP_TOO_MANY_REQUESTS = 429
        const val DEFAULT_MAX_429_RETRIES = 2
        const val DEFAULT_INITIAL_BACKOFF_MS = 1_500L
        const val DEFAULT_MAX_BACKOFF_MS = 10_000L

        internal fun parseRetryAfterSeconds(rawHeader: String?): Long? =
            rawHeader?.trim()?.toLongOrNull()?.takeIf { it > 0L }

        /**
         * 计算 429 同步退避等待时间（毫秒）；若服务端 `Retry-After` 超过单次同步退避上限 [maxBackoffMs]，
         * 返回 null 立即结束并向用户透传服务端要求的等待秒数，避免长时间阻塞推送协程。
         */
        internal fun computeBackoffMs(retryAfterSec: Long?, attempt: Int, maxBackoffMs: Long): Long? {
            if (retryAfterSec != null) {
                val requestedMs = retryAfterSec.coerceAtMost(Long.MAX_VALUE / 1000L) * 1000L
                return requestedMs.takeIf { it <= maxBackoffMs }
            }
            val factor = 1L shl attempt.coerceAtMost(4)
            return (DEFAULT_INITIAL_BACKOFF_MS * factor).coerceAtMost(maxBackoffMs)
        }

        internal fun rateLimitedResult(retryAfterSec: Long?, isHttpStatus: Boolean): NotificationSendResult.Failed {
            val label: UiText = if (isHttpStatus) {
                uiTextOf(R.string.notification_err_bark_http_429_label)
            } else {
                uiTextOf(R.string.notification_err_bark_code_429_label)
            }
            val message = if (retryAfterSec != null && retryAfterSec > 0L) {
                uiTextOf(R.string.notification_err_bark_rate_limited_retry_after, retryAfterSec, label)
            } else {
                uiTextOf(R.string.notification_err_bark_rate_limited, label)
            }
            return NotificationSendResult.Failed(
                message = message,
                evidenceOverride = DeliveryEvidence.Failed("bark_rate_limited"),
            )
        }
    }
}
