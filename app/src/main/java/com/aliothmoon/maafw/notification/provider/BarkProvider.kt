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
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import kotlinx.coroutines.CancellationException
import java.net.URI
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

class BarkProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "Bark"

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val (url, sendKey) = resolveTarget(settings) ?: return validateTargetFailure(settings)
        val body = providerJson.encodeToString(
            BarkRequest(title = title, body = content.fitUtf8(MAX_BODY_BYTES), deviceKey = sendKey),
        )
        return postPush(url, body)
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
        return postPush(url, payload.requestJson)
    }

    private fun resolveTarget(settings: NotificationSettings): Pair<String, String>? {
        val barkServer = settings.barkServer.takeIf { it.isNotEmpty() } ?: return null
        val sendKey = settings.barkSendKey.takeIf { it.isNotEmpty() } ?: return null
        // 自建服务可能挂在子路径上，用 resolve 而不是拼串：末尾没有斜杠时 resolve 会吃掉最后一段
        val url = URI.create(barkServer.trimEnd('/') + "/").resolve("push").toString()
        return url to sendKey
    }

    private fun validateTargetFailure(settings: NotificationSettings): NotificationSendResult {
        if (settings.barkServer.isEmpty()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_bark_server_empty))
        }
        return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_bark_key_empty))
    }

    private suspend fun postPush(url: String, body: String): NotificationSendResult = try {
        httpClient.post(url, body).use { response ->
            val responseBody = response.body.string()
            val parsedCode = runCatching {
                providerJson.decodeFromString<BarkResponse>(responseBody).code
            }.getOrDefault(-1)
            if (response.isSuccessful && parsedCode == 200) {
                NotificationSendResult.Success
            } else {
                Timber.w("Bark rejected: HTTP %d, apiCode=%d", response.code, parsedCode)
                NotificationSendResult.Failed(
                    uiTextOf(R.string.notification_err_http_status, response.code),
                    evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                )
            }
        }
    } catch (ce: CancellationException) {
        throw ce
    } catch (t: Throwable) {
        Timber.w("Bark send failed (%s)", t.javaClass.simpleName)
        NotificationSendResult.Transient(
            uiTextOf(R.string.notification_err_network),
            evidenceOverride = DeliveryEvidence.Unknown,
        )
    }

    @Serializable
    private data class BarkRequest(
        val title: String,
        val body: String,
        @SerialName("device_key") val deviceKey: String,
        /** 同一分组在 iOS 通知中心里会折叠成一摞，不至于把整屏刷满 */
        val group: String = TaskNotificationTemplateEngine.DEFAULT_BRAND,
    )

    @Serializable
    private data class BarkResponse(val code: Int = -1)

    private companion object {
        /** APNs 整个载荷上限 4096 字节，超了 bark-server 回 500 PayloadTooLarge；标题与转义同在载荷里，正文只给 3000 */
        const val MAX_BODY_BYTES = 3000
    }
}
