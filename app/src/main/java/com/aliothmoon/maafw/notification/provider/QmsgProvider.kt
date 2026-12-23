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
import okhttp3.Response
import timber.log.Timber

class QmsgProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "Qmsg"

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendInternal(
            msg = "$title: $content".fitChars(QMSG_MAX_MSG_LENGTH),
            settings = settingsManager.current(),
        )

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
        return sendInternal(
            msg = NotificationChannelFormatters.formatQmsgPlainCard(report),
            settings = frozenSettings ?: settingsManager.current(),
        )
    }

    private suspend fun sendInternal(msg: String, settings: NotificationSettings): NotificationSendResult {
        val server = settings.qmsgServer.takeIf { it.isNotBlank() }?.trimEnd('/')
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_qmsg_server_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val key = settings.qmsgKey.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_qmsg_key_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val body = providerJson.encodeToString(
            QmsgRequest(
                msg = msg,
                qq = settings.qmsgUser,
                bot = settings.qmsgBot,
            ),
        )

        return try {
            httpClient.post("$server/jsend/$key", body).use { it.toQmsgResult(id) }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("Qmsg send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    @Serializable
    private data class QmsgRequest(val msg: String, val qq: String, val bot: String)
}

/** 超了接口回「消息长度不能超过1800个字」；3.0 同一条限制 */
internal const val QMSG_MAX_MSG_LENGTH = 1800

/** 旧版接口与 3.0 回的是同一种 JSON */
internal fun Response.toQmsgResult(channel: String): NotificationSendResult {
    val responseBody = body.string()
    val parsed = runCatching { providerJson.decodeFromString<QmsgResponse>(responseBody) }.getOrNull()
    if (isSuccessful && parsed?.success == true) return NotificationSendResult.Success
    Timber.w("%s rejected: HTTP %d, parsedSuccess=%s", channel, code, parsed?.success?.toString() ?: "non_json")
    // 业务失败也是 HTTP 200，原因在 reason 里；只报状态码等于没报
    val reason = listOfNotNull(parsed?.reason, parsed?.message).firstOrNull { it.isNotBlank() }
    return NotificationSendResult.Failed(
        if (reason != null) {
            uiTextOf(R.string.notification_err_rejected, reason)
        } else {
            uiTextOf(R.string.notification_err_http_status, code)
        },
        evidenceOverride = DeliveryEvidence.Failed("http_$code"),
    )
}

/** 拒收时 reason 与 message 是同一句，哪个有取哪个 */
@Serializable
private data class QmsgResponse(
    val success: Boolean = false,
    val reason: String? = null,
    val message: String? = null,
)
