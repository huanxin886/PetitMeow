package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationKind
import com.aliothmoon.maafw.notification.NotificationLogLine
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import kotlinx.serialization.json.Json

/** R1 (#1065): 自动投递门控在发包前或分段前撤销授权时抛出，由上层静默中止且不计入失败弹窗。 */
class DeliveryAbortedByGuardException : RuntimeException("delivery aborted by authorization guard")

/**
 * 一个外部推送渠道
 *
 * [id] 同时是持久化里的渠道标识与 UI 的分组键，**改名等于把用户已启用的渠道弄丢**
 */
interface NotificationProvider {
    val id: String

    /** 能随文字附带图片的渠道置真，其余渠道收到图片时只发文字 */
    val supportsImage: Boolean get() = false

    suspend fun send(title: String, content: String): NotificationSendResult

    /** 图片发送失败不影响文字，结果以文字为准 */
    suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult =
        send(title, content)

    /** 默认拼成纯文本走上面两个；邮件渠道覆盖它按结局类型与日志级别排版 */
    suspend fun send(
        title: String,
        body: String,
        logs: List<NotificationLogLine>,
        kind: NotificationKind?,
        image: NotificationImage?,
    ): NotificationSendResult {
        val content = plainNotificationContent(body, logs)
        return if (image != null) send(title, content, image) else send(title, content)
    }

    /**
     * 结构化通知发送入口：允许按各渠道原生协议排版，并透传启动时冻结的 [frozenSettings]
     * 与发图前的二次许可回调 [canAttachImage]（Astra 05-05）。
     *
     * 默认实现渲染为纯文本并回落到既有 `send(title, content[, image])`，
     * 保证既有测试双与第三方实现无需改动即可编译运行。
     */
    suspend fun send(
        report: NotificationReport,
        image: NotificationImage? = null,
        frozenSettings: NotificationSettings? = null,
        canAttachImage: (suspend () -> Boolean)? = null,
    ): NotificationSendResult {
        val (headline, body) = report.toPlainText()
        val prefixed = if (!report.customRenderedTitle.isNullOrBlank()) {
            headline
        } else {
            "${report.effectiveBrandPrefix()} $headline"
        }
        return if (image != null && supportsImage && (canAttachImage?.invoke() != false)) {
            send(prefixed, body, image)
        } else {
            send(prefixed, body)
        }
    }

    /**
     * R1 (#1065): 带细粒度自动投递门控 [deliveryGuard] 的重载入口；默认先校验门控再委托 4 参 `send`。
     * 需要多段/降级门控或禁重定向/禁重试的渠道（如 QqBotProvider、CustomWebhookProvider）覆写此重载。
     */
    suspend fun send(
        report: NotificationReport,
        image: NotificationImage? = null,
        frozenSettings: NotificationSettings? = null,
        canAttachImage: (suspend () -> Boolean)? = null,
        deliveryGuard: NotificationDeliveryGuard?,
    ): NotificationSendResult {
        if (deliveryGuard != null && !deliveryGuard.canDeliver(0)) {
            throw DeliveryAbortedByGuardException()
        }
        return send(
            report = report,
            image = image,
            frozenSettings = frozenSettings,
            canAttachImage = canAttachImage,
        )
    }
}

/**
 * [Failed] 与 [Transient] 分开：前者是配置或凭据的问题，用户不改就永远发不出去，
 * 每轮都该报；后者是网络抖动，整晚的定时任务里报一串没有意义，只在用户主动测试时露面
 */
sealed interface NotificationSendResult {
    data object Success : NotificationSendResult
    data class Failed(
        val message: UiText,
        val evidenceOverride: DeliveryEvidence? = null,
    ) : NotificationSendResult
    data class Transient(
        val message: UiText,
        val evidenceOverride: DeliveryEvidence? = null,
    ) : NotificationSendResult

    fun toEvidence(): DeliveryEvidence = when (this) {
        Success -> DeliveryEvidence.Accepted
        is Failed -> evidenceOverride ?: DeliveryEvidence.Failed("provider_failed")
        is Transient -> evidenceOverride ?: DeliveryEvidence.Unknown
    }
}

/** 各家的请求/响应体共用一份宽容配置：字段随服务端版本增删，不该因为多一个键就解不出来 */
internal val providerJson = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
    isLenient = true
}

internal fun plainNotificationContent(body: String, logs: List<NotificationLogLine>): String {
    if (logs.isEmpty()) return body
    val rendered = logs.joinToString("\n") { "[${it.formattedTime}] ${it.content}" }
    return "$body\n\n$rendered"
}
