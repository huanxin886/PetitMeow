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
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import timber.log.Timber

/** Qmsg 3.0：https://qmsg.zendee.cn/docs ；不用填服务器，旧版接口那份留给自建的 */
class QmsgV3Provider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "QmsgV3"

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
        val key = settings.qmsgV3Key.trim().takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_qmsg_key_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        // 不填群号时省略 group，推到 Key 绑定的 QQ 单聊
        val body = buildJsonObject {
            put("msg", msg)
            settings.qmsgV3Group.trim().takeIf { it.isNotEmpty() }?.let { put("group", it) }
        }.toString()

        return try {
            httpClient.post("$BASE_URL/v3/jsend/$key", body).use { it.toQmsgResult(id) }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("QmsgV3 send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    private companion object {
        const val BASE_URL = "https://qmsg.zendee.cn"
    }
}
