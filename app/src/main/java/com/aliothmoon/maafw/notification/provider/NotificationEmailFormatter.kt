package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportSeverity
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import java.time.ZoneId

/**
 * SMTP 邮件渠道专用格式化器（RFC-2046 `multipart/alternative` 纯文本 + 响应式内联 CSS HTML 卡片）。
 *
 * 独立拆出以控制单文件体积，并保持纯 Kotlin 实现（不依赖 Android `TextUtils.htmlEncode`），
 * 确保邮件 Header 注入防护、全量 HTML 实体转义与 `cid:screenshot` 内嵌图可在纯 JVM 单测充分验证。
 */
object NotificationEmailFormatter {

    const val INLINE_IMAGE_CID = "screenshot"
    private const val MAX_EMAIL_LOG_LINES = 120
    private const val MAX_EMAIL_TASK_ITEMS = 25

    data class SmtpPayload(
        val subject: String,
        val plainText: String,
        val htmlBody: String,
    )

    fun format(
        report: NotificationReport,
        hasInlineImage: Boolean = false,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): SmtpPayload {
        // 主题严格剔除 \r \n 与控制字符，防止 MIME Header 注入
        val rawSubject = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${report.displayHeadline()}"
        val subject = NotificationTextSanitizer.sanitizeHeaderLine(
            rawSubject,
            160,
        )
        val (_, plainBody) = report.toPlainText(zoneId)
        val plainText = "$subject\n\n$plainBody"
        val htmlBody = buildHtmlCard(report, subject, hasInlineImage, zoneId)
        return SmtpPayload(subject = subject, plainText = plainText, htmlBody = htmlBody)
    }

    /** 兼容旧 `SmtpProvider.send(title, content)` 的纯 Kotlin 转义 HTML 包装。 */
    fun formatLegacyHtml(sanitizedTitle: String, content: String): String {
        val safeTitle = NotificationTextSanitizer.escapeHtml(sanitizedTitle)
        val safeContent = NotificationTextSanitizer.escapeHtml(content)
            .replace("\r\n", "\n")
            .replace("\r", "")
            .replace("\n", "<br/>")
        return """
            <!DOCTYPE html>
            <html>
            <body style="margin:0;padding:20px;background:#f5f7fa;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;color:#1f2937;line-height:1.6;">
              <div style="max-width:600px;margin:0 auto;background:#ffffff;border:1px solid #e5e7eb;border-radius:10px;padding:20px;">
                <h2 style="margin:0 0 12px 0;font-size:18px;color:#111827;">$safeTitle</h2>
                <p style="margin:0;font-size:14px;color:#374151;">$safeContent</p>
              </div>
            </body>
            </html>
        """.trimIndent()
    }

