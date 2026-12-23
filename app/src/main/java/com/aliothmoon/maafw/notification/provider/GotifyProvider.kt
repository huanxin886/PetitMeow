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
import java.net.URI
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonObject
import timber.log.Timber

class GotifyProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "Gotify"

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val body = providerJson.encodeToString(GotifyRequest(title = title, message = content))
        return postBody(body, settings)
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
        val payload = NotificationChannelFormatters.formatGotify(report)
        val body = buildJsonObject {
            put("title", payload.title)
            put("message", payload.message)
            put("priority", payload.priority)
            putJsonObject("extras") {
                putJsonObject("client::display") {
                    put("contentType", payload.contentType)
                }
            }
        }.toString()
        return postBody(body, settings)
    }

    private suspend fun postBody(body: String, settings: NotificationSettings): NotificationSendResult {
        val rawServer = settings.gotifyServer.takeIf { it.isNotBlank() }?.trim()?.trimEnd('/')
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_gotify_server_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val token = settings.gotifyToken.takeIf { it.isNotBlank() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_gotify_token_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        val baseUri = runCatching { URI.create("$rawServer/") }.getOrNull()
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_gotify_scheme),
                evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
            )
        // 自建服务地址多半是手填的，漏掉协议头时 OkHttp 抛的是 IllegalArgumentException，
        // 会被外层 catch 报成网络失败——那个提示指不到真正要改的地方
        if (baseUri.scheme !in setOf("http", "https")) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_gotify_scheme),
                evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
            )
        }

        return try {
            httpClient.post(
                url = baseUri.resolve("message").toString(),
                body = body,
                headers = mapOf("X-Gotify-Key" to token),
            ).use { response ->
                val responseBody = response.body.string()
                val msgId = runCatching {
                    providerJson.decodeFromString<GotifyResponse>(responseBody).id
                }.getOrNull()
                if (response.isSuccessful && msgId != null) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("Gotify rejected: HTTP %d", response.code)
                    NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_http_status, response.code),
                        evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                    )
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("Gotify send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    @Serializable
    private data class GotifyRequest(val title: String, val message: String)

    @Serializable
    private data class GotifyResponse(val id: Int? = null)
}
