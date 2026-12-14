package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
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
    ): NotificationSendResult {
        val settings = frozenSettings ?: settingsManager.current()
        return sendWithRenderer(settings) { template ->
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

        return runCatching {
            httpClient.post(url, body, headers = headers).use { response ->
                if (response.isSuccessful) {
                    NotificationSendResult.Success
                } else {
                    Timber.w(
                        "CustomWebhook rejected: HTTP %d, body=%s",
                        response.code,
                        response.body.string(),
                    )
                    NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_http_status, response.code),
                    )
                }
            }
        }.getOrElse {
            Timber.e(it, "CustomWebhook send failed")
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }
}
