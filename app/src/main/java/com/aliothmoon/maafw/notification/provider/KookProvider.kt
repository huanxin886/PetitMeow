package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.NotificationSecretStore
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.util.HttpClientHelper
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import okhttp3.MultipartBody
import timber.log.Timber

/**
 * KOOK 机器人推送；频道与私聊只差一个接口地址与 target_id 的含义
 *
 * 结构化报告优先发 `type = 10` CardMessage 彩色卡片，超限时自动回落 `type = 9` KMarkdown；
 * 附图走 `sendPrimaryThenAttach` 并全程透传冻结配置与发图前交集复核（Astra 05-05）。
 */
class KookProvider(
    private val httpClient: HttpClientHelper,
    private val settingsManager: NotificationSettingsManager,
    private val tokenStore: NotificationSecretStore? = null,
) : NotificationProvider {

    override val id = "KOOK"

    override val supportsImage = true

    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult {
        val settings = settingsManager.current()
        return sendPrimaryThenAttach(
            sendPrimary = { sendPayload(MSG_TYPE_KMARKDOWN, "**$title**\n$content".fitChars(MAX_CONTENT_LENGTH), settings) },
            attach = { sendImage(image, settings) },
        )
    }

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendPayload(
            type = MSG_TYPE_KMARKDOWN,
            content = "**$title**\n$content".fitChars(MAX_CONTENT_LENGTH),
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
        val settings = frozenSettings ?: settingsManager.current()
        val payload = NotificationChannelFormatters.formatKook(report)
        val sendPrimary: suspend () -> NotificationSendResult = {
            sendPayload(type = payload.type, content = payload.content, settings = settings)
        }
        if (image == null) return sendPrimary()
        return sendPrimaryThenAttach(
            sendPrimary = sendPrimary,
            canAttachImage = canAttachImage,
            deliveryGuard = deliveryGuard,
            attach = { sendImage(image, settings, deliveryGuard) },
        )
    }

    private fun resolveBotToken(settings: NotificationSettings): String? =
        tokenStore?.readSecretOrNull()?.takeIf(String::isNotBlank)
            ?: settings.kookBotToken.trim().takeIf(String::isNotEmpty)

    private suspend fun sendImage(
        image: NotificationImage,
        settings: NotificationSettings,
        deliveryGuard: NotificationDeliveryGuard? = null,
    ) {
        val botToken = resolveBotToken(settings) ?: return
        val targetId = settings.kookTargetId.takeIf { it.isNotEmpty() } ?: return
        val headers = mapOf("Authorization" to "Bot $botToken")
        val url = uploadAsset(image, headers) ?: return
        if (deliveryGuard != null && !deliveryGuard.canDeliver(2)) {
            throw DeliveryAbortedByGuardException()
        }
        val body = providerJson.encodeToString(
            KookRequest(type = MSG_TYPE_IMAGE, targetId = targetId, content = url),
        )
        val direct = settings.kookDirectMessage.toPrefBoolean()
        httpClient.post(if (direct) DIRECT_URL else CHANNEL_URL, body, headers = headers).use { response ->
            val responseBody = response.body.string()
            val code = runCatching { providerJson.decodeFromString<KookResponse>(responseBody).code }.getOrDefault(-1)
            if (!response.isSuccessful || code != 0) {
                Timber.w("KOOK image message rejected: HTTP %d, code=%d", response.code, code)
            }
        }
    }

    /** 图片必须由机器人自己上传，外链会报找不到资源 */
    private suspend fun uploadAsset(image: NotificationImage, headers: Map<String, String>): String? {
        val upload = MultipartBody.Builder()
            .setType(MultipartBody.FORM)
            .addFormDataPart("file", image.fileName, image.toRequestBody())
            .build()
        return httpClient.postMultipart(ASSET_URL, upload, headers).use { response ->
            val responseBody = response.body.string()
            val parsedAsset = runCatching { providerJson.decodeFromString<KookAssetResponse>(responseBody) }
                .getOrNull()
            val url = parsedAsset?.takeIf { it.code == 0 }?.data?.url
            if (url == null) Timber.w("KOOK asset upload rejected: HTTP %d, code=%d", response.code, parsedAsset?.code ?: -1)
            url
        }
    }

    private suspend fun sendPayload(
        type: Int,
        content: String,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val botToken = resolveBotToken(settings)
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_kook_token_empty),
            )
        val targetId = settings.kookTargetId.takeIf { it.isNotEmpty() }
            ?: return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_kook_target_empty),
            )
        val direct = settings.kookDirectMessage.toPrefBoolean()

        val body = providerJson.encodeToString(
            KookRequest(
                type = type,
                targetId = targetId,
                content = content,
            ),
        )

        return try {
            httpClient.post(
                url = if (direct) DIRECT_URL else CHANNEL_URL,
                body = body,
                headers = mapOf("Authorization" to "Bot $botToken"),
            ).use { response ->
                val responseBody = response.body.string()
                val parsed = runCatching {
                    providerJson.decodeFromString<KookResponse>(responseBody)
                }.getOrNull()
                when {
                    response.isSuccessful && parsed?.code == 0 -> NotificationSendResult.Success

                    response.code == 429 || response.code >= 500 -> {
                        Timber.w("KOOK transient: HTTP %d, code=%d", response.code, parsed?.code ?: -1)
                        NotificationSendResult.Transient(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                            evidenceOverride = DeliveryEvidence.Unknown,
                        )
                    }

                    // 鉴权失败、target 不存在都是 HTTP 200 + 业务码，只报 HTTP 码等于没报
                    parsed != null -> {
                        Timber.w("KOOK rejected: HTTP %d, code=%d", response.code, parsed.code)
                        NotificationSendResult.Failed(
                            uiTextOf(
                                R.string.notification_err_kook_api,
                                parsed.code,
                                parsed.message.ifBlank { "-" },
                            ),
                            evidenceOverride = DeliveryEvidence.Failed("kook_${parsed.code}"),
                        )
                    }

                    else -> {
                        Timber.w("KOOK rejected: HTTP %d (non-JSON)", response.code)
                        NotificationSendResult.Failed(
                            uiTextOf(R.string.notification_err_http_status, response.code),
                            evidenceOverride = DeliveryEvidence.Failed("http_${response.code}"),
                        )
                    }
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Timber.w("KOOK send failed (%s)", t.javaClass.simpleName)
            NotificationSendResult.Transient(
                uiTextOf(R.string.notification_err_network),
                evidenceOverride = DeliveryEvidence.Unknown,
            )
        }
    }

    @Serializable
    private data class KookRequest(
        val type: Int,
        @SerialName("target_id") val targetId: String,
        val content: String,
    )

    @Serializable
    private data class KookResponse(val code: Int = -1, val message: String = "")

    @Serializable
    private data class KookAssetResponse(val code: Int = -1, val data: KookAsset? = null)

    @Serializable
    private data class KookAsset(val url: String? = null)

    private companion object {
        const val CHANNEL_URL = "https://www.kookapp.cn/api/v3/message/create"
        const val DIRECT_URL = "https://www.kookapp.cn/api/v3/direct-message/create"
        const val ASSET_URL = "https://www.kookapp.cn/api/v3/asset/create"
        const val MSG_TYPE_IMAGE = 2

        /** KOOK 消息类型 9 = KMarkdown */
        const val MSG_TYPE_KMARKDOWN = 9

        /** 文档建议消息内容不超过 8000 字符 */
        const val MAX_CONTENT_LENGTH = 8000
    }
}
