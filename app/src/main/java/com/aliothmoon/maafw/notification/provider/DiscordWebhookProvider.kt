package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.Serializable
import timber.log.Timber

/**
 * Discord Webhook：不需要 bot，只要一条 webhook 地址
 *
 * 成功的响应体是**空的**（HTTP 204），失败才回一段 JSON——所以判据是「成功且体为空」，
 * 只看 HTTP 码会把限流那种带 JSON 的 200 也算成发出去了。
 * 结构化通知走 Embed JSON + `allowed_mentions: {"parse": []}`，附图使用 `attachment://screenshot.jpg`。
 */
class DiscordWebhookProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "Discord Webhook"

    override val supportsImage = true

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendLegacyInternal(title, content, image = null, settings = settingsManager.current())

    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult {
        val settings = settingsManager.current()
        return sendPrimaryWithTextFallback(
            sendWithImage = { sendLegacyInternal(title, content, image, settings) },
            sendTextOnly = { sendLegacyInternal(title, content, image = null, settings = settings) },
        )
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
        val attachedImage = image?.takeIf { canAttachImage?.invoke() != false }
        if (attachedImage == null) {
            return sendEmbedInternal(
                payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(report),
                image = null,
                settings = settings,
            )
        }
        return sendPrimaryWithTextFallback(
            deliveryGuard = deliveryGuard,
            sendWithImage = {
                sendEmbedInternal(
                    payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(
                        report = report,
                        attachmentFileName = attachedImage.fileName,
                    ),
                    image = attachedImage,
                    settings = settings,
                )
            },
            sendTextOnly = {
                sendEmbedInternal(
                    payloadJson = NotificationChannelFormatters.formatDiscordEmbedJson(report),
                    image = null,
                    settings = settings,
                )
            },
        )
    }

    private suspend fun sendEmbedInternal(
        payloadJson: String,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val webhookUrl = settings.discordWebhookUrl.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_webhook_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        return try {
            if (image == null) {
                httpClient.post(webhookUrl, payloadJson)
            } else {
                httpClient.postMultipart(webhookUrl, discordEmbedMultipart(payloadJson, image))
            }.use(::handleResponse)
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("Discord Webhook send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    private suspend fun sendLegacyInternal(
        title: String,
        content: String,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val webhookUrl = settings.discordWebhookUrl.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_discord_webhook_empty),
            )
        val text = "$title\n$content".fitChars(MAX_CONTENT_LENGTH)

        return runCatching {
            if (image == null) {
                httpClient.post(webhookUrl, providerJson.encodeToString(DiscordWebhookRequest(content = text)))
            } else {
                httpClient.postMultipart(webhookUrl, discordMultipart(text, image))
            }.use(::handleResponse)
        }.getOrElse {
            Timber.w("Discord Webhook send failed (%s)", it.javaClass.simpleName)
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }

    private fun handleResponse(response: okhttp3.Response): NotificationSendResult {
        val responseBody = response.body.string()
        if (response.isSuccessful && responseBody.isEmpty()) {
            return NotificationSendResult.Success
        }

        val errorResponse = runCatching {
            providerJson.decodeFromString<DiscordWebhookErrorResponse>(responseBody)
        }.getOrNull()
        Timber.w(
            "Discord Webhook failed: HTTP %d (code=%s)",
            response.code,
            errorResponse?.code?.toString() ?: "non_json",
        )
        // 429 限流与 5xx 服务端异常属于瞬态未知结果，返回 Transient 避免触发降级纯文本重复发包
        if (response.code == 429 || response.code in 500..599) {
            return NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_http_status, response.code),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
        return NotificationSendResult.Failed(
            uiTextOf(R.string.notification_err_http_status, response.code),
            evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
        )
    }

    @Serializable
    private data class DiscordWebhookRequest(val content: String)

    @Serializable
    private data class DiscordWebhookErrorResponse(
        val message: String? = null,
        val code: Int? = null,
    )

    private companion object {
        /** content 上限，超了接口回 400 */
        const val MAX_CONTENT_LENGTH = 2000
    }
}
