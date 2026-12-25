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
 * Server 酱
 *
 * 三代 SendKey 打到不同的域名：`scx-<数字>-…` 走 Max，`sctp<数字>t…` 是 Turbo 版，
 * 其余走旧版统一入口。结构化报告走 `text <= 32` 字标题 + `desp` Markdown 正文（`<= 24 KB`）。
 */
class ServerChanProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
) : NotificationProvider {

    override val id = "ServerChan"

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendInternal(
            title = title.replace("\r", "").replace("\n", "").take(TITLE_LIMIT),
            desp = content,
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
        val settings = frozenSettings ?: settingsManager.current()
        val payload = NotificationChannelFormatters.formatServerChan(report)
        return sendInternal(title = payload.title, desp = payload.desp, settings = settings, deliveryGuard = deliveryGuard)
    }

    private suspend fun sendInternal(
        title: String,
        desp: String,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        val sendKey = settings.serverChanSendKey.trim().takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_serverchan_key_empty),
                evidenceOverride = DeliveryEvidence.Failed("config_missing"),
            )
        // 标题走 text 字段，那头有长度上限也不接受换行
        val normalizedTitle = title.replace("\r", "").replace("\n", "").take(TITLE_LIMIT)

        val url = when {
            sendKey.startsWith("scx-") -> {
                val match = SCX_KEY_REGEX.matchEntire(sendKey)
                    ?: return NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_serverchan_scx_fmt),
                        evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
                    )
                "https://${match.groupValues[1]}.max.ft07.com/$sendKey.send"
            }

            sendKey.startsWith("sctp") -> {
                val match = SCTP_KEY_REGEX.matchEntire(sendKey)
                    ?: return NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_serverchan_sctp_fmt),
                        evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
                    )
                "https://${match.groupValues[1]}.push.ft07.com/send/$sendKey.send"
            }

            else -> {
                if (!DEFAULT_KEY_REGEX.matches(sendKey)) {
                    return NotificationSendResult.Failed(
                        uiTextOf(R.string.notification_err_serverchan_key_fmt),
                        evidenceOverride = DeliveryEvidence.Failed("config_invalid"),
                    )
                }
                "https://sctapi.ftqq.com/$sendKey.send"
            }
        }

        return try {
            httpClient.postForm(
                url,
                mapOf("text" to normalizedTitle, "desp" to desp),
            ).use { response ->
                val body = response.body.string()
                val apiCode = runCatching {
                    providerJson.decodeFromString<ServerChanResponse>(body).code
                }.getOrDefault(-1)
                if (response.isSuccessful && apiCode == 0) {
                    NotificationSendResult.Success
                } else {
                    Timber.w("ServerChan rejected: HTTP %d, code=%d", response.code, apiCode)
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
            Timber.w("ServerChan send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    @Serializable
    private data class ServerChanResponse(val code: Int = -1)

    private companion object {
        const val TITLE_LIMIT = 32
        val SCX_KEY_REGEX = Regex("""^scx-([1-9][0-9]{0,19})-[A-Za-z0-9_-]+$""")
        val SCTP_KEY_REGEX = Regex("""^sctp([1-9][0-9]{0,19})t[A-Za-z0-9_-]+$""")
        val DEFAULT_KEY_REGEX = Regex("""^[A-Za-z0-9_-]+$""")
    }
}
