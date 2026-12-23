package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionController
import kotlinx.coroutines.CancellationException
import timber.log.Timber

/**
 * 微信 ClawBot 外部自动推送渠道（#681 余项 / #1098）。
 *
 * - 凭据仅在发包前从 [WeChatSecretStore] 按需解密，绝不落明文 DataStore 或日志；
 * - 超长消息按 1800 Unicode 标量自动分段，每段发送前复核 [NotificationDeliveryGuard]（R1 #1065）；
 * - 服务端返回 `REVOKED` 时立即通过 [WeChatSessionController.onRemoteRevoked] 同步挂起本地绑定。
 */
class WeChatClawBotProvider(
    private val apiClient: WeChatClawBotApiClient,
    private val settingsManager: NotificationSettingsManager,
    private val secretStore: WeChatSecretStore,
    private val sessionController: WeChatSessionController? = null,
) : NotificationProvider {

    override val id: String = WeChatSessionController.PROVIDER_ID

    override val supportsImage: Boolean = false

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val combined = buildString {
            if (title.isNotBlank()) {
                append(title.trim())
                if (content.isNotBlank()) append("\n\n")
            }
            append(content.trim())
        }.trim()
        return sendPlainText(text = combined, settings = settings, deliveryGuard = null)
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
        val (headline, body) = report.toPlainText()
        val combined = buildString {
            append(headline.trim())
            if (body.isNotBlank()) {
                append("\n")
                append(body.trim())
            }
        }
        return sendPlainText(text = combined, settings = settings, deliveryGuard = deliveryGuard)
    }

    private suspend fun sendPlainText(
        text: String,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard?,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val baseUrl = settings.wechatApiBaseUrl.trim()
        if (baseUrl.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_wechat_base_url_empty))
        }
        val botToken = secretStore.readBotToken()?.trim().orEmpty()
        if (botToken.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_wechat_token_empty))
        }
        val recipientId = settings.wechatOwnerUserId.trim()
        if (recipientId.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_wechat_owner_empty))
        }

        val chunks = WeChatClawBotApiClient.chunkReplyText(
            text = text,
            maxChars = WeChatClawBotApiClient.MAX_CHUNK_CHARS,
        )
        if (chunks.isEmpty()) return NotificationSendResult.Success

        return try {
            for ((idx, chunk) in chunks.withIndex()) {
                if (idx > 0 && deliveryGuard != null && !deliveryGuard.canDeliver(idx)) {
                    throw DeliveryAbortedByGuardException()
                }
                val res = apiClient.sendMessage(
                    baseUrl = baseUrl,
                    botToken = botToken,
                    recipientId = recipientId,
                    text = chunk,
                    noRedirectNoRetry = deliveryGuard != null,
                )
                val partialEvidence = if (idx > 0) DeliveryEvidence.Partial(idx, chunks.size) else null
                if (res.revoked) {
                    sessionController?.onRemoteRevoked()
                    return NotificationSendResult.Failed(
                        message = uiTextOf(R.string.notification_err_wechat_revoked),
                        evidenceOverride = partialEvidence,
                    )
                }
                if (!res.ok) {
                    return when (res.evidence) {
                        DeliveryEvidence.Unknown -> NotificationSendResult.Transient(
                            message = uiTextOf(R.string.notification_err_wechat_network),
                            evidenceOverride = partialEvidence,
                        )
                        else -> NotificationSendResult.Failed(
                            message = uiTextOf(R.string.notification_err_wechat_send_failed, res.errorCode ?: "error"),
                            evidenceOverride = partialEvidence,
                        )
                    }
                }
            }
            NotificationSendResult.Success
        } catch (ce: CancellationException) {
            throw ce
        } catch (abort: DeliveryAbortedByGuardException) {
            throw abort
        } catch (t: Throwable) {
            Timber.w("WeChatClawBotProvider: unexpected error %s", t.javaClass.simpleName)
            NotificationSendResult.Transient(uiTextOf(R.string.notification_err_wechat_network))
        }
    }
}
