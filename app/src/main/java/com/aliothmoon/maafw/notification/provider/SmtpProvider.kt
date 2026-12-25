package com.aliothmoon.maafw.notification.provider

import android.content.Context
import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationKind
import com.aliothmoon.maafw.notification.NotificationLogLine
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.runner.RunLogKind
import jakarta.activation.DataHandler
import jakarta.mail.AuthenticationFailedException
import jakarta.mail.Authenticator
import jakarta.mail.Message
import jakarta.mail.MessagingException
import jakarta.mail.Part
import jakarta.mail.PasswordAuthentication
import jakarta.mail.SendFailedException
import jakarta.mail.Session
import jakarta.mail.Transport
import jakarta.mail.internet.AddressException
import jakarta.mail.internet.InternetAddress
import jakarta.mail.internet.MimeBodyPart
import jakarta.mail.internet.MimeMessage
import jakarta.mail.internet.MimeMultipart
import jakarta.mail.util.ByteArrayDataSource
import java.security.cert.CertPathValidatorException
import java.security.cert.CertificateException
import java.time.LocalDateTime
import java.time.format.DateTimeFormatter
import java.util.Date
import java.util.Locale
import java.util.Properties
import javax.net.ssl.SSLException
import javax.net.ssl.SSLHandshakeException
import javax.net.ssl.SSLPeerUnverifiedException
import timber.log.Timber

/**
 * SMTP 发信；唯一不走 HTTP 的渠道
 *
 * `Transport.send` 是阻塞的，靠调用方（[com.aliothmoon.maafw.notification.ExternalNotificationService]）
 * 已经在 IO 上跑来兜住。超时全部显式给死：默认是无限等，服务器不回时整条发送协程会一直挂着。
 * - 结构化报告采用 RFC-2046 `multipart/alternative`（纯文本 + 响应式 HTML 卡片），带图时包装
 *   `multipart/related` 内嵌 `cid:screenshot`，全程透传冻结配置（Astra 05-05）。
 * - 通用文本/日志通道使用无品牌本地化 HTML 模板（`R.raw.smtp_email_template`），通过 [renderText]
 *   遵循应用内语言，并按 [NotificationKind] / [RunLogKind] 着色。
 * - 仅在传输期 [NotificationSendResult.Transient] 异常时降级重发纯文本，配置校验与认证/TLS/地址失败绝不重试。
 */
