package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.WebhookNetworkGuard
import kotlinx.coroutines.CancellationException
import timber.log.Timber

/**
 * 自定义 Webhook：请求体是用户写的模板
 *
 * 向后兼容 `{title}` `{content}` `{time}`，并扩展 `{status}` `{severity}` `{event_type}`
 * `{summary_json}` `{report_json}`。采用单次扫描 + RFC-8259 JSON 字符串转义，
 * 彻底修复旧版顺序 `.replace()` 漏转义 `"`/`\`/`\t` 及正文含占位符时被二次展开的问题。
 */
class CustomWebhookProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "CustomWebhook"

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        return sendWithRenderer(settings) { template ->
            NotificationChannelFormatters.renderLegacyWebhookBody(
                template = template,
                title = title,
                content = content,
            )
        }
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
        return sendWithRenderer(
            settings = settings,
        ) { template ->
            NotificationChannelFormatters.renderCustomWebhookBody(
                template = template,
                report = report,
            )
        }
    }

    private suspend fun sendWithRenderer(
        settings: NotificationSettings,
        renderBody: (String) -> String,
    ): NotificationSendResult {
        val url = settings.customWebhookUrl.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_webhook_url_empty),
            )
        val bodyTemplate = settings.customWebhookBody.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_webhook_body_empty),
            )

        val allowLocalNetwork = settings.customWebhookAllowLocalNetwork.toPrefBoolean()
        when (WebhookNetworkGuard.validateWebhookUrl(url, allowLocalNetwork)) {
            is WebhookNetworkGuard.UrlCheckResult.Allowed -> Unit
            is WebhookNetworkGuard.UrlCheckResult.InvalidUrl -> {
                Timber.w("CustomWebhook rejected invalid or disallowed destination URL")
                return NotificationSendResult.Failed(
                    uiTextOf(R.string.notification_err_webhook_url_invalid),
                    evidenceOverride = DeliveryEvidence.Failed("invalid_url"),
                )
            }
            is WebhookNetworkGuard.UrlCheckResult.PrivateDenied -> {
                Timber.w("CustomWebhook rejected private/local destination without opt-in")
                return NotificationSendResult.Failed(
                    uiTextOf(R.string.notification_err_webhook_private_denied),
                    evidenceOverride = DeliveryEvidence.Failed("private_webhook_denied"),
                )
            }
        }

        val body = renderBody(bodyTemplate)

        // 一行一个 `名: 值`；没有冒号的行整行丢掉，不猜用户想写什么
        val headers = settings.customWebhookHeaders
            .replace("\r", "")
            .lineSequence()
            .mapNotNull { line ->
                val idx = line.indexOf(':')
                if (idx <= 0) null
                else line.substring(0, idx).trim() to line.substring(idx + 1).trim()
            }
            .toMap()

        return try {
            val response = if (allowLocalNetwork) {
                httpClient.postLocalAllowedNoRedirectNoRetry(url, body, headers = headers)
            } else {
                httpClient.postNoRedirectNoRetry(url, body, headers = headers)
            }
            response.use { resp ->
                when (resp.code) {
                    in 200..299 -> NotificationSendResult.Success
                    in 300..399 -> {
                        Timber.w("CustomWebhook rejected redirect: HTTP %d", resp.code)
                        NotificationSendResult.Failed(
                            uiTextOf(R.string.notification_err_http_status, resp.code),
                            evidenceOverride = DeliveryEvidence.Failed("redirect_${resp.code}"),
                        )
                    }
                    else -> {
                        Timber.w("CustomWebhook rejected: HTTP %d", resp.code)
                        NotificationSendResult.Failed(
                            uiTextOf(R.string.notification_err_http_status, resp.code),
                            evidenceOverride = DeliveryEvidence.Failed("http_${resp.code}"),
                        )
                    }
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (blocked: WebhookNetworkGuard.WebhookAddressBlockedException) {
            Timber.w("CustomWebhook blocked resolved destination (privateDenied=%s)", blocked.privateDenied)
            if (blocked.privateDenied) {
                NotificationSendResult.Failed(
                    uiTextOf(R.string.notification_err_webhook_private_denied),
                    evidenceOverride = DeliveryEvidence.Failed("private_webhook_denied"),
                )
            } else {
                NotificationSendResult.Failed(
                    uiTextOf(R.string.notification_err_webhook_url_invalid),
                    evidenceOverride = DeliveryEvidence.Failed("invalid_url"),
                )
            }
        } catch (t: Throwable) {
            Timber.w("CustomWebhook send failed: %s", t.javaClass.simpleName)
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }
}
