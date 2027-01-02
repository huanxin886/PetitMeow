package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotMarkdownEscaper
import com.aliothmoon.maafw.bot.BotRenderedMessage
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import java.time.ZoneId

/**
 * 同时产出 QQ 原生 Markdown (`msg_type = 2`) 与精排纯文本降级卡片 (`msg_type = 0`)，
 * 保证自动降级无需重新采集快照。
 */
typealias QqBotRenderedMessage = BotRenderedMessage

/**
 * QQ 官方 Bot 报告与交互卡片的本地化文案包（纯 Kotlin，无 Context 依赖，满足源码零中文硬编码规范）。
 */
data class QqBotLabels(
    val brandTitle: String = "PetitMeow",
    val colonSeparator: String = ": ",
    val unitHour: String = "h",
    val unitMinute: String = "m",
    val unitSecond: String = "s",
    val reportFooterBrand: String = "PetitMeow Bot",
) {
    companion object {
        fun resolve(renderText: (UiText) -> String): QqBotLabels = QqBotLabels(
            brandTitle = "PetitMeow",
            colonSeparator = renderText(uiTextOf(R.string.notification_report_colon_sep)),
            unitHour = renderText(uiTextOf(R.string.notification_report_unit_hour)),
            unitMinute = renderText(uiTextOf(R.string.notification_report_unit_minute)),
            unitSecond = renderText(uiTextOf(R.string.notification_report_unit_second)),
            reportFooterBrand = renderText(uiTextOf(R.string.qqbot_brand_name)),
        )
    }
}

/**
 * QQ 官方 Bot 大厂级 Markdown 与精排纯文本双模态格式化器。
 *
 * 排版纪律（依据 QQ 单聊原生 Markdown 稳定支持子集）：
 * - 使用 `##` / `###` 标题、`> ` 摘要引用块、`***` 水平分割线、`- **字段**：值` 列表与行内 `` `code` ``；
 * - 刻意避免 GFM 表格与 ` ``` ` 代码围栏，防止手机 QQ / 桌面 QQ 渲染错乱；
 * - 全部动态字段先经 [NotificationTextSanitizer] 清洗脱敏再做 QQ Markdown 转义，
 *   并通过安全截断保证绝不在 emoji 代理项对中间切断。
 */
object QqBotMessageFormatter {

    const val MARKDOWN_MAX_CHARS: Int = 3_800
    const val PLAIN_MAX_CHARS: Int = 1_800
    private const val MAX_TASK_ITEMS: Int = 12
    internal const val PLAIN_DIVIDER: String = TaskNotificationTemplateEngine.PLAIN_DIVIDER

    /**
     * 渲染 10 格等宽进度条（委托 core 模板引擎共享实现）。
     * 示例：`700 -> "[███████░░░] 70%"`。
     */
    fun renderProgressBar(permille: Int): String =
        TaskNotificationTemplateEngine.renderProgressBar(permille)