    private fun buildHtmlCard(
        report: NotificationReport,
        subject: String,
        hasInlineImage: Boolean,
        zoneId: ZoneId,
    ): String {
        val e = NotificationTextSanitizer::escapeHtml
        val labels = report.labels
        val (accentBg, accentFg, accentBorder) = severityColors(report.severity)
        val imageHtml = if (hasInlineImage) {
            """<div style="margin-top:16px;">""" +
                """<div style="font-size:12px;color:#6b7280;margin-bottom:6px;">${e(labels.attachmentHint)}</div>""" +
                """<img src="cid:$INLINE_IMAGE_CID" alt="screenshot" style="max-width:100%;height:auto;border-radius:8px;border:1px solid #e5e7eb;display:block;"/>""" +
                """</div>"""
        } else {
            ""
        }

        if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            val safeBody = e(NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, 8_000))
                .replace("\n", "<br/>")
            return """
                <!DOCTYPE html>
                <html>
                <body style="margin:0;padding:16px;background:#f3f4f6;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;color:#1f2937;line-height:1.55;">
                  <div style="max-width:620px;margin:0 auto;background:#ffffff;border:1px solid #e5e7eb;border-radius:12px;overflow:hidden;">
                    <div style="padding:16px 20px;background:$accentBg;border-bottom:1px solid $accentBorder;">
                      <span style="display:inline-block;padding:2px 10px;border-radius:999px;background:#ffffff;border:1px solid $accentBorder;color:$accentFg;font-size:12px;font-weight:600;">${e(report.statusLabel)}</span>
                      <h2 style="margin:10px 0 4px 0;font-size:18px;color:#111827;">${e(subject)}</h2>
                    </div>
                    <div style="padding:16px 20px;font-size:14px;color:#374151;">
                      <div>$safeBody</div>
                      $imageHtml
                    </div>
                    <div style="padding:10px 20px;background:#f9fafb;border-top:1px solid #f3f4f6;font-size:12px;color:#6b7280;">
                      ${e(report.effectiveBrand())}
                    </div>
                  </div>
                </body>
                </html>
            """.trimIndent()
        }

        val metaRows = buildString {
            appendKvRow(e(labels.fieldStatus), e(report.statusLabel))
            report.profileName?.takeIf(String::isNotBlank)?.let {
                appendKvRow(e(labels.fieldProfile), e(NotificationTextSanitizer.sanitizeInline(it, 80)))
            }
            report.timing?.let { t ->
                val range = NotificationReport.formatTimeRange(t, zoneId)
                val dur = NotificationReport.formatDuration(t.durationSecs, labels)
                appendKvRow(e(labels.fieldTime), e(range))
                appendKvRow(e(labels.fieldDuration), e(dur))
            }
            report.deviceBattery?.let { bat ->
                appendKvRow(e(labels.fieldBattery), e(NotificationReport.formatBattery(bat, labels)))
            }
            report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                appendKvRow(e(labels.fieldTimingBottlenecks), e(NotificationTextSanitizer.sanitizeInline(perf, 180)))
            }
        }

        val tasksHtml = report.tasks?.let { ts ->
            buildString {
                append("""<div style="margin-top:16px;">""")
                append("""<div style="font-size:14px;font-weight:600;color:#111827;margin-bottom:8px;">${e(labels.sectionTasks)}</div>""")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val pct = (settled * 100L / ts.total).toInt().coerceIn(0, 100)
                    append(
                        """<div style="height:8px;background:#e5e7eb;border-radius:999px;overflow:hidden;margin-bottom:8px;">""" +
                            """<div style="width:$pct%;height:100%;background:$accentFg;"></div></div>""",
                    )
                }
                append("""<div style="font-size:13px;color:#374151;margin-bottom:8px;">${e(NotificationReport.formatTaskCountLine(ts, labels))}</div>""")
                if (!report.compact && ts.items.isNotEmpty()) {
                    append("""<table style="width:100%;border-collapse:collapse;font-size:13px;">""")
                    ts.items.take(MAX_EMAIL_TASK_ITEMS).forEach { item ->
                        val badgeColor = if (item.success) "#15803d" else "#b91c1c"
                        val mark = if (item.success) "&#10003;" else "&#10007;"
                        val name = e(NotificationTextSanitizer.sanitizeInline(item.name, 80))
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            """ <span style="color:#6b7280;">(${e(NotificationTextSanitizer.sanitizeInline(it, 120))})</span>"""
                        }.orEmpty()
                        append(
                            """<tr><td style="padding:5px 0;border-bottom:1px solid #f3f4f6;width:20px;color:$badgeColor;font-weight:700;">$mark</td>""" +
                                """<td style="padding:5px 0;border-bottom:1px solid #f3f4f6;color:#1f2937;">$name$detail</td></tr>""",
                        )
                    }
                    if (ts.items.size > MAX_EMAIL_TASK_ITEMS) {
                        val more = e(labels.formatMore(ts.items.size - MAX_EMAIL_TASK_ITEMS))
                        append("""<tr><td colspan="2" style="padding:6px 0;color:#6b7280;font-size:12px;">$more</td></tr>""")
                    }
                    append("</table>")
                }
                append("</div>")
            }
        }.orEmpty()

        val fishingHtml = report.fishingSummary?.let { fish ->
            val lines = NotificationReport.formatFishingLines(fish, labels, report.compact)
            buildString {
                append("""<div style="margin-top:16px;padding:12px 14px;background:#f8fafc;border:1px solid #e2e8f0;border-radius:8px;">""")
                append("""<div style="font-size:14px;font-weight:600;color:#0f172a;margin-bottom:8px;">${e(labels.sectionFishing)}</div>""")
                append("""<ul style="margin:0;padding-left:18px;font-size:13px;color:#334155;">""")
                lines.forEach { line ->
                    append("""<li style="margin:3px 0;">${e(line)}</li>""")
                }
                append("</ul></div>")
            }
        }.orEmpty()

        val domainSectionsHtml = if (report.domainSections.isNotEmpty()) {
            NotificationReport.formatDomainSectionLines(report.domainSections, labels, report.compact)
                .joinToString("") { block ->
                    """<div style="margin-top:14px;padding:10px 12px;background:#f8fafc;border:1px solid #e2e8f0;border-radius:8px;font-size:13px;color:#334155;">""" +
                        e(block).replace("\n", "<br/>") + "</div>"
                }
        } else {
            ""
        }

        val noticeHtml = report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            """<div style="margin-top:14px;padding:10px 12px;background:#fffbeb;border:1px solid #fde68a;border-radius:8px;font-size:13px;color:#92400e;">""" +
                """<strong>${e(labels.sectionNotice)}${e(labels.colonSeparator)}</strong>${e(NotificationTextSanitizer.sanitizeMultiline(detail, 500)).replace("\n", "<br/>")}</div>"""
        }.orEmpty()

        val logs = if (report.compact || report.status == NotificationReportStatus.PROGRESS) {
            emptyList()
        } else {
            report.logTail.takeLast(MAX_EMAIL_LOG_LINES)
        }
        val logsHtml = if (logs.isNotEmpty()) {
            val escapedLogs = logs.joinToString("\n") { e(NotificationTextSanitizer.sanitizeInline(it, 240)) }
            """<div style="margin-top:16px;">""" +
                """<div style="font-size:14px;font-weight:600;color:#111827;margin-bottom:6px;">${e(labels.sectionLogs)}</div>""" +
                """<pre style="margin:0;padding:12px;background:#0f172a;color:#e2e8f0;border-radius:8px;font-size:12px;line-height:1.5;overflow-x:auto;white-space:pre-wrap;word-break:break-word;">$escapedLogs</pre>""" +
                """</div>"""
        } else {
            ""
        }

        return """
            <!DOCTYPE html>
            <html>
            <body style="margin:0;padding:16px;background:#f3f4f6;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;color:#1f2937;line-height:1.55;">
              <div style="max-width:620px;margin:0 auto;background:#ffffff;border:1px solid #e5e7eb;border-radius:12px;overflow:hidden;">
                <div style="padding:16px 20px;background:$accentBg;border-bottom:1px solid $accentBorder;">
                  <span style="display:inline-block;padding:2px 10px;border-radius:999px;background:#ffffff;border:1px solid $accentBorder;color:$accentFg;font-size:12px;font-weight:600;">${e(report.statusLabel)}</span>
                  <h2 style="margin:10px 0 4px 0;font-size:18px;color:#111827;">${e(subject)}</h2>
                  <div style="font-size:14px;color:#374151;">${e(NotificationTextSanitizer.sanitizeMultiline(report.summary, 600)).replace("\n", "<br/>")}</div>
                </div>
                <div style="padding:16px 20px;">
                  <table style="width:100%;border-collapse:collapse;font-size:13px;">$metaRows</table>
                  $tasksHtml
                  $fishingHtml
                  $domainSectionsHtml
                  $noticeHtml
                  $imageHtml
                  $logsHtml
                </div>
                <div style="padding:10px 20px;background:#f9fafb;border-top:1px solid #f3f4f6;font-size:12px;color:#6b7280;">
                  ${e(report.effectiveBrand())}
                </div>
              </div>
            </body>
            </html>
        """.trimIndent()
    }

    private fun StringBuilder.appendKvRow(key: String, value: String) {
        append(
            """<tr><td style="padding:5px 8px 5px 0;color:#6b7280;width:110px;vertical-align:top;">$key</td>""" +
                """<td style="padding:5px 0;color:#111827;font-weight:500;">$value</td></tr>""",
        )
    }

    private fun severityColors(severity: NotificationReportSeverity): Triple<String, String, String> = when (severity) {
        NotificationReportSeverity.SUCCESS -> Triple("#ecfdf5", "#15803d", "#bbf7d0")
        NotificationReportSeverity.INFO -> Triple("#eff6ff", "#1d4ed8", "#bfdbfe")
        NotificationReportSeverity.WARNING -> Triple("#fffbeb", "#b45309", "#fde68a")
        NotificationReportSeverity.ERROR -> Triple("#fef2f2", "#b91c1c", "#fecaca")
    }
}
