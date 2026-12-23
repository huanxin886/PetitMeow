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
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotApiEndpoints
import com.aliothmoon.maafw.notification.qqbot.QqBotCredentials
import com.aliothmoon.maafw.notification.qqbot.QqBotLabels
import com.aliothmoon.maafw.notification.qqbot.QqBotMarkdownMode
import com.aliothmoon.maafw.notification.qqbot.QqBotMessageFormatter
import com.aliothmoon.maafw.notification.qqbot.QqBotRenderedMessage
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.qqbot.QqBotSendResult
import com.aliothmoon.maafw.notification.toPrefBoolean
import kotlinx.coroutines.CancellationException
import timber.log.Timber

/**
 * QQ 官方 Bot 私聊推送渠道（API v2 `POST /v2/users/{openid}/messages`）。
 *
 * - 支持大厂级原生 Markdown（`msg_type = 2`）并在权限/格式受限时自动降级为精排纯文本（`msg_type = 0`）；
 * - `AppSecret` 仅在发送前经 [QqBotSecretStore] 按需解密，绝不进入 [NotificationSettings] 或日志；
 * - 首期 [supportsImage] 保持 `false`（聚焦文字/Markdown 推送稳定性）。
 */
class QqBotProvider(
    private val apiClient: QqBotApiClient,
    private val settingsManager: NotificationSettingsManager,
    private val secretStore: QqBotSecretStore,
    private val renderText: ((UiText) -> String)? = null,
) : NotificationProvider {

    override val id: String = QqBotApiEndpoints.PROVIDER_ID

    override val supportsImage: Boolean = false

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val rendered = QqBotMessageFormatter.formatLegacy(
            title = title,
            content = content,
            labels = renderText?.let(QqBotLabels::resolve) ?: QqBotLabels(),
        )
        return sendRendered(rendered = rendered, settings = settings)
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
        val settings = frozenSettings ?: settingsManager.current()
        val rendered = QqBotMessageFormatter.formatReport(
            report = report,
            labels = renderText?.let(QqBotLabels::resolve) ?: QqBotLabels(),
        )
        return sendRendered(rendered = rendered, settings = settings, deliveryGuard = deliveryGuard)
    }

    private suspend fun sendRendered(
        rendered: QqBotRenderedMessage,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val appId = settings.qqBotAppId.trim()
        if (appId.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_qqbot_appid_empty))
        }
        val appSecret = secretStore.readAppSecretOrNull()?.trim().orEmpty()
        if (appSecret.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_qqbot_secret_empty))
        }
        val targetOpenId = settings.qqBotOwnerOpenId.trim()
        if (targetOpenId.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_qqbot_openid_empty))
        }

        val credentials = QqBotCredentials(
            appId = appId,
            appSecret = appSecret,
            secretFingerprint = secretStore.secretFingerprint(),
        )
        val mode = QqBotMarkdownMode.fromWire(settings.qqBotMarkdownMode)
        val sandbox = settings.qqBotSandbox.toPrefBoolean()

        return try {
            when (
                val result = apiClient.sendC2CMessage(
                    credentials = credentials,
                    targetOpenId = targetOpenId,
                    markdownContent = rendered.markdown,
                    plainContent = rendered.plainText,
                    markdownMode = mode,
                    templateId = settings.qqBotMarkdownTemplateId,
                    sandbox = sandbox,
                    replyToMsgId = null,
                    deliveryGuard = deliveryGuard,
                )
            ) {
                is QqBotSendResult.Success -> NotificationSendResult.Success
                is QqBotSendResult.Failed -> NotificationSendResult.Failed(
                    message = result.message,
                    evidenceOverride = DeliveryEvidence.Failed("qqbot_failed"),
                )
                is QqBotSendResult.Transient -> NotificationSendResult.Transient(
                    message = result.message,
                    evidenceOverride = DeliveryEvidence.Unknown,
                )
            }
        } catch (e: DeliveryAbortedByGuardException) {
            throw e
        } catch (e: CancellationException) {
            throw e
        } catch (err: Throwable) {
            Timber.w("QqBotProvider send threw: %s", err.javaClass.simpleName)
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
        }
    }
}