class SmtpProvider(
    private val context: Context?,
    private val settingsManager: NotificationSettingsManager,
    /** [UiText] → 成品文本；走 [com.aliothmoon.maafw.i18n.LocalizedTextRenderer] 确保遵循应用内语言 */
    private val renderText: (UiText) -> String = UiText::toString,
    private val templateProvider: (() -> String)? = null,
    private val clock: () -> LocalDateTime = LocalDateTime::now,
    private val transportSend: (MimeMessage) -> Unit = Transport::send,
) : NotificationProvider {

    constructor(
        settingsManager: NotificationSettingsManager,
        transportSend: (MimeMessage) -> Unit = Transport::send,
    ) : this(
        context = null,
        settingsManager = settingsManager,
        renderText = UiText::toString,
        templateProvider = null,
        clock = LocalDateTime::now,
        transportSend = transportSend,
    )

    private val appContext: Context? = context?.applicationContext
    private val template: String by lazy {
        templateProvider?.invoke()
            ?: runCatching {
                appContext?.resources?.openRawResource(R.raw.smtp_email_template)
                    ?.use { it.readBytes().decodeToString() }
            }.getOrNull()
            ?: FALLBACK_TEMPLATE
    }

    override val id = "SMTP"

    override val supportsImage = true

    override suspend fun send(title: String, content: String): NotificationSendResult =
        send(title, content, emptyList(), kind = null, image = null)

    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult =
        send(title, content, emptyList(), kind = null, image = image)

    override suspend fun send(
        title: String,
        body: String,
        logs: List<NotificationLogLine>,
        kind: NotificationKind?,
        image: NotificationImage?,
    ): NotificationSendResult {
        val settings = settingsManager.current()
        if (image == null) return sendLegacyInternal(title, body, logs, kind, image = null, settings = settings)
        // 配置校验失败、认证/TLS/地址拒收归 Failed，重试纯文本毫无意义；仅传输期 Transient 降级重试
        val result = sendLegacyInternal(title, body, logs, kind, image = image, settings = settings)
        if (result !is NotificationSendResult.Transient) return result
        Timber.w("%s image send failed, retry without image", id)
        return sendLegacyInternal(title, body, logs, kind, image = null, settings = settings)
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
        val allowImage = image != null && (canAttachImage?.invoke() != false)
        if (!allowImage) {
            val payload = NotificationEmailFormatter.format(report, hasInlineImage = false)
            return sendRichInternal(payload, image = null, settings = settings)
        }
        val withImageResult = sendRichInternal(
            payload = NotificationEmailFormatter.format(report, hasInlineImage = true),
            image = image,
            settings = settings,
        )
        // 配置校验 / 认证 / TLS / 收件人拒收等 Failed 绝不降级重发，仅发送期 Transient 重试纯文本
        if (withImageResult !is NotificationSendResult.Transient) return withImageResult
        if (deliveryGuard != null && !deliveryGuard.canDeliver(1)) {
            throw DeliveryAbortedByGuardException()
        }
        Timber.w("%s image send failed, retry without image", id)
        return sendRichInternal(
            payload = NotificationEmailFormatter.format(report, hasInlineImage = false),
            image = null,
            settings = settings,
        )
    }

    private fun sendRichInternal(
        payload: NotificationEmailFormatter.SmtpPayload,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val config = validateConfig(settings)
            ?: return validateConfigFailure(settings)

        // 主题不能带换行：MIME 头按行分隔，塞进去等于伪造出一个头（header injection）
        val safeSubject = NotificationTextSanitizer.sanitizeHeaderLine(payload.subject, 160)

        return runCatching {
            val session = createSession(config)
            val message = MimeMessage(session).apply {
                setFrom(InternetAddress(config.from))
                setRecipients(Message.RecipientType.TO, InternetAddress.parse(config.to))
                subject = safeSubject
                sentDate = Date()
                val alternative = MimeMultipart("alternative").apply {
                    addBodyPart(MimeBodyPart().apply { setText(payload.plainText, "UTF-8", "plain") })
                    addBodyPart(MimeBodyPart().apply { setContent(payload.htmlBody, "text/html; charset=UTF-8") })
                }
                if (image == null) {
                    setContent(alternative)
                } else {
                    val related = MimeMultipart("related").apply {
                        addBodyPart(MimeBodyPart().apply { setContent(alternative) })
                        addBodyPart(
                            MimeBodyPart().apply {
                                dataHandler = DataHandler(ByteArrayDataSource(image.bytes, image.mimeType))
                                fileName = image.fileName
                                disposition = Part.INLINE
                                setHeader("Content-ID", "<${NotificationEmailFormatter.INLINE_IMAGE_CID}>")
                            },
                        )
                    }
                    setContent(related)
                }
            }
            transportSend(message)
            NotificationSendResult.Success
        }.getOrElse {
            Timber.e(it, "SMTP send failed")
            classifyFailure(it)
        }
    }

    private fun sendLegacyInternal(
        title: String,
        body: String,
        logs: List<NotificationLogLine>,
        kind: NotificationKind?,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val config = validateConfig(settings)
            ?: return validateConfigFailure(settings)
        val sanitizedTitle = NotificationTextSanitizer.sanitizeHeaderLine(title, 160)

        return runCatching {
            val html = buildHtmlBody(sanitizedTitle, renderContent(body, logs), kind)
            val session = createSession(config)
            val message = MimeMessage(session).apply {
                setFrom(InternetAddress(config.from))
                setRecipients(Message.RecipientType.TO, InternetAddress.parse(config.to))
                subject = sanitizedTitle
                sentDate = Date()
                if (image == null) {
                    setContent(html, "text/html; charset=UTF-8")
                } else {
                    setContent(
                        MimeMultipart(
                            MimeBodyPart().apply { setContent(html, "text/html; charset=UTF-8") },
                            MimeBodyPart().apply {
                                dataHandler = DataHandler(ByteArrayDataSource(image.bytes, image.mimeType))
                                fileName = image.fileName
                            },
                        ),
                    )
                }
            }
            transportSend(message)
            NotificationSendResult.Success
        }.getOrElse {
            Timber.e(it, "SMTP send failed")
            classifyFailure(it)
        }
    }

    /** 正文与占位值一律转义且单遍替换：用户任务名里出现 `<` 或 `{title}` 不会被解析或二次展开 */
    internal fun buildHtmlBody(title: String, content: String, kind: NotificationKind?): String {
        val label = resolveAppLabel()
        val (chipColor, chipTextRes) = when (kind) {
            NotificationKind.TASK_COMPLETE -> "#1f883d" to R.string.notification_email_chip_task_complete
            NotificationKind.TASK_ERROR, NotificationKind.TASK_COMPLETE_WITH_ERRORS ->
                "#d1242f" to R.string.notification_email_chip_task_error
            null -> "#111214" to R.string.notification_email_chip_notification
        }
        val values = mapOf(
            "lang" to escapeHtml(resolveLanguageTag()),
            "pageTitle" to escapeHtml(renderText(uiTextOf(R.string.notification_email_page_title, label))),
            "appLabel" to escapeHtml(label),
            "subtitle" to str(R.string.notification_email_subtitle),
            "chipColor" to chipColor,
            "chipText" to str(chipTextRes),
            "time" to clock().format(TIME_FORMAT),
            "greeting" to str(R.string.notification_email_hello),
            "title" to escapeHtml(title),
            "content" to content,
            "footerLineOne" to escapeHtml(renderText(uiTextOf(R.string.notification_email_footer_line_one, label))),
            "footerLineTwo" to str(R.string.notification_email_footer_line_two),
            "externalNotification" to str(R.string.notification_email_external_notification),
        )
        return TEMPLATE_TOKEN.replace(template) { values[it.groupValues[1]] ?: it.value }
    }

    internal fun renderContent(body: String, logs: List<NotificationLogLine>): String = buildString {
        append(body.toHtmlLines())
        if (logs.isNotEmpty()) {
            append("<br/><br/>")
            logs.forEachIndexed { index, log ->
                if (index > 0) append("<br/>")
                val (cssClass, color) = logStyle(log.kind)
                append("<span class='log-trace' style='color:#6e7681;'>")
                append(escapeHtml(log.formattedTime)).append("&nbsp; </span>")
                append("<span class='").append(cssClass).append("' style='color:").append(color).append(";'>")
                append(log.content.toHtmlLines()).append("</span>")
            }
        }
    }

    private fun resolveAppLabel(): String = runCatching {
        appContext?.applicationInfo?.loadLabel(appContext.packageManager)?.toString()?.takeIf { it.isNotBlank() }
    }.getOrNull() ?: renderText(uiTextOf(R.string.app_name)).takeIf { it.isNotBlank() } ?: DEFAULT_APP_LABEL

    private fun resolveLanguageTag(): String = runCatching {
        appContext?.resources?.configuration?.locales?.get(0)?.toLanguageTag()
    }.getOrNull()?.takeIf { it.isNotBlank() } ?: Locale.getDefault().toLanguageTag()

    private fun str(@StringRes id: Int): String = escapeHtml(renderText(uiTextOf(id)))

    private fun String.toHtmlLines(): String = escapeHtml(replace("\r", "")).replace("\n", "<br/>")

    private fun createSession(config: SmtpConfig): Session {
        val properties = buildSessionProperties(config)
        val authenticator = if (config.requireAuth) {
            object : Authenticator() {
                override fun getPasswordAuthentication() = PasswordAuthentication(config.user, config.password)
            }
        } else {
            null
        }
        return Session.getInstance(properties, authenticator)
    }

    internal fun buildSessionProperties(settings: NotificationSettings): Properties? =
        validateConfig(settings)?.let(::buildSessionProperties)

    private fun buildSessionProperties(config: SmtpConfig): Properties = Properties().apply {
        put("mail.transport.protocol", "smtp")
        put("mail.smtp.host", config.server)
        put("mail.smtp.port", config.port.toString())
        put("mail.smtp.auth", config.requireAuth.toString())
        // 两种模式均强制开启服务器主机名与证书校验，禁止明文降级或跳过身份校验
        put("mail.smtp.ssl.checkserveridentity", "true")
        put("mail.smtp.ssl.protocols", TLS_PROTOCOLS)
        if (config.useSsl) {
            put("mail.smtp.ssl.enable", "true")
            put("mail.smtp.starttls.enable", "false")
            put("mail.smtp.starttls.required", "false")
        } else {
            put("mail.smtp.ssl.enable", "false")
            put("mail.smtp.starttls.enable", "true")
            put("mail.smtp.starttls.required", "true")
        }
        put("mail.smtp.connectiontimeout", CONNECT_TIMEOUT_MS)
        put("mail.smtp.timeout", READ_TIMEOUT_MS)
        put("mail.smtp.writetimeout", READ_TIMEOUT_MS)
    }

    /** 精准区分认证失败、TLS 证书/主机名校验失败、STARTTLS 协商失败、地址错误与临时网络波动。 */
    internal fun classifyFailure(error: Throwable): NotificationSendResult {
        val chain = generateSequence(error) { it.cause }.take(MAX_CAUSE_DEPTH).toList()
        if (chain.any { it is AuthenticationFailedException }) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_smtp_auth_failed),
                evidenceOverride = DeliveryEvidence.Failed("smtp_auth"),
            )
        }
        if (chain.any {
                it is SSLHandshakeException ||
                    it is SSLPeerUnverifiedException ||
                    it is CertificateException ||
                    it is CertPathValidatorException
            }
        ) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_smtp_tls_cert),
                evidenceOverride = DeliveryEvidence.Failed("smtp_tls_cert"),
            )
        }
        if (chain.any { it is SSLException } ||
            chain.any {
                it is MessagingException &&
                    it.message?.let { msg ->
                        msg.contains("STARTTLS", ignoreCase = true) ||
                            msg.contains("TLS", ignoreCase = true)
                    } == true
            }
        ) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_smtp_tls_required),
                evidenceOverride = DeliveryEvidence.Failed("smtp_tls_required"),
            )
        }
        if (chain.any { it is AddressException || it is SendFailedException }) {
            return NotificationSendResult.Failed(
                uiTextOf(R.string.notification_err_smtp_address_rejected),
                evidenceOverride = DeliveryEvidence.Failed("smtp_address"),
            )
        }
        return NotificationSendResult.Transient(
            uiTextOf(R.string.notification_err_network),
            evidenceOverride = DeliveryEvidence.Unknown,
        )
    }

    private fun validateConfig(settings: NotificationSettings): SmtpConfig? {
        val server = settings.smtpServer.trim().takeIf { it.isNotBlank() } ?: return null
        val port = settings.smtpPort.trim().toIntOrNull()?.takeIf { it in 1..65535 } ?: return null
        val from = settings.smtpFrom.trim().takeIf { it.isNotBlank() } ?: return null
        val to = settings.smtpTo.trim().takeIf { it.isNotBlank() } ?: return null
        val useSsl = settings.smtpUseSsl.toPrefBoolean()
        val requireAuth = settings.smtpRequireAuthentication.toPrefBoolean()
        val user = settings.smtpUser
        val password = settings.smtpPassword
        if (requireAuth && (user.isBlank() || password.isBlank())) return null
        return SmtpConfig(server, port, from, to, useSsl, requireAuth, user, password)
    }

    private fun validateConfigFailure(settings: NotificationSettings): NotificationSendResult {
        if (settings.smtpServer.isBlank()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_smtp_server_empty))
        }
        if (settings.smtpPort.trim().toIntOrNull()?.takeIf { it in 1..65535 } == null) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_smtp_port_invalid))
        }
        if (settings.smtpFrom.isBlank()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_smtp_from_empty))
        }
        if (settings.smtpTo.isBlank()) {
            return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_smtp_to_empty))
        }
        return NotificationSendResult.Failed(uiTextOf(R.string.notification_err_smtp_auth_empty))
    }

    private data class SmtpConfig(
        val server: String,
        val port: Int,
        val from: String,
        val to: String,
        val useSsl: Boolean,
        val requireAuth: Boolean,
        val user: String,
        val password: String,
    )

    internal companion object {
        const val CONNECT_TIMEOUT_MS = "30000"
        const val READ_TIMEOUT_MS = "60000"
        const val TLS_PROTOCOLS = "TLSv1.2 TLSv1.3"
        const val MAX_CAUSE_DEPTH = 12
        const val DEFAULT_APP_LABEL = "PetitMeow"
        val TEMPLATE_TOKEN = Regex("""\{([a-zA-Z]+)\}""")
        val TIME_FORMAT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm")

        private const val FALLBACK_TEMPLATE =
            """<!DOCTYPE html><html lang="{lang}"><head><meta charset="utf-8" /><title>{pageTitle}</title></head><body><div style="background:#111214;color:#ffffff;padding:16px;"><div>{appLabel}</div><div>{subtitle}</div></div><div style="padding:16px;"><span style="background:{chipColor};color:#ffffff;padding:4px 8px;">{chipText}</span> <span>{time}</span><p>{greeting}</p><h2>{title}</h2><div>{content}</div><hr/><div>{footerLineOne}<br/>{footerLineTwo}</div><div>{externalNotification}</div></div></body></html>"""

        /** 按 [RunLogKind] 映射浅色内联色，深色由模板 CSS 类覆盖 */
        fun logStyle(kind: RunLogKind): Pair<String, String> = when (kind) {
            RunLogKind.Info -> "log-info" to "#0b7285"
            RunLogKind.Success -> "log-success" to "#1f883d"
            RunLogKind.Warning -> "log-warning" to "#9a6700"
            RunLogKind.Error, RunLogKind.AgentError -> "log-error" to "#cf222e"
            RunLogKind.Focus -> "log-focus" to "#0969da"
            RunLogKind.Agent, RunLogKind.Verbose, RunLogKind.Debug -> "log-trace" to "#6e7681"
        }

        fun escapeHtml(text: String): String = NotificationTextSanitizer.escapeHtml(text)
    }
}
