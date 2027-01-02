package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportSeverity
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import java.time.ZoneId
import java.util.Locale
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/**
 * 12 个外部推送渠道的统一纯 Kotlin 格式化入口。
 *
 * 拆分边界（控制单文件体积）：
 * - 本文件实现 ServerChan / Telegram / DingTalk / Bark / Qmsg / QmsgV3 / Gotify 及共用预算裁剪原语；
 * - [NotificationCardFormatters] 实现 Discord / Discord Webhook / KOOK JSON 卡片；
 * - [NotificationEmailFormatter] 实现 SMTP RFC-2046 纯文本 + HTML 卡片；
 * - [NotificationWebhookFormatter] 实现 CustomWebhook 单次扫描 JSON 安全展开。
 */
object NotificationChannelFormatters {

    private const val SERVERCHAN_TITLE_MAX_CHARS = 32
    private const val SERVERCHAN_DESP_MAX_BYTES = 24_000
    private const val TELEGRAM_HTML_MAX_CHARS = 3_900
    private const val DINGTALK_TITLE_MAX_CHARS = 64
    private const val DINGTALK_BODY_MAX_BYTES = 15_000
    private const val BARK_APNS_MAX_BYTES = 4_096
    private const val BARK_BODY_MAX_BYTES = 2_400
    private const val BARK_TITLE_MAX_BYTES = 180
    private const val BARK_SUBTITLE_MAX_BYTES = 200
    private const val GOTIFY_MAX_CHARS = 16_000
    private const val MAX_TASK_ITEMS = 12
    private const val TRUNCATED_LINE = "[...]"
    internal const val PLAIN_DIVIDER = TaskNotificationTemplateEngine.PLAIN_DIVIDER

    data class ServerChanPayload(val title: String, val desp: String)
    data class TelegramPayload(val text: String, val parseMode: String = "HTML")
    data class DingTalkPayload(val title: String, val markdownText: String)
    data class KookPayload(val type: Int, val content: String)
    data class BarkPayload(
        val title: String,
        val subtitle: String,
        val body: String,
        val group: String,
        val level: String,
        val isArchive: Int,
        val requestJson: String,
    )
    data class GotifyPayload(val title: String, val message: String, val priority: Int, val contentType: String)

    // -------------------------------------------------------------------------
    // 1. ServerChan (title <= 32 chars, Markdown desp <= 24 KB UTF-8)
    // -------------------------------------------------------------------------

    fun formatServerChan(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): ServerChanPayload {
        val rawTitle = buildConciseTitle(report, includePrefix = false)
        val title = NotificationTextSanitizer.safeTruncateChars(
            NotificationTextSanitizer.sanitizeHeaderLine(rawTitle, 120),
            SERVERCHAN_TITLE_MAX_CHARS,
            suffix = "",
        )
        val md = buildMarkdownSections(
            report = report,
            zoneId = zoneId,
            includePrefix = true,
            escape = NotificationTextSanitizer::escapeMarkdown,
            lineBreak = "\n",
            maxSize = SERVERCHAN_DESP_MAX_BYTES,
            measure = { it.encodeToByteArray().size },
            truncate = { text, limit -> NotificationTextSanitizer.safeTruncateUtf8(text, limit) },
            useGfmTables = true,
        )
        return ServerChanPayload(title = title, desp = md)
    }

    // -------------------------------------------------------------------------
    // 2. Telegram (parse_mode = HTML, <= 3900 UTF-16 chars, balanced tags)
    // -------------------------------------------------------------------------

