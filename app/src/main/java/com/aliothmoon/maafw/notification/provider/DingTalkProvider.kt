package com.aliothmoon.maafw.notification.provider

import android.util.Base64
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
import java.net.URLEncoder
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec
import kotlinx.serialization.Serializable
import timber.log.Timber

/**
 * 钉钉自定义机器人
 *
 * 机器人安全设置选「加签」时才要填 secret：签名是 `timestamp\nsecret` 的
 * HmacSHA256，再 Base64 + URL 编码挂到查询串上。选「关键词」或「IP 白名单」的留空。
 * 结构化报告走 `msgtype = "markdown"`（行尾双空格防折叠换行，保留 `[PetitMeow]` 品牌关键词，`<= 15 KB` UTF-8）。
 */
class DingTalkProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "DingTalk"

    override suspend fun send(title: String, content: String): NotificationSendResult {
        val settings = settingsManager.current()
        val body = providerJson.encodeToString(
            DingTalkTextRequest(msgtype = "text", text = DingTalkText("$title: $content".fitUtf8(MAX_CONTENT_BYTES))),
        )
        return postSignedBody(body, settings)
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
        val payload = NotificationChannelFormatters.formatDingTalkMarkdown(report)
        val body = providerJson.encodeToString(
            DingTalkMarkdownRequest(
                msgtype = "markdown",
                markdown = DingTalkMarkdown(title = payload.title, text = payload.markdownText),
            ),
        )
        return postSignedBody(body, settings, deliveryGuard)
    }

    private suspend fun postSignedBody(
        body: String,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val accessToken = settings.dingTalkAccessToken.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_dingtalk_token_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )

        var url = "https://oapi.dingtalk.com/robot/send?access_token=$accessToken"
        settings.dingTalkSecret.takeIf { it.isNotEmpty() }?.let { secret ->
            val timestamp = System.currentTimeMillis()
            val mac = Mac.getInstance(SIGN_ALGORITHM)
            mac.init(SecretKeySpec(secret.toByteArray(Charsets.UTF_8), SIGN_ALGORITHM))
            val signed = mac.doFinal("$timestamp\n$secret".toByteArray(Charsets.UTF_8))
            // NO_WRAP：默认会插换行，带进 URL 就是一个签不上的签名
            val sign = URLEncoder.encode(Base64.encodeToString(signed, Base64.NO_WRAP), "UTF-8")
            url += "&timestamp=$timestamp&sign=$sign"
        }

        return try {
            httpClient.post(url, body).use { response ->
                val responseBody = response.body.string()
                val errCode = runCatching {
                    providerJson.decodeFromString<DingTalkResponse>(responseBody).errcode
                }.getOrDefault(-1)
                if (response.isSuccessful && errCode == 0) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("DingTalk rejected: HTTP %d, errcode=%d", response.code, errCode)
                    NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_http_status, response.code),
                        evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                    )
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (abort: DeliveryAbortedByGuardException) {
            throw abort
        } catch (t: Throwable) {
            Timber.w("DingTalk send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    @Serializable
    private data class DingTalkTextRequest(val msgtype: String, val text: DingTalkText)

    @Serializable
    private data class DingTalkText(val content: String)

    @Serializable
    private data class DingTalkMarkdownRequest(val msgtype: String, val markdown: DingTalkMarkdown)

    @Serializable
    private data class DingTalkMarkdown(val title: String, val text: String)

    @Serializable
    private data class DingTalkResponse(val errcode: Int = -1)

    private companion object {
        const val SIGN_ALGORITHM = "HmacSHA256"

        /** 请求体上限 20000 字节，超了回 460101；留出转义余量 */
        const val MAX_CONTENT_BYTES = 18000
    }
}
