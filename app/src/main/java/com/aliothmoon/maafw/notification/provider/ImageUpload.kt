package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.MultipartBody
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import timber.log.Timber

internal fun NotificationImage.toRequestBody(): RequestBody = bytes.toRequestBody(mimeType.toMediaType())

internal fun discordMultipart(content: String, image: NotificationImage): MultipartBody =
    MultipartBody.Builder()
        .setType(MultipartBody.FORM)
        .addFormDataPart("payload_json", buildJsonObject { put("content", content) }.toString())
        .addFormDataPart("files[0]", image.fileName, image.toRequestBody())
        .build()

/** Discord Embed 富卡片 + 附件截图（payload_json 内 Embed 可引用 `attachment://<fileName>`）。 */
internal fun discordEmbedMultipart(payloadJson: String, image: NotificationImage): MultipartBody =
    MultipartBody.Builder()
        .setType(MultipartBody.FORM)
        .addFormDataPart("payload_json", payloadJson)
        .addFormDataPart("files[0]", image.fileName, image.toRequestBody())
        .build()

/**
 * 先发文字、成功后再按许可与 R1 [deliveryGuard] 补发图片的通用辅助（供 Telegram / KOOK 结构化发送共用）。
 * 文字发送成功即返回 Success；[canAttachImage] 或 `deliveryGuard.canDeliver(1)` 复核不通过时立即跳过二次发图。
 */
internal suspend fun NotificationProvider.sendPrimaryThenAttach(
    sendPrimary: suspend () -> NotificationSendResult,
    canAttachImage: (suspend () -> Boolean)? = null,
    deliveryGuard: NotificationDeliveryGuard? = null,
    attach: suspend () -> Unit,
): NotificationSendResult {
    val result = sendPrimary()
    if (result is NotificationSendResult.Success &&
        (canAttachImage?.invoke() != false) &&
        (deliveryGuard == null || deliveryGuard.canDeliver(1))
    ) {
        try {
            attach()
        } catch (ce: CancellationException) {
            throw ce
        } catch (_: DeliveryAbortedByGuardException) {
            Timber.i("%s secondary image attachment aborted by delivery guard", id)
        } catch (t: Throwable) {
            Timber.e(t, "%s image send failed", id)
        }
    }
    return result
}

/**
 * 图文同次请求发送的通用辅助（供 Discord / DiscordWebhook / SMTP 结构化发送共用）：
 * 附件被拒（或显式要求瞬态重试）时，先经 R1 [deliveryGuard] 复核再降级重发纯文字版，全程透传同一份冻结配置。
 */
internal suspend fun NotificationProvider.sendPrimaryWithTextFallback(
    retryOnTransient: Boolean = false,
    deliveryGuard: NotificationDeliveryGuard? = null,
    sendWithImage: suspend () -> NotificationSendResult,
    sendTextOnly: suspend () -> NotificationSendResult,
): NotificationSendResult {
    val result = sendWithImage()
    val retry = result is NotificationSendResult.Failed ||
        (retryOnTransient && result is NotificationSendResult.Transient)
    if (!retry) return result
    if (deliveryGuard != null && !deliveryGuard.canDeliver(1)) {
        throw DeliveryAbortedByGuardException()
    }
    Timber.w("%s image send failed, retry without image", id)
    return sendTextOnly()
}

/**
 * 文字和图片同一次请求发出的渠道用：附件被拒就退回纯文字
 * 网络异常默认不重发，对端可能其实已经收到
 */
/** 图片单独发一条的渠道用：文字发成了才补图，图发不出去不影响结果 */
internal suspend fun NotificationProvider.sendThenAttach(
    title: String,
    content: String,
    attach: suspend () -> Unit,
): NotificationSendResult {
    val result = send(title, content)
    if (result is NotificationSendResult.Success) {
        runCatching { attach() }.onFailure { Timber.e(it, "%s image send failed", id) }
    }
    return result
}

internal suspend fun NotificationProvider.sendWithTextFallback(
    title: String,
    content: String,
    retryOnTransient: Boolean = false,
    sendWithImage: suspend () -> NotificationSendResult,
): NotificationSendResult {
    val result = sendWithImage()
    val retry = result is NotificationSendResult.Failed ||
        (retryOnTransient && result is NotificationSendResult.Transient)
    if (!retry) return result
    Timber.w("%s image send failed, retry without image", id)
    return send(title, content)
}