    /** 将 [NotificationReport] 渲染为 QQ 原生 Markdown 卡片 + 精排纯文本降级卡片。 */
    fun formatReport(
        report: NotificationReport,
        labels: QqBotLabels = QqBotLabels(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): QqBotRenderedMessage = QqBotRenderedMessage(
        markdown = formatReportMarkdown(report, labels, zoneId),
        plainText = formatReportPlain(report, labels, zoneId),
    )

    /** 兼容旧版 `send(title, content)` 纯文本通知入口。 */
    fun formatLegacy(
        title: String,
        content: String,
        labels: QqBotLabels = QqBotLabels(),
    ): QqBotRenderedMessage {
        val safeTitle = NotificationTextSanitizer.sanitizeInline(title, 100)
        val safeBody = NotificationTextSanitizer.sanitizeMultiline(content, 1_400)
        val md = buildString {
            append("## \uD83D\uDD14 ")
            append(escapeQqMarkdown(safeTitle.ifEmpty { labels.reportFooterBrand }))
            append("\n\n***\n\n")
            safeBody.lineSequence().forEach { line ->
                val trimmed = line.trim()
                if (trimmed.isNotEmpty()) {
                    append("- ").append(escapeQqMarkdown(trimmed)).append('\n')
                }
            }
        }.trimEnd()
        val plain = buildString {
            append('[').append(safeTitle.ifEmpty { labels.reportFooterBrand }).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append(safeBody)
        }.trimEnd()
        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, PLAIN_MAX_CHARS),
        )
    }

    /** 转义 QQ 原生 Markdown 敏感符号（委托 [BotMarkdownEscaper.escapeMarkdown]）。 */
    fun escapeQqMarkdown(text: String): String = BotMarkdownEscaper.escapeMarkdown(text)

    private fun formatReportMarkdown(
        report: NotificationReport,
        qqLabels: QqBotLabels,
        zoneId: ZoneId,
    ): String {
        val reportLabels = report.labels
        val blocks = mutableListOf<String>()
        val cleanTitle = NotificationTextSanitizer.sanitizeInline(report.title, 100)
        val headerTitle = if (report.datePrefix.isNotBlank()) {
            "[${NotificationTextSanitizer.sanitizeInline(report.datePrefix, 12)}] $cleanTitle"
        } else {
            cleanTitle
        }
        val effectiveBrand = report.effectiveBrand().ifBlank { qqLabels.brandTitle }
        blocks += "## ${report.status.badgeEmoji} ${escapeQqMarkdown(effectiveBrand)} \u00B7 ${escapeQqMarkdown(headerTitle)}"

        // 顶部摘要引用条：配置名 + 状态 + 耗时 + 一句话结论
        val quoteMeta = buildList {
            report.profileName?.takeIf(String::isNotBlank)?.let {
                add("**${escapeQqMarkdown(NotificationTextSanitizer.sanitizeInline(it, 50))}**")
            }
            add(escapeQqMarkdown(report.statusLabel))
            report.timing?.let { t ->
                val dur = NotificationReport.formatDuration(t.durationSecs, reportLabels)
                add("`${NotificationReport.formatTimeRange(t, zoneId)}` (${escapeQqMarkdown(dur)})")
            }
            report.deviceBattery?.let { bat ->
                add("\uD83D\uDD0B ${escapeQqMarkdown(NotificationReport.formatBattery(bat, reportLabels))}")
            }
        }.joinToString(" \u00B7 ")
        val summaryLine = escapeQqMarkdown(NotificationTextSanitizer.sanitizeInline(report.summary, 360))
        blocks += buildString {
            if (quoteMeta.isNotBlank()) append("> ").append(quoteMeta)
            if (summaryLine.isNotBlank()) {
                if (isNotEmpty()) append("\n> ") else append("> ")
                append(summaryLine)
            }
        }
        blocks += "***"

        // 任务进度与逐项清单
        report.tasks?.let { ts ->
            val lines = buildList {
                add("### \uD83D\uDCCA ${escapeQqMarkdown(reportLabels.sectionTasks)}")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    add("`${renderProgressBar(permille)}` \u00B7 **${ts.succeeded} / ${ts.total}**")
                }
                add("- ${escapeQqMarkdown(NotificationReport.formatTaskCountLine(ts, reportLabels))}")
                if (!report.compact && ts.items.isNotEmpty()) {
                    ts.items.take(MAX_TASK_ITEMS).forEach { item ->
                        val icon = if (item.success) "\u2705" else "\u274C"
                        val name = escapeQqMarkdown(NotificationTextSanitizer.sanitizeInline(item.name, 70))
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " (${escapeQqMarkdown(NotificationTextSanitizer.sanitizeInline(it, 90))})"
                        }.orEmpty()
                        add("- $icon $name$detail")
                    }
                    if (ts.items.size > MAX_TASK_ITEMS) {
                        add("- ${escapeQqMarkdown(reportLabels.formatMore(ts.items.size - MAX_TASK_ITEMS))}")
                    }
                }
            }
            blocks += lines.joinToString("\n")
        }

        // 钓鱼六项小结
        report.fishingSummary?.let { fish ->
            val fishLines = buildList {
                add("### \uD83C\uDFA3 ${escapeQqMarkdown(reportLabels.sectionFishing)}")
                NotificationReport.formatFishingLines(fish, reportLabels, report.compact).forEach { line ->
                    val colonIdx = line.indexOf(reportLabels.colonSeparator)
                    if (colonIdx > 0) {
                        val field = line.substring(0, colonIdx)
                        val value = line.substring(colonIdx + reportLabels.colonSeparator.length)
                        add("- **${escapeQqMarkdown(field)}**${escapeQqMarkdown(reportLabels.colonSeparator)}${escapeQqMarkdown(value)}")
                    } else {
                        add("- ${escapeQqMarkdown(line)}")
                    }
                }
            }
            blocks += fishLines.joinToString("\n")
        }

        // 补充提示
        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            val safeDetail = escapeQqMarkdown(NotificationTextSanitizer.sanitizeInline(detail, 320))
            blocks += "### \u26A0\uFE0F ${escapeQqMarkdown(reportLabels.sectionNotice)}\n> $safeDetail"
        }

        // 脱敏日志摘录（不用 ``` 代码围栏，改用行内代码列表保 QQ 兼容性）
        if (!report.compact && report.status != NotificationReportStatus.PROGRESS && report.logTail.isNotEmpty()) {
            val logLines = buildList {
                add("### \uD83D\uDCDD ${escapeQqMarkdown(reportLabels.sectionLogs)}")
                report.logTail.takeLast(8).forEach { line ->
                    val clean = NotificationTextSanitizer.sanitizeInline(line, 140).replace('`', '\'')
                    if (clean.isNotBlank()) add("- `$clean`")
                }
            }
            if (logLines.size > 1) {
                blocks += logLines.joinToString("\n")
            }
        }

        return NotificationTextSanitizer.safeTruncateChars(blocks.joinToString("\n\n"), MARKDOWN_MAX_CHARS)
    }

    private fun formatReportPlain(
        report: NotificationReport,
        qqLabels: QqBotLabels,
        zoneId: ZoneId,
    ): String {
        val reportLabels = report.labels
        val cleanTitle = NotificationTextSanitizer.sanitizeInline(report.title, 90)
        val sections = mutableListOf<String>()

        val top = buildList {
            val headerInner = buildString {
                append(report.effectiveBrand().ifBlank { qqLabels.brandTitle }).append(" \u00B7 ")
                if (report.datePrefix.isNotBlank()) {
                    append(NotificationTextSanitizer.sanitizeInline(report.datePrefix, 10)).append(' ')
                }
                append(cleanTitle)
            }
            add("[$headerInner]")
            add(PLAIN_DIVIDER)
            add(NotificationTextSanitizer.sanitizeMultiline(report.summary, 360))
            add("\u2022 ${reportLabels.fieldStatus}${reportLabels.colonSeparator}${report.statusLabel}")
            report.profileName?.takeIf(String::isNotBlank)?.let {
                add("\u2022 ${reportLabels.fieldProfile}${reportLabels.colonSeparator}${NotificationTextSanitizer.sanitizeInline(it, 50)}")
            }
            report.timing?.let { t ->
                val range = NotificationReport.formatTimeRange(t, zoneId)
                val dur = NotificationReport.formatDuration(t.durationSecs, reportLabels)
                add("\u2022 ${reportLabels.fieldTime}${reportLabels.colonSeparator}$range ($dur)")
            }
            report.deviceBattery?.let { bat ->
                add("\u2022 ${reportLabels.fieldBattery}${reportLabels.colonSeparator}${NotificationReport.formatBattery(bat, reportLabels)}")
            }
        }
        sections += top.joinToString("\n")

        report.tasks?.let { ts ->
            val taskLines = buildList {
                add("[${reportLabels.sectionTasks}]")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    add("${renderProgressBar(permille)} (${ts.succeeded}/${ts.total})")
                }
                add("\u2022 ${NotificationReport.formatTaskCountLine(ts, reportLabels)}")
                if (!report.compact && ts.items.isNotEmpty()) {
                    ts.items.take(8).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " (${NotificationTextSanitizer.sanitizeInline(it, 60)})"
                        }.orEmpty()
                        add("  $mark ${NotificationTextSanitizer.sanitizeInline(item.name, 60)}$detail")
                    }
                    if (ts.items.size > 8) {
                        add("  ${reportLabels.formatMore(ts.items.size - 8)}")
                    }
                }
            }
            sections += taskLines.joinToString("\n")
        }

        report.fishingSummary?.let { fish ->
            val fishLines = buildList {
                add("[${reportLabels.sectionFishing}]")
                NotificationReport.formatFishingLines(fish, reportLabels, report.compact).forEach {
                    add("\u2022 $it")
                }
            }
            sections += fishLines.joinToString("\n")
        }

        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            sections += "[${reportLabels.sectionNotice}]\n${NotificationTextSanitizer.sanitizeMultiline(detail, 260)}"
        }

        if (!report.compact && report.status != NotificationReportStatus.PROGRESS && report.logTail.isNotEmpty()) {
            val logLines = buildList {
                add("[${reportLabels.sectionLogs}]")
                report.logTail.takeLast(6).forEach { line ->
                    val clean = NotificationTextSanitizer.sanitizeInline(line, 120)
                    if (clean.isNotBlank()) add(clean)
                }
            }
            if (logLines.size > 1) {
                sections += logLines.joinToString("\n")
            }
        }

        return NotificationTextSanitizer.safeTruncateChars(sections.joinToString("\n\n"), PLAIN_MAX_CHARS)
    }
}
