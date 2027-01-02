package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportSeverity
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.notification.ReportLabels
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject

/**
 * JSON 卡片类渠道格式化器（Discord Bot DM、Discord Webhook、KOOK CardMessage / KMarkdown）。
 *
 * 从 [NotificationChannelFormatters] 按职责拆出，保持单文件结构紧凑：
 * - Discord 严守 `title <= 256`、`description <= 4096`、`fields <= 25`（每项 `<= 1024`）、
 *   全 Embed 总和 `<= 5500`（官方硬限 6000），显式禁用 `allowed_mentions`；
 * - KOOK 优先输出 `type = 10` CardMessage（`modules <= 50`、`<= 7500` 字），超限时自动回落 `type = 9` KMarkdown。
 */
object NotificationCardFormatters {

    private const val DISCORD_TITLE_MAX = 256
    private const val DISCORD_DESC_MAX = 4_096
    private const val DISCORD_FIELD_NAME_MAX = 256
    private const val DISCORD_FIELD_VALUE_MAX = 1_024
    private const val DISCORD_FOOTER_MAX = 2_048
    private const val DISCORD_TOTAL_BUDGET = 5_500
    private const val KOOK_CARD_MAX_CHARS = 7_500
    private const val KOOK_SECTION_MAX_CHARS = 3_500
    private const val KOOK_KMD_MAX_CHARS = 8_000
    private const val KOOK_MAX_MODULES = 50
    private const val MAX_TASK_ITEMS = 12
    private const val TRUNCATED_LINE = "[...]"

    private val SHORT_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm", Locale.US)