    fun formatTelegramHtml(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): TelegramPayload {
        val e = NotificationTextSanitizer::escapeTelegramHtml
        if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            val cleanTitle = NotificationTextSanitizer.sanitizeInline(report.customRenderedTitle, 200)
            val safeTitle = NotificationTextSanitizer.escapeTelegramHtmlWithinBudget(cleanTitle, 240)
            val header = "<b>$safeTitle</b>"
            val cleanBody = NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, TELEGRAM_HTML_MAX_CHARS)
            val bodyBudget = (TELEGRAM_HTML_MAX_CHARS - header.length - 2).coerceAtLeast(0)
            val safeBody = NotificationTextSanitizer.escapeTelegramHtmlWithinBudget(cleanBody, bodyBudget)
            val text = if (safeBody.isEmpty()) header else "$header\n\n$safeBody"
            return TelegramPayload(text = text, parseMode = "HTML")
        }
        val labels = report.labels
        val blocks = mutableListOf<String>()

        val safeHeadline = NotificationTextSanitizer.safeTruncateChars("${report.effectiveBrandPrefix()} ${report.displayHeadline()}", 200)
        blocks += "<b>${e(safeHeadline)}</b>"
        blocks += e(NotificationTextSanitizer.sanitizeMultiline(report.summary, 500))

        val metaLines = buildList {
            add("${e(labels.fieldStatus)}${e(labels.colonSeparator)}<code>${e(report.statusLabel)}</code>")
            report.profileName?.takeIf(String::isNotBlank)?.let {
                add("${e(labels.fieldProfile)}${e(labels.colonSeparator)}${e(NotificationTextSanitizer.sanitizeInline(it, 60))}")
            }
            report.timing?.let { t ->
                val range = NotificationReport.formatTimeRange(t, zoneId)
                val dur = NotificationReport.formatDuration(t.durationSecs, labels)
                add("${e(labels.fieldTime)}${e(labels.colonSeparator)}<code>${e(range)}</code> (${e(dur)})")
            }
            report.deviceBattery?.let { bat ->
                add("${e(labels.fieldBattery)}${e(labels.colonSeparator)}<code>${e(NotificationReport.formatBattery(bat, labels))}</code>")
            }
            report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                add("${e(labels.fieldTimingBottlenecks)}${e(labels.colonSeparator)}<code>${e(NotificationTextSanitizer.sanitizeInline(perf, 180))}</code>")
            }
        }
        if (metaLines.isNotEmpty()) blocks += metaLines.joinToString("\n")

        report.tasks?.let { ts ->
            val lines = buildList {
                add("<b>${e(labels.sectionTasks)}</b>")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    add("<code>${e(NotificationReport.renderProgressBar(permille))} (${ts.succeeded}/${ts.total})</code>")
                }
                add("<code>${e(NotificationReport.formatTaskCountLine(ts, labels))}</code>")
                if (!report.compact) {
                    ts.items.take(MAX_TASK_ITEMS).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        val name = e(NotificationTextSanitizer.sanitizeInline(item.name, 80))
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " <i>(${e(NotificationTextSanitizer.sanitizeInline(it, 100))})</i>"
                        }.orEmpty()
                        add("$mark $name$detail")
                    }
                    if (ts.items.size > MAX_TASK_ITEMS) {
                        add("<i>${e(labels.formatMore(ts.items.size - MAX_TASK_ITEMS))}</i>")
                    }
                }
            }
            blocks += lines.joinToString("\n")
        }

        report.fishingSummary?.let { fish ->
            val rendered = buildList {
                add("<b>\uD83C\uDFA3 ${e(labels.sectionFishing)}</b>")
                NotificationReport.formatFishingLines(fish, labels, report.compact).forEach { line ->
                    val colonIdx = line.indexOf(labels.colonSeparator)
                    if (colonIdx > 0) {
                        val field = line.substring(0, colonIdx)
                        val value = line.substring(colonIdx + labels.colonSeparator.length)
                        add("\u2022 <b>${e(field)}</b>${e(labels.colonSeparator)}${e(value)}")
                    } else {
                        add("\u2022 ${e(line)}")
                    }
                }
            }
            blocks += rendered.joinToString("\n")
        }

        report.domainSections.forEach { section ->
            NotificationCardFormatters.formatDomainSectionTelegramHtml(section, labels, report.compact)?.let(blocks::add)
        }

        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            blocks += "<b>${e(labels.sectionNotice)}</b>\n<i>${e(NotificationTextSanitizer.sanitizeMultiline(detail, 400))}</i>"
        }

        var body = joinBlocksWithinCharBudget(blocks, TELEGRAM_HTML_MAX_CHARS)

        val logs = effectiveLogTail(report)
        if (logs.isNotEmpty()) {
            val header = "\n\n<b>${e(labels.sectionLogs)}</b>\n<blockquote expandable><pre>"
            val footer = "</pre></blockquote>"
            val remaining = TELEGRAM_HTML_MAX_CHARS - body.length - header.length - footer.length
            if (remaining > TRUNCATED_LINE.length + 16) {
                val escapedLogBlock = fitLogTailLines(
                    logs = logs,
                    budget = remaining,
                    transform = { e(NotificationTextSanitizer.sanitizeInline(it, 200)) },
                    measure = String::length,
                )
                if (escapedLogBlock.isNotEmpty()) {
                    body = "$body$header$escapedLogBlock$footer"
                }
            }
        }

        return TelegramPayload(text = body, parseMode = "HTML")
    }

    // -------------------------------------------------------------------------
    // 3 & 4. Discord / Discord Webhook & 6. KOOK (delegated to NotificationCardFormatters)
    // -------------------------------------------------------------------------

    fun formatDiscordEmbedJson(
        report: NotificationReport,
        attachmentFileName: String? = null,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String = NotificationCardFormatters.formatDiscordEmbedJson(report, attachmentFileName, zoneId)

    fun formatKook(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): KookPayload = NotificationCardFormatters.formatKook(report, zoneId)

    fun formatKookKMarkdown(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String = NotificationCardFormatters.formatKookKMarkdown(report, zoneId)

    // -------------------------------------------------------------------------
    // 5. DingTalk (msgtype=markdown, double-space line breaks, [PetitMeow], <= 15 KB)
    // -------------------------------------------------------------------------

    fun formatDingTalkMarkdown(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): DingTalkPayload {
        // 钉钉关键词校验常配置品牌前缀（默认 [PetitMeow]）：标题与正文均显式保留前缀防拒收
        val rawTitle = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${report.displayHeadline()}"
        val title = NotificationTextSanitizer.safeTruncateChars(
            NotificationTextSanitizer.sanitizeHeaderLine(rawTitle, 120),
            DINGTALK_TITLE_MAX_CHARS,
        )
        // 钉钉移动端/桌面端会把普通单换行折叠为同一行，必须使用 "  \n"（两空格+换行）
        val md = buildMarkdownSections(
            report = report,
            zoneId = zoneId,
            includePrefix = true,
            escape = NotificationTextSanitizer::escapeDingTalkMarkdown,
            lineBreak = "  \n",
            maxSize = DINGTALK_BODY_MAX_BYTES,
            measure = { it.encodeToByteArray().size },
            truncate = { text, limit -> NotificationTextSanitizer.safeTruncateUtf8(text, limit) },
        )
        return DingTalkPayload(title = title, markdownText = md)
    }

    // -------------------------------------------------------------------------
    // 8. Bark (title / subtitle / group / level, strict APNs 4096 B UTF-8 ceiling)
    // -------------------------------------------------------------------------

    fun formatBark(
        report: NotificationReport,
        deviceKey: String,
        zoneId: ZoneId = ZoneId.systemDefault(),
        levelOverride: String? = null,
    ): BarkPayload {
        val labels = report.labels
        val group = report.effectiveBrand()
        val level = if (!BarkLevel.isDefault(levelOverride)) {
            BarkLevel.canonicalize(levelOverride)
        } else {
            val bySeverity = when (report.severity) {
                NotificationReportSeverity.ERROR, NotificationReportSeverity.WARNING -> BarkLevel.TIME_SENSITIVE
                NotificationReportSeverity.SUCCESS, NotificationReportSeverity.INFO -> BarkLevel.ACTIVE
            }
            BarkLevel.canonicalize(bySeverity)
        }
        val rawTitle = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${buildConciseTitle(report, includePrefix = false)}"
        val title = NotificationTextSanitizer.safeTruncateUtf8(
            NotificationTextSanitizer.sanitizeHeaderLine(rawTitle, 120),
            BARK_TITLE_MAX_BYTES,
        )
        var subtitle = NotificationTextSanitizer.safeTruncateUtf8(
            buildBarkSubtitle(report),
            BARK_SUBTITLE_MAX_BYTES,
        )

        // Bark 走 APNs 整包 4096B 红线：正文仅保留精简要点，不塞 80 行全量日志
        val bodyLines = if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            listOf(NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, BARK_BODY_MAX_BYTES))
        } else {
            buildList {
                add(NotificationTextSanitizer.sanitizeMultiline(report.summary, 320))
                report.timing?.let { t ->
                    add("${labels.fieldTime}${labels.colonSeparator}${NotificationReport.formatTimeRange(t, zoneId)} (${NotificationReport.formatDuration(t.durationSecs, labels)})")
                }
                report.deviceBattery?.let { bat ->
                    add("${labels.fieldBattery}${labels.colonSeparator}${NotificationReport.formatBattery(bat, labels)}")
                }
                report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                    add("${labels.fieldTimingBottlenecks}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(perf, 140)}")
                }
                report.tasks?.let { ts ->
                    add("${labels.sectionTasks}${labels.colonSeparator}${NotificationReport.formatTaskCountLine(ts, labels)}")
                    if (!report.compact) {
                        ts.items.filterNot { it.success }.take(4).forEach { item ->
                            val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                                " (${NotificationTextSanitizer.sanitizeInline(it, 80)})"
                            }.orEmpty()
                            add("\u2717 ${NotificationTextSanitizer.sanitizeInline(item.name, 60)}$detail")
                        }
                    }
                }
                report.fishingSummary?.let { fish ->
                    NotificationReport.formatFishingLines(fish, labels, compact = true).forEach { add("\u2022 $it") }
                }
                if (report.domainSections.isNotEmpty()) {
                    NotificationReport.formatDomainSectionLines(report.domainSections, labels, compact = true)
                        .forEach { add(it) }
                }
                report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
                    add("${labels.sectionNotice}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(detail, 180)}")
                }
            }
        }

        var body = NotificationTextSanitizer.safeTruncateUtf8(
            bodyLines.joinToString("\n"),
            BARK_BODY_MAX_BYTES,
        )
        var json = encodeBarkJson(title, subtitle, body, deviceKey, group, level)

        // 兜底收缩：即便 deviceKey 很长或引号转义膨胀，整包 JSON 字节数也绝不超过 APNs 4096 B
        var currentBodyBudget = BARK_BODY_MAX_BYTES
        while (json.encodeToByteArray().size > BARK_APNS_MAX_BYTES && currentBodyBudget > 64) {
            val excess = json.encodeToByteArray().size - BARK_APNS_MAX_BYTES
            currentBodyBudget = (currentBodyBudget - maxOf(excess, 64)).coerceAtLeast(32)
            body = NotificationTextSanitizer.safeTruncateUtf8(body, currentBodyBudget)
            json = encodeBarkJson(title, subtitle, body, deviceKey, group, level)
        }
        if (json.encodeToByteArray().size > BARK_APNS_MAX_BYTES && subtitle.isNotEmpty()) {
            subtitle = ""
            json = encodeBarkJson(title, subtitle, body, deviceKey, group, level)
        }

        return BarkPayload(
            title = title,
            subtitle = subtitle,
            body = body,
            group = group,
            level = level,
            isArchive = 1,
            requestJson = json,
        )
    }

    private fun buildBarkSubtitle(report: NotificationReport): String {
        val labels = report.labels
        val parts = mutableListOf<String>()
        report.fishingSummary?.let { fish ->
            parts += "${fish.catches} ${labels.unitCatches}"
            if (fish.catchesPerHour > 0.0) {
                parts += "${NotificationReport.formatOneDecimal(fish.catchesPerHour)}${labels.unitPerHour}"
            }
        }
        if (parts.isEmpty()) {
            report.tasks?.let { ts ->
                parts += "${ts.succeeded}/${ts.total} ${labels.labelSucceeded}"
                if (ts.failed > 0) parts += "${ts.failed} ${labels.labelFailed}"
            }
        }
        report.timing?.let { t ->
            parts += NotificationReport.formatDuration(t.durationSecs, labels)
        }
        if (parts.isEmpty()) parts += report.statusLabel
        return NotificationTextSanitizer.sanitizeInline(parts.joinToString(" \u00B7 "), 120)
    }

    private fun encodeBarkJson(
        title: String,
        subtitle: String,
        body: String,
        deviceKey: String,
        group: String,
        level: String,
    ): String = buildJsonObject {
        put("title", title)
        if (subtitle.isNotBlank()) put("subtitle", subtitle)
        put("body", body)
        put("device_key", deviceKey)
        put("group", group)
        put("level", level)
        put("isArchive", 1)
    }.toString()

    // -------------------------------------------------------------------------
    // 9 & 10. Qmsg & QmsgV3 (Plain text structured card, zero Markdown noise, <= 1800)
    // -------------------------------------------------------------------------

    fun formatQmsgPlainCard(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String {
        if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            val customCard = buildString {
                appendLine(NotificationTextSanitizer.sanitizeHeaderLine(report.customRenderedTitle, 100))
                appendLine(PLAIN_DIVIDER)
                append(NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, QMSG_MAX_MSG_LENGTH))
            }
            return NotificationTextSanitizer.safeTruncateChars(customCard, QMSG_MAX_MSG_LENGTH)
        }
        val labels = report.labels
        val headerInner = NotificationTextSanitizer.sanitizeInline(
            "${report.effectiveBrand()} \u00B7 ${buildConciseTitle(report, includePrefix = false)}",
            90,
        )
        val header = labels.formatQmsgHeader(headerInner)

        val sections = mutableListOf<String>()
        val topLines = buildList {
            add(header)
            add(PLAIN_DIVIDER)
            add(NotificationTextSanitizer.sanitizeMultiline(report.summary, 400))
            add("${labels.fieldStatus}${labels.colonSeparator}${report.statusLabel}")
            report.profileName?.takeIf(String::isNotBlank)?.let {
                add("${labels.fieldProfile}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(it, 50)}")
            }
            report.timing?.let { t ->
                val range = NotificationReport.formatTimeRange(t, zoneId)
                val dur = NotificationReport.formatDuration(t.durationSecs, labels)
                add("${labels.fieldTime}${labels.colonSeparator}$range ($dur)")
            }
            report.deviceBattery?.let { bat ->
                add("${labels.fieldBattery}${labels.colonSeparator}${NotificationReport.formatBattery(bat, labels)}")
            }
            report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                add("${labels.fieldTimingBottlenecks}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(perf, 140)}")
            }
        }
        sections += topLines.joinToString("\n")

        report.tasks?.let { ts ->
            val taskLines = buildList {
                add(labels.formatQmsgHeader(labels.sectionTasks))
                add("\u2022 ${NotificationReport.formatTaskCountLine(ts, labels)}")
                if (!report.compact) {
                    ts.items.take(8).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " (${NotificationTextSanitizer.sanitizeInline(it, 60)})"
                        }.orEmpty()
                        add("  $mark ${NotificationTextSanitizer.sanitizeInline(item.name, 60)}$detail")
                    }
                    if (ts.items.size > 8) {
                        add("  ${labels.formatMore(ts.items.size - 8)}")
                    }
                }
            }
            sections += taskLines.joinToString("\n")
        }

        report.fishingSummary?.let { fish ->
            val fishLines = buildList {
                add(labels.formatQmsgHeader(labels.sectionFishing))
                NotificationReport.formatFishingLines(fish, labels, report.compact)
                    .forEach { add("\u2022 $it") }
            }
            sections += fishLines.joinToString("\n")
        }

        if (report.domainSections.isNotEmpty()) {
            NotificationReport.formatDomainSectionLines(report.domainSections, labels, report.compact)
                .forEach { sections += it }
        }

        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            sections += "${labels.sectionNotice}${labels.colonSeparator}${NotificationTextSanitizer.sanitizeMultiline(detail, 300)}"
        }

        var message = joinBlocksWithinCharBudget(sections, QMSG_MAX_MSG_LENGTH)
        val logs = effectiveLogTail(report)
        if (logs.isNotEmpty()) {
            val logHeader = "\n\n${labels.formatQmsgHeader(labels.sectionLogs)}\n"
            val remaining = QMSG_MAX_MSG_LENGTH - message.length - logHeader.length
            if (remaining > TRUNCATED_LINE.length + 16) {
                val fitted = fitLogTailLines(
                    logs = logs,
                    budget = remaining,
                    transform = { NotificationTextSanitizer.sanitizeInline(it, 140) },
                    measure = String::length,
                )
                if (fitted.isNotEmpty()) message = "$message$logHeader$fitted"
            }
        }
        return NotificationTextSanitizer.safeTruncateChars(message, QMSG_MAX_MSG_LENGTH)
    }

    // -------------------------------------------------------------------------
    // 11. Gotify (GFM Markdown + extras client::display contentType + priority 5/7/8)
    // -------------------------------------------------------------------------

    fun formatGotify(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): GotifyPayload {
        val rawTitle = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${report.displayHeadline()}"
        val title = NotificationTextSanitizer.sanitizeHeaderLine(
            rawTitle,
            140,
        )
        val priority = when (report.severity) {
            NotificationReportSeverity.SUCCESS, NotificationReportSeverity.INFO -> 5
            NotificationReportSeverity.WARNING -> 7
            NotificationReportSeverity.ERROR -> 8
        }
        val markdown = buildMarkdownSections(
            report = report,
            zoneId = zoneId,
            includePrefix = false,
            escape = NotificationTextSanitizer::escapeMarkdown,
            lineBreak = "\n",
            maxSize = GOTIFY_MAX_CHARS,
            measure = String::length,
            truncate = { text, limit -> NotificationTextSanitizer.safeTruncateChars(text, limit) },
            useGfmTables = true,
        )
        return GotifyPayload(
            title = title,
            message = markdown,
            priority = priority,
            contentType = "text/markdown",
        )
    }

    // -------------------------------------------------------------------------
    // 12. CustomWebhook (delegated to NotificationWebhookFormatter)
    // -------------------------------------------------------------------------

    fun renderCustomWebhookBody(
        template: String,
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String = NotificationWebhookFormatter.renderCustomWebhookBody(template, report, zoneId)

    fun renderLegacyWebhookBody(
        template: String,
        title: String,
        content: String,
        timestampMs: Long = System.currentTimeMillis(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String = NotificationWebhookFormatter.renderLegacyWebhookBody(template, title, content, timestampMs, zoneId)

    // -------------------------------------------------------------------------
    // Shared Markdown & budget helpers (internal to provider package)
    // -------------------------------------------------------------------------

    internal fun buildMarkdownSections(
        report: NotificationReport,
        zoneId: ZoneId,
        includePrefix: Boolean,
        escape: (String) -> String,
        lineBreak: String,
        maxSize: Int,
        measure: (String) -> Int,
        truncate: (String, Int) -> String,
        useGfmTables: Boolean = false,
    ): String {
        if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedMarkdownBody != null) {
            val prefix = report.effectiveBrandPrefix()
            val header = if (includePrefix && !report.customRenderedTitle.contains(prefix)) {
                "### $prefix ${escape(report.customRenderedTitle)}"
            } else {
                "### ${escape(report.customRenderedTitle)}"
            }
            val customBody = NotificationTextSanitizer.sanitizeMultiline(report.customRenderedMarkdownBody, maxSize)
                .replace("\n", lineBreak)
            return truncate("$header\n\n$customBody", maxSize)
        }
        val labels = report.labels
        val prefix = report.effectiveBrandPrefix()
        val blocks = mutableListOf<String>()

        // 保留字面量品牌前缀不转义，避免钉钉「关键词安全校验」因转义方括号拒收
        val escapedHeadline = escape(report.displayHeadline())
        blocks += if (includePrefix) "### $prefix $escapedHeadline" else "### $escapedHeadline"

        val overviewLines = buildList {
            add("> ${escape(NotificationTextSanitizer.sanitizeInline(report.summary, 400))}")
            add("- **${escape(labels.fieldStatus)}**${escape(labels.colonSeparator)}${escape(report.statusLabel)}")
            report.profileName?.takeIf(String::isNotBlank)?.let {
                add("- **${escape(labels.fieldProfile)}**${escape(labels.colonSeparator)}${escape(NotificationTextSanitizer.sanitizeInline(it, 60))}")
            }
            report.timing?.let { t ->
                val range = NotificationReport.formatTimeRange(t, zoneId)
                val dur = NotificationReport.formatDuration(t.durationSecs, labels)
                add("- **${escape(labels.fieldTime)}**${escape(labels.colonSeparator)}`$range` (${escape(dur)})")
            }
            report.deviceBattery?.let { bat ->
                val batText = NotificationTextSanitizer.sanitizeInlineCodeContent(
                    NotificationReport.formatBattery(bat, labels),
                )
                add("- **${escape(labels.fieldBattery)}**${escape(labels.colonSeparator)}`$batText`")
            }
            report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                add("- **${escape(labels.fieldTimingBottlenecks)}**${escape(labels.colonSeparator)}`${NotificationTextSanitizer.sanitizeInlineCodeContent(NotificationTextSanitizer.sanitizeInline(perf, 180))}`")
            }
        }
        blocks += overviewLines.joinToString(lineBreak)

        report.tasks?.let { ts ->
            val taskLines = buildList {
                add("#### \uD83D\uDCCA ${escape(labels.sectionTasks)}")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    add("`${NotificationReport.renderProgressBar(permille)}` \u00B7 **${ts.succeeded} / ${ts.total}**")
                }
                add("- ${escape(NotificationReport.formatTaskCountLine(ts, labels))}")
                if (!report.compact) {
                    ts.items.take(MAX_TASK_ITEMS).forEach { item ->
                        val mark = if (item.success) "\u2705" else "\u274C"
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " (${escape(NotificationTextSanitizer.sanitizeInline(it, 100))})"
                        }.orEmpty()
                        add("- $mark ${escape(NotificationTextSanitizer.sanitizeInline(item.name, 80))}$detail")
                    }
                    if (ts.items.size > MAX_TASK_ITEMS) {
                        add("- ${escape(labels.formatMore(ts.items.size - MAX_TASK_ITEMS))}")
                    }
                }
            }
            blocks += taskLines.joinToString(lineBreak)
        }

        report.fishingSummary?.let { fish ->
            val rawLines = NotificationReport.formatFishingLines(fish, labels, report.compact)
            val fishLines = buildList {
                add("#### \uD83C\uDFA3 ${escape(labels.sectionFishing)}")
                if (useGfmTables && rawLines.any { it.contains(labels.colonSeparator) }) {
                    add("| ${escape(labels.sectionFishing)} | ${escape(labels.fieldStatus)} |")
                    add("| :--- | :--- |")
                    rawLines.forEach { line ->
                        val colonIdx = line.indexOf(labels.colonSeparator)
                        if (colonIdx > 0) {
                            val field = escape(line.substring(0, colonIdx)).replace("|", "\\|")
                            val value = escape(line.substring(colonIdx + labels.colonSeparator.length)).replace("|", "\\|")
                            add("| **$field** | $value |")
                        } else {
                            val cell = escape(line).replace("|", "\\|")
                            add("| - | $cell |")
                        }
                    }
                } else {
                    rawLines.forEach { line ->
                        val colonIdx = line.indexOf(labels.colonSeparator)
                        if (colonIdx > 0) {
                            val field = line.substring(0, colonIdx)
                            val value = line.substring(colonIdx + labels.colonSeparator.length)
                            add("- **${escape(field)}**${escape(labels.colonSeparator)}${escape(value)}")
                        } else {
                            add("- ${escape(line)}")
                        }
                    }
                }
            }
            blocks += fishLines.joinToString(lineBreak)
        }

        report.domainSections.forEach { section ->
            NotificationCardFormatters.formatDomainSectionMarkdown(section, labels, report.compact, escape, lineBreak)?.let(blocks::add)
        }

        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            val escapedDetail = escape(NotificationTextSanitizer.sanitizeMultiline(detail, 400))
                .replace("\n", lineBreak)
            blocks += "#### ${escape(labels.sectionNotice)}$lineBreak$escapedDetail"
        }

        var body = joinBlocksWithinBudget(blocks, maxSize, measure, truncate)
        val logs = effectiveLogTail(report)
        if (logs.isNotEmpty()) {
            val header = "\n\n---\n\n#### ${escape(labels.sectionLogs)}\n```\n"
            val footer = "\n```"
            val remaining = maxSize - measure(body) - measure(header) - measure(footer)
            if (remaining > measure(TRUNCATED_LINE) + 20) {
                val fitted = fitLogTailLines(
                    logs = logs,
                    budget = remaining,
                    transform = {
                        NotificationTextSanitizer.sanitizeCodeFenceContent(
                            NotificationTextSanitizer.sanitizeInline(it, 200),
                        )
                    },
                    measure = measure,
                )
                if (fitted.isNotEmpty()) body = "$body$header$fitted$footer"
            }
        }
        return body
    }

    internal fun effectiveLogTail(report: NotificationReport): List<String> =
        if (report.compact || report.status == NotificationReportStatus.PROGRESS) emptyList() else report.logTail

    /** 保留最新日志行，先裁最旧行并在顶部补 `[...]`，确保绝不截断在单行中间。 */
    internal fun fitLogTailLines(
        logs: List<String>,
        budget: Int,
        transform: (String) -> String,
        measure: (String) -> Int,
    ): String {
        if (logs.isEmpty() || budget <= 0) return ""
        val transformed = logs.map(transform).filter(String::isNotBlank)
        if (transformed.isEmpty()) return ""
        val full = transformed.joinToString("\n")
        if (measure(full) <= budget) return full

        val markerCost = measure(TRUNCATED_LINE)
        var remaining = budget - markerCost
        if (remaining <= 0) return ""
        val kept = ArrayDeque<String>()
        for (line in transformed.asReversed()) {
            val cost = measure(line) + 1
            if (cost > remaining) break
            remaining -= cost
            kept.addFirst(line)
        }
        if (kept.isEmpty()) return ""
        return buildString {
            append(TRUNCATED_LINE)
            for (line in kept) {
                append('\n').append(line)
            }
        }
    }

    private fun joinBlocksWithinCharBudget(blocks: List<String>, maxChars: Int): String =
        joinBlocksWithinBudget(
            blocks = blocks,
            maxSize = maxChars,
            measure = String::length,
            truncate = { text, limit -> NotificationTextSanitizer.safeTruncateChars(text, limit) },
        )

    private fun joinBlocksWithinBudget(
        blocks: List<String>,
        maxSize: Int,
        measure: (String) -> Int,
        truncate: (String, Int) -> String,
    ): String {
        val sb = StringBuilder()
        for (block in blocks) {
            if (block.isEmpty()) continue
            val candidate = if (sb.isEmpty()) block else "$sb\n\n$block"
            if (measure(candidate) <= maxSize) {
                if (sb.isNotEmpty()) sb.append("\n\n")
                sb.append(block)
            } else if (sb.isEmpty()) {
                return truncate(block, maxSize)
            } else {
                break
            }
        }
        return sb.toString()
    }

    private fun buildConciseTitle(report: NotificationReport, includePrefix: Boolean): String = buildString {
        if (includePrefix) append(report.effectiveBrandPrefix()).append(' ')
        if (report.datePrefix.isNotBlank()) {
            append(NotificationTextSanitizer.sanitizeInline(report.datePrefix, 10)).append(' ')
        }
        append(NotificationTextSanitizer.sanitizeInline(report.title, 80))
    }
}
