package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.toPrefBoolean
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
import java.util.Date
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
 * 结构化报告采用 RFC-2046 `multipart/alternative`（纯文本 + 内联 CSS HTML 卡片），
 * 带图时包装 `multipart/related` 内嵌 `cid:screenshot`，全程透传冻结配置（Astra 05-05）。
 */
class SmtpProvider(
    private val settingsManager: NotificationSettingsManager,
    private val transportSend: (MimeMessage) -> Unit = Transport::send,
) : NotificationProvider {

    override val id = "SMTP"

    override val supportsImage = true

    override suspend fun send(title: String, content: String): NotificationSendResult =
        sendLegacyInternal(title, content, image = null, settings = settingsManager.current())

    override suspend fun send(title: String, content: String, image: NotificationImage): NotificationSendResult {
        val settings = settingsManager.current()
        return sendPrimaryWithTextFallback(
            retryOnTransient = true,
            sendWithImage = { sendLegacyInternal(title, content, image, settings) },
            sendTextOnly = { sendLegacyInternal(title, content, image = null, settings = settings) },
        )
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
        return sendPrimaryWithTextFallback(
            retryOnTransient = true,
            deliveryGuard = deliveryGuard,
            sendWithImage = {
                val payload = NotificationEmailFormatter.format(report, hasInlineImage = true)
                sendRichInternal(payload, image = image, settings = settings)
            },
            sendTextOnly = {
                val payload = NotificationEmailFormatter.format(report, hasInlineImage = false)
                sendRichInternal(payload, image = null, settings = settings)
            },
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
        content: String,
        image: NotificationImage?,
        settings: NotificationSettings,
    ): NotificationSendResult {
        val config = validateConfig(settings)
            ?: return validateConfigFailure(settings)
        val sanitizedTitle = NotificationTextSanitizer.sanitizeHeaderLine(title, 160)

        return runCatching {
            val session = createSession(config)
            val message = MimeMessage(session).apply {
                setFrom(InternetAddress(config.from))
                setRecipients(Message.RecipientType.TO, InternetAddress.parse(config.to))
                subject = sanitizedTitle
                sentDate = Date()
                val html = NotificationEmailFormatter.formatLegacyHtml(sanitizedTitle, content)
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

    private companion object {
        const val CONNECT_TIMEOUT_MS = "30000"
        const val READ_TIMEOUT_MS = "60000"
        const val TLS_PROTOCOLS = "TLSv1.2 TLSv1.3"
        const val MAX_CAUSE_DEPTH = 12
    }
}