    fun formatDiscordEmbedJson(
        report: NotificationReport,
        attachmentFileName: String? = null,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String {
        val e = NotificationTextSanitizer::escapeDiscordMarkdown
        val labels = report.labels

        val rawTitle = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${report.displayHeadline()}"
        val title = NotificationTextSanitizer.safeTruncateChars(
            rawTitle,
            DISCORD_TITLE_MAX,
        )
        val footerText = NotificationTextSanitizer.safeTruncateChars(
            "${report.effectiveBrand()} \u00B7 ${NotificationTextSanitizer.sanitizeInline(report.statusLabel, 60)}",
            DISCORD_FOOTER_MAX,
        )

        val baseDesc = if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            e(NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, DISCORD_DESC_MAX))
        } else {
            buildString {
                append(e(NotificationTextSanitizer.sanitizeMultiline(report.summary, 600)))
                report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                    append("\n\n**").append(e(labels.fieldTimingBottlenecks)).append(e(labels.colonSeparator)).append("**`")
                    append(NotificationTextSanitizer.sanitizeCodeFenceContent(NotificationTextSanitizer.sanitizeInline(perf, 180)))
                    append('`')
                }
                report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
                    append("\n\n**").append(e(labels.sectionNotice)).append(e(labels.colonSeparator)).append("**")
                    append(e(NotificationTextSanitizer.sanitizeMultiline(detail, 400)))
                }
            }
        }
        val maxDescBudget = minOf(
            DISCORD_DESC_MAX,
            (DISCORD_TOTAL_BUDGET - title.length - footerText.length).coerceAtLeast(128),
        )
        val description = NotificationTextSanitizer.safeTruncateChars(baseDesc, maxDescBudget)

        var remainingBudget = (DISCORD_TOTAL_BUDGET - title.length - description.length - footerText.length)
            .coerceAtLeast(0)

        data class EmbedField(val name: String, val value: String, val inline: Boolean)
        val fields = mutableListOf<EmbedField>()

        fun tryAddField(rawName: String, rawValue: String, inline: Boolean = false) {
            if (fields.size >= 25 || rawValue.isBlank()) return
            val name = NotificationTextSanitizer.safeTruncateChars(rawName, DISCORD_FIELD_NAME_MAX)
            val maxVal = minOf(DISCORD_FIELD_VALUE_MAX, remainingBudget - name.length)
            if (maxVal < 16) return
            val value = NotificationTextSanitizer.safeTruncateChars(rawValue, maxVal)
            fields += EmbedField(name = name, value = value, inline = inline)
            remainingBudget = (remainingBudget - name.length - value.length).coerceAtLeast(0)
        }

        tryAddField(labels.fieldStatus, e(report.statusLabel), inline = true)
        report.timing?.let { t ->
            tryAddField(
                labels.fieldDuration,
                e(NotificationReport.formatDuration(t.durationSecs, labels)),
                inline = true,
            )
            tryAddField(
                labels.fieldTime,
                "`${NotificationReport.formatTimeRange(t, zoneId)}`",
                inline = true,
            )
        }
        report.deviceBattery?.let { bat ->
            tryAddField(
                labels.fieldBattery,
                e(NotificationReport.formatBattery(bat, labels)),
                inline = true,
            )
        }

        report.tasks?.let { ts ->
            val taskText = buildString {
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    append('`').append(NotificationReport.renderProgressBar(permille)).append("` **")
                        .append(ts.succeeded).append('/').append(ts.total).append("**\n")
                }
                append("**").append(e(NotificationReport.formatTaskCountLine(ts, labels))).append("**")
                if (!report.compact && ts.items.isNotEmpty()) {
                    ts.items.take(MAX_TASK_ITEMS).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        append('\n').append(mark).append(' ').append(e(NotificationTextSanitizer.sanitizeInline(item.name, 70)))
                        item.detail?.takeIf(String::isNotBlank)?.let {
                            val safeDetail = NotificationTextSanitizer.sanitizeCodeFenceContent(
                                NotificationTextSanitizer.sanitizeInline(it, 80),
                            )
                            append(" (`").append(safeDetail).append("`)")
                        }
                    }
                    if (ts.items.size > MAX_TASK_ITEMS) {
                        append('\n').append(e(labels.formatMore(ts.items.size - MAX_TASK_ITEMS)))
                    }
                }
            }
            tryAddField(labels.sectionTasks, taskText, inline = false)
        }

        report.fishingSummary?.let { fish ->
            val fishText = NotificationReport.formatFishingLines(fish, labels, report.compact)
                .joinToString("\n") { "\u2022 ${e(it)}" }
            tryAddField("\uD83C\uDFA3 ${labels.sectionFishing}", fishText, inline = false)
        }

        if (report.domainSections.isNotEmpty()) {
            NotificationReport.formatDomainSectionLines(report.domainSections, labels, report.compact)
                .forEachIndexed { idx, block ->
                    val section = report.domainSections.getOrNull(idx)
                    val titleText = section?.title?.takeIf(String::isNotBlank) ?: labels.sectionOverview
                    tryAddField(titleText, e(block), inline = false)
                }
        }

        val logs = NotificationChannelFormatters.effectiveLogTail(report)
        if (logs.isNotEmpty() && fields.size < 25) {
            val fieldName = NotificationTextSanitizer.safeTruncateChars(labels.sectionLogs, DISCORD_FIELD_NAME_MAX)
            val maxFieldVal = minOf(DISCORD_FIELD_VALUE_MAX, remainingBudget - fieldName.length)
            val fenceOverhead = 8
            if (maxFieldVal > fenceOverhead + TRUNCATED_LINE.length + 16) {
                val fitted = NotificationChannelFormatters.fitLogTailLines(
                    logs = logs,
                    budget = maxFieldVal - fenceOverhead,
                    transform = {
                        NotificationTextSanitizer.sanitizeCodeFenceContent(
                            NotificationTextSanitizer.sanitizeInline(it, 180),
                        )
                    },
                    measure = String::length,
                )
                if (fitted.isNotEmpty()) {
                    fields += EmbedField(name = fieldName, value = "```\n$fitted\n```", inline = false)
                }
            }
        }

        val embed = buildJsonObject {
            put("title", title)
            put("description", description)
            put("color", discordColor(report.severity))
            if (fields.isNotEmpty()) {
                putJsonArray("fields") {
                    for (f in fields) {
                        addJsonObject {
                            put("name", f.name)
                            put("value", f.value)
                            put("inline", f.inline)
                        }
                    }
                }
            }
            putJsonObject("footer") { put("text", footerText) }
            put("timestamp", Instant.ofEpochMilli(report.timestampMs).toString())
            attachmentFileName?.takeIf(String::isNotBlank)?.let { fileName ->
                putJsonObject("image") { put("url", "attachment://$fileName") }
            }
        }

        return buildJsonObject {
            putJsonObject("allowed_mentions") {
                put("parse", JsonArray(emptyList()))
            }
            put("embeds", buildJsonArray { add(embed) })
        }.toString()
    }

    fun formatKook(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): NotificationChannelFormatters.KookPayload {
        val cardJson = buildKookCardJson(report, zoneId)
        return if (cardJson.length <= KOOK_CARD_MAX_CHARS) {
            NotificationChannelFormatters.KookPayload(type = 10, content = cardJson)
        } else {
            NotificationChannelFormatters.KookPayload(type = 9, content = formatKookKMarkdown(report, zoneId))
        }
    }

    fun formatKookKMarkdown(
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String = NotificationChannelFormatters.buildMarkdownSections(
        report = report,
        zoneId = zoneId,
        includePrefix = true,
        escape = NotificationTextSanitizer::escapeKMarkdown,
        lineBreak = "\n",
        maxSize = KOOK_KMD_MAX_CHARS,
        measure = String::length,
        truncate = { text, limit -> NotificationTextSanitizer.safeTruncateChars(text, limit) },
    )

    private fun buildKookCardJson(report: NotificationReport, zoneId: ZoneId): String {
        val e = NotificationTextSanitizer::escapeKMarkdown
        val labels = report.labels
        val modules = mutableListOf<JsonObject>()

        fun addModule(obj: JsonObject) {
            if (modules.size < KOOK_MAX_MODULES - 1) modules += obj
        }

        val rawHeader = report.customRenderedTitle?.takeIf(String::isNotBlank)
            ?: "${report.effectiveBrandPrefix()} ${report.displayHeadline()}"
        val headerText = NotificationTextSanitizer.safeTruncateChars(
            rawHeader,
            100,
        )
        addModule(
            buildJsonObject {
                put("type", "header")
                putJsonObject("text") {
                    put("type", "plain-text")
                    put("content", headerText)
                }
            },
        )

        val overviewLines = if (!report.customRenderedTitle.isNullOrBlank() && report.customRenderedPlainBody != null) {
            listOf(e(NotificationTextSanitizer.sanitizeMultiline(report.customRenderedPlainBody, KOOK_SECTION_MAX_CHARS)))
        } else {
            buildList {
                add(e(NotificationTextSanitizer.sanitizeMultiline(report.summary, 500)))
                add("**${e(labels.fieldStatus)}**${e(labels.colonSeparator)}${e(report.statusLabel)}")
                report.timing?.let { t ->
                    val range = NotificationReport.formatTimeRange(t, zoneId)
                    val dur = NotificationReport.formatDuration(t.durationSecs, labels)
                    add("**${e(labels.fieldTime)}**${e(labels.colonSeparator)}`$range` (${e(dur)})")
                }
                report.deviceBattery?.let { bat ->
                    val batText = NotificationTextSanitizer.sanitizeInlineCodeContent(
                        NotificationReport.formatBattery(bat, labels),
                    )
                    add("**${e(labels.fieldBattery)}**${e(labels.colonSeparator)}`$batText`")
                }
                report.timingSummary?.takeIf(String::isNotBlank)?.let { perf ->
                    add("**${e(labels.fieldTimingBottlenecks)}**${e(labels.colonSeparator)}`${NotificationTextSanitizer.sanitizeCodeFenceContent(NotificationTextSanitizer.sanitizeInline(perf, 180))}`")
                }
            }
        }
        addModule(kookKmdSection(overviewLines.joinToString("\n")))

        report.tasks?.let { ts ->
            addModule(buildJsonObject { put("type", "divider") })
            val lines = buildList {
                add("**${e(labels.sectionTasks)}**  ${e(NotificationReport.formatTaskCountLine(ts, labels))}")
                if (ts.total > 0) {
                    val settled = (ts.succeeded + ts.failed + ts.cancelled).coerceIn(0, ts.total)
                    val permille = (settled * 1_000L / ts.total).toInt()
                    add("`${NotificationReport.renderProgressBar(permille)}` (${ts.succeeded}/${ts.total})")
                }
                if (!report.compact) {
                    ts.items.take(MAX_TASK_ITEMS).forEach { item ->
                        val mark = if (item.success) "\u2713" else "\u2717"
                        val detail = item.detail?.takeIf(String::isNotBlank)?.let {
                            " (${e(NotificationTextSanitizer.sanitizeInline(it, 80))})"
                        }.orEmpty()
                        add("$mark ${e(NotificationTextSanitizer.sanitizeInline(item.name, 70))}$detail")
                    }
                    if (ts.items.size > MAX_TASK_ITEMS) {
                        add(e(labels.formatMore(ts.items.size - MAX_TASK_ITEMS)))
                    }
                }
            }
            addModule(kookKmdSection(lines.joinToString("\n")))
        }

        report.fishingSummary?.let { fish ->
            addModule(buildJsonObject { put("type", "divider") })
            val lines = buildList {
                add("**\uD83C\uDFA3 ${e(labels.sectionFishing)}**")
                NotificationReport.formatFishingLines(fish, labels, report.compact)
                    .forEach { add("\u2022 ${e(it)}") }
            }
            addModule(kookKmdSection(lines.joinToString("\n")))
        }

        if (report.domainSections.isNotEmpty()) {
            NotificationReport.formatDomainSectionLines(report.domainSections, labels, report.compact)
                .forEach { block ->
                    addModule(buildJsonObject { put("type", "divider") })
                    addModule(kookKmdSection(e(block)))
                }
        }

        report.alertDetail?.takeIf(String::isNotBlank)?.let { detail ->
            addModule(buildJsonObject { put("type", "divider") })
            addModule(
                kookKmdSection(
                    "**${e(labels.sectionNotice)}**\n${e(NotificationTextSanitizer.sanitizeMultiline(detail, 400))}",
                ),
            )
        }

        val logs = NotificationChannelFormatters.effectiveLogTail(report)
        if (logs.isNotEmpty() && modules.size < KOOK_MAX_MODULES - 2) {
            val baseJsonLen = buildKookCardEnvelope(report.severity, modules, report, zoneId).length
            val available = minOf(KOOK_SECTION_MAX_CHARS, KOOK_CARD_MAX_CHARS - baseJsonLen - 256)
            val header = "**${e(labels.sectionLogs)}**\n```\n"
            val footer = "\n```"
            if (available > header.length + footer.length + TRUNCATED_LINE.length + 20) {
                val fitted = NotificationChannelFormatters.fitLogTailLines(
                    logs = logs,
                    budget = available - header.length - footer.length,
                    transform = {
                        NotificationTextSanitizer.sanitizeCodeFenceContent(
                            NotificationTextSanitizer.sanitizeInline(it, 160),
                        )
                    },
                    measure = String::length,
                )
                if (fitted.isNotEmpty()) {
                    addModule(buildJsonObject { put("type", "divider") })
                    addModule(kookKmdSection("$header$fitted$footer"))
                }
            }
        }

        return buildKookCardEnvelope(report.severity, modules, report, zoneId)
    }

    private fun buildKookCardEnvelope(
        severity: NotificationReportSeverity,
        baseModules: List<JsonObject>,
        report: NotificationReport,
        zoneId: ZoneId,
    ): String {
        val timeText = Instant.ofEpochMilli(report.timestampMs).atZone(zoneId).format(SHORT_TIME_FMT)
        val contextModule = buildJsonObject {
            put("type", "context")
            putJsonArray("elements") {
                addJsonObject {
                    put("type", "plain-text")
                    put("content", "${report.effectiveBrand()} \u00B7 ${report.statusLabel} \u00B7 $timeText")
                }
            }
        }
        val allModules = (baseModules + contextModule).take(KOOK_MAX_MODULES)
        val card = buildJsonObject {
            put("type", "card")
            put("theme", kookTheme(severity))
            put("size", "lg")
            put("modules", JsonArray(allModules))
        }
        return JsonArray(listOf(card)).toString()
    }

    private fun kookKmdSection(text: String): JsonObject = buildJsonObject {
        put("type", "section")
        putJsonObject("text") {
            put("type", "kmarkdown")
            put("content", NotificationTextSanitizer.safeTruncateChars(text, KOOK_SECTION_MAX_CHARS))
        }
    }

    private fun discordColor(severity: NotificationReportSeverity): Int = when (severity) {
        NotificationReportSeverity.SUCCESS -> 0x22C55E
        NotificationReportSeverity.INFO -> 0x3B82F6
        NotificationReportSeverity.WARNING -> 0xF59E0B
        NotificationReportSeverity.ERROR -> 0xEF4444
    }

    private fun kookTheme(severity: NotificationReportSeverity): String = when (severity) {
        NotificationReportSeverity.SUCCESS -> "success"
        NotificationReportSeverity.INFO -> "info"
        NotificationReportSeverity.WARNING -> "warning"
        NotificationReportSeverity.ERROR -> "danger"
    }

    internal fun formatDomainSectionTelegramHtml(
        section: DomainSection,
        labels: ReportLabels,
        compact: Boolean,
    ): String? = formatDomainSection(
        section = section,
        labels = labels,
        compact = compact,
        escape = NotificationTextSanitizer::escapeTelegramHtml,
        lineBreak = "\n",
        header = { "<b>$it</b>" },
        kvLine = { k, sep, v -> "\u2022 <b>$k</b>$sep$v" },
        listLine = { "\u2022 $it" },
        noticeLine = { "<i>$it</i>" },
    )

    internal fun formatDomainSectionMarkdown(
        section: DomainSection,
        labels: ReportLabels,
        compact: Boolean,
        escape: (String) -> String,
        lineBreak: String,
    ): String? = formatDomainSection(
        section = section,
        labels = labels,
        compact = compact,
        escape = escape,
        lineBreak = lineBreak,
        header = { "#### $it" },
        kvLine = { k, sep, v -> "- **$k**$sep$v" },
        listLine = { "- $it" },
        noticeLine = { it },
    )

    private fun formatDomainSection(
        section: DomainSection,
        labels: ReportLabels,
        compact: Boolean,
        escape: (String) -> String,
        lineBreak: String,
        header: (String) -> String,
        kvLine: (String, String, String) -> String,
        listLine: (String) -> String,
        noticeLine: (String) -> String,
    ): String? {
        val title = escape(NotificationTextSanitizer.sanitizeInline(section.title, 80))
        val iconPrefix = if (section.icon.isNotBlank()) "${section.icon} " else ""
        return when (section) {
            is DomainSection.KeyValues -> section.entries.take(if (compact) 4 else 12).takeIf { it.isNotEmpty() }?.let { rows ->
                (listOf(header("$iconPrefix$title")) + rows.map { entry ->
                    kvLine(
                        escape(NotificationTextSanitizer.sanitizeInline(entry.key, 48)),
                        escape(labels.colonSeparator),
                        escape(NotificationTextSanitizer.sanitizeInline(entry.value, 160)),
                    )
                }).joinToString(lineBreak)
            }
            is DomainSection.ListBlock -> section.items.take(if (compact) 3 else 12).takeIf { it.isNotEmpty() }?.let { rows ->
                (listOf(header("$iconPrefix$title")) + rows.map { item ->
                    listLine(escape(NotificationTextSanitizer.sanitizeMultiline(item, 240)).replace("\n", lineBreak))
                }).joinToString(lineBreak)
            }
            is DomainSection.Notice -> section.text.takeIf(String::isNotBlank)?.let { text ->
                "${header("$iconPrefix$title")}$lineBreak${noticeLine(escape(NotificationTextSanitizer.sanitizeMultiline(text, 300)).replace("\n", lineBreak))}"
            }
        }
    }
}
