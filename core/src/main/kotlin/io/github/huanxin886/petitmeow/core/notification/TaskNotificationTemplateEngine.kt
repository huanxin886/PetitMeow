package io.github.huanxin886.petitmeow.core.notification

import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

/** 模板引擎渲染输出文档：供全部 14 个渠道仅做轻量平台转义与长度预算裁剪。 */
data class RenderedNotificationDoc(
    val title: String,
    val plainBody: String,
    val markdownBody: String,
    val compactSummary: String,
    val brand: String,
    val event: TaskNotificationEvent,
)

/**
 * 通用可定制任务通知模板引擎（纯 Kotlin，单次扫描防二次展开）。
 *
 * - 默认品牌统一为 [DEFAULT_BRAND]（`PetitMeow`），可通过 `{brand}` 与模板配置自定义；
 * - 支持预设模板（`default` / `compact` / `detailed` / `custom`）；
 * - 采用单次线性扫描替换占位符，任何动态字段内携带的 `{title}`、`{logs}` 等字面量绝不会被二次展开。
 */
object TaskNotificationTemplateEngine {

    const val DEFAULT_BRAND: String = "PetitMeow"
    const val PLAIN_DIVIDER: String = "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
    private const val BAR_FILLED: Char = '\u2588'
    private const val BAR_EMPTY: Char = '\u2591'
    private const val BAR_WIDTH: Int = 10

    const val DEFAULT_TITLE_TEMPLATE: String = "[{brand}] {badge} [{date}] {title}"
    const val COMPACT_TITLE_TEMPLATE: String = "[{brand}] {badge} {title}"
    const val DETAILED_TITLE_TEMPLATE: String = "[{brand}] {badge} [{date} {time}] {profile} {title}"

    const val DEFAULT_BODY_TEMPLATE: String =
        "{summary}\n{duration}\n{queue}\n{timing_summary}\n{sections}\n{stop_reason}\n{error_code}"

    const val COMPACT_BODY_TEMPLATE: String =
        "{summary}\n{duration} {queue}\n{timing_summary}\n{error_code}"

    const val DETAILED_BODY_TEMPLATE: String =
        "{summary}\n" +
            "Profile: {profile}\n" +
            "Task: {task_name} ({domain})\n" +
            "Status: {status} [{severity}]\n" +
            "Duration: {duration}\n" +
            "{queue}\n" +
            "{timing_summary}\n" +
            "{sections}\n" +
            "{stop_reason}\n" +
            "{error_code}\n" +
            "{logs}"

    /** 支持的全部 19 个通用模板占位符清单（供设置页提示与帮助文档展示）。 */
    val SUPPORTED_PLACEHOLDERS: List<String> = listOf(
        "{brand}",
        "{badge}",
        "{date}",
        "{time}",
        "{profile}",
        "{task_name}",
        "{domain}",
        "{status}",
        "{severity}",
        "{title}",
        "{summary}",
        "{duration}",
        "{queue}",
        "{timing_summary}",
        "{battery}",
        "{sections}",
        "{error_code}",
        "{stop_reason}",
        "{logs}",
    )

    private val DATE_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd", Locale.US)
    private val TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm:ss", Locale.US)

    /**
     * 共享 10 格等宽进度条渲染（`0..1000` 千分比），供全渠道格式化器与 QQ Bot 统一复用。
     * 示例：`700 -> "[███████░░░] 70%"`。
     */
    fun renderProgressBar(permille: Int): String {
        val clamped = permille.coerceIn(0, 1_000)
        val pct = clamped / 10
        val filled = (pct / 10).coerceIn(0, BAR_WIDTH)
        val bar = buildString(BAR_WIDTH) {
            repeat(filled) { append(BAR_FILLED) }
            repeat(BAR_WIDTH - filled) { append(BAR_EMPTY) }
        }
        return "[$bar] $pct%"
    }

    /**
     * 单次线性扫描占位符展开：仅解析原始 [template] 中的 `{key}`，
     * 替换结果不再进入扫描循环，彻底杜绝二次展开与占位符注入。
     */
    fun expandSinglePass(
        template: String,
        values: Map<String, String>,
        valueTransform: (String) -> String = { it },
    ): String {
        if ('{' !in template || values.isEmpty()) return template
        val out = StringBuilder(template.length + 64)
        var i = 0
        val n = template.length
        while (i < n) {
            if (template[i] == '{') {
                val close = template.indexOf('}', i + 1)
                if (close > i) {
                    val token = template.substring(i, close + 1)
                    val replacement = values[token]
                    if (replacement != null) {
                        out.append(valueTransform(replacement))
                        i = close + 1
                        continue
                    }
                }
            }
            out.append(template[i])
            i++
        }
        return out.toString()
    }

    /** 将 [TaskNotificationEvent] 按指定 [config] 渲染为跨渠道统一文档。 */
    fun render(
        event: TaskNotificationEvent,
        config: NotificationTemplateConfig = NotificationTemplateConfig(),
        zoneId: ZoneId = ZoneId.systemDefault(),
        unitHour: String = "h",
        unitMinute: String = "m",
        unitSecond: String = "s",
    ): RenderedNotificationDoc {
        val effectiveBrand = config.effectiveBrand()
        val effectivePreset = if (event.compact && config.preset == NotificationTemplatePreset.DEFAULT) {
            NotificationTemplatePreset.COMPACT
        } else {
            config.preset
        }

        val values = buildPlaceholderMap(
            event = event,
            brand = effectiveBrand,
            zoneId = zoneId,
            unitHour = unitHour,
            unitMinute = unitMinute,
            unitSecond = unitSecond,
            markdownMode = false,
            compact = effectivePreset == NotificationTemplatePreset.COMPACT || event.compact,
        )
        val markdownValues = buildPlaceholderMap(
            event = event,
            brand = effectiveBrand,
            zoneId = zoneId,
            unitHour = unitHour,
            unitMinute = unitMinute,
            unitSecond = unitSecond,
            markdownMode = true,
            compact = effectivePreset == NotificationTemplatePreset.COMPACT || event.compact,
        )

        val (titleTpl, bodyTpl) = resolveTemplates(effectivePreset, config)
        val renderedTitle = normalizeHeaderWhitespace(expandSinglePass(titleTpl, values))
        val plainBody = collapseBlankLines(expandSinglePass(bodyTpl, values))
        val markdownBody = collapseBlankLines(expandSinglePass(bodyTpl, markdownValues))
        val compactSummary = buildCompactSummary(event, values)

        return RenderedNotificationDoc(
            title = renderedTitle,
            plainBody = plainBody,
            markdownBody = markdownBody,
            compactSummary = compactSummary,
            brand = effectiveBrand,
            event = event,
        )
    }

    fun formatDurationSecs(
        durationSecs: Long,
        unitHour: String = "h",
        unitMinute: String = "m",
        unitSecond: String = "s",
    ): String {
        val safe = durationSecs.coerceAtLeast(0L)
        val hours = safe / 3600L
        val minutes = (safe % 3600L) / 60L
        val seconds = safe % 60L
        return when {
            hours > 0L && minutes > 0L -> "$hours$unitHour$minutes$unitMinute"
            hours > 0L -> "$hours$unitHour"
            minutes > 0L && seconds > 0L -> "$minutes$unitMinute$seconds$unitSecond"
            minutes > 0L -> "$minutes$unitMinute"
            else -> "$seconds$unitSecond"
        }
    }

    private fun resolveTemplates(
        preset: NotificationTemplatePreset,
        config: NotificationTemplateConfig,
    ): Pair<String, String> = when (preset) {
        NotificationTemplatePreset.DEFAULT -> DEFAULT_TITLE_TEMPLATE to DEFAULT_BODY_TEMPLATE
        NotificationTemplatePreset.COMPACT -> COMPACT_TITLE_TEMPLATE to COMPACT_BODY_TEMPLATE
        NotificationTemplatePreset.DETAILED -> DETAILED_TITLE_TEMPLATE to DETAILED_BODY_TEMPLATE
        NotificationTemplatePreset.CUSTOM -> {
            val title = config.customTitleTemplate.trim().ifEmpty { DEFAULT_TITLE_TEMPLATE }
            val body = config.customBodyTemplate.trim().ifEmpty { DEFAULT_BODY_TEMPLATE }
            title to body
        }
    }

    private fun buildPlaceholderMap(
        event: TaskNotificationEvent,
        brand: String,
        zoneId: ZoneId,
        unitHour: String,
        unitMinute: String,
        unitSecond: String,
        markdownMode: Boolean,
        compact: Boolean,
    ): Map<String, String> {
        val instant = Instant.ofEpochMilli(event.timestampMs).atZone(zoneId)
        val dateText = instant.format(DATE_FMT)
        val timeText = instant.format(TIME_FMT)
        val durationText = event.timing?.let {
            formatDurationSecs(it.durationSecs, unitHour, unitMinute, unitSecond)
        }.orEmpty()
        val queueText = event.queue?.let { q ->
            val pctPart = if (q.total > 0) {
                val settled = (q.succeeded + q.failed + q.cancelled).coerceIn(0, q.total)
                val permille = (settled * 1_000L / q.total).toInt()
                "${renderProgressBar(permille)} "
            } else {
                ""
            }
            val counts = buildList {
                add("${q.succeeded}/${q.total}")
                if (q.failed > 0) add("failed=${q.failed}")
                if (q.cancelled > 0) add("cancelled=${q.cancelled}")
                q.currentTaskName?.takeIf(String::isNotBlank)?.let { add("current=$it") }
            }.joinToString(" · ")
            "$pctPart$counts".trim()
        }.orEmpty()
        val timingSummary = TimingBottleneckItem.formatSummary(event.timingBottlenecks, limit = 2)
            .ifBlank { event.timingSummaryOverride.orEmpty().trim() }
        val sectionsText = if (compact) {
            renderSectionsCompact(event.sections, markdownMode = markdownMode)
        } else if (markdownMode) {
            renderSectionsMarkdown(event.sections)
        } else {
            renderSectionsPlain(event.sections)
        }
        val logsText = if (compact || event.type == NotificationEventType.PROGRESS_TICK || event.logTail.isEmpty()) {
            ""
        } else if (markdownMode) {
            "```\n" + event.logTail.takeLast(12).joinToString("\n") { it.replace("```", "'''") } + "\n```"
        } else {
            event.logTail.takeLast(12).joinToString("\n")
        }
        val dyn: (String) -> String = if (markdownMode) ::escapeMarkdownDynamic else { it -> it }

        return mapOf(
            "{brand}" to dyn(brand),
            "{badge}" to event.type.badgeEmoji,
            "{date}" to dateText,
            "{time}" to timeText,
            "{profile}" to dyn(event.profileName.orEmpty()),
            "{task_name}" to dyn(event.taskRef?.displayName ?: event.taskRef?.taskId.orEmpty()),
            "{domain}" to dyn(event.taskRef?.domain.orEmpty()),
            "{status}" to dyn(event.statusLabel.ifBlank { event.type.wireName }),
            "{severity}" to event.severity.name.lowercase(Locale.ROOT),
            "{title}" to dyn(event.title),
            "{summary}" to dyn(event.summary),
            "{duration}" to durationText,
            "{queue}" to dyn(queueText),
            "{timing_summary}" to dyn(timingSummary),
            "{battery}" to dyn(event.batterySummary.orEmpty()),
            "{sections}" to sectionsText,
            "{error_code}" to dyn(event.errorCode.orEmpty()),
            "{stop_reason}" to dyn(event.stopReason.orEmpty()),
            "{logs}" to logsText,
        )
    }

    private fun renderSectionsPlain(sections: List<DomainSection>): String {
        if (sections.isEmpty()) return ""
        return sections.mapNotNull { section ->
            val prefix = if (section.icon.isNotBlank()) "${section.icon} " else ""
            when (section) {
                is DomainSection.KeyValues -> {
                    if (section.entries.isEmpty()) return@mapNotNull null
                    buildString {
                        append('[').append(prefix).append(section.title).appendLine(']')
                        for (entry in section.entries) {
                            append("\u2022 ").append(entry.key).append(": ").appendLine(entry.value)
                        }
                    }.trimEnd()
                }
                is DomainSection.ListBlock -> {
                    if (section.items.isEmpty()) return@mapNotNull null
                    buildString {
                        append('[').append(prefix).append(section.title).appendLine(']')
                        for (item in section.items) {
                            append("\u2022 ").appendLine(item)
                        }
                    }.trimEnd()
                }
                is DomainSection.Notice -> {
                    if (section.text.isBlank()) return@mapNotNull null
                    "[$prefix${section.title}]\n${section.text}"
                }
            }
        }.joinToString("\n\n")
    }

    private fun renderSectionsMarkdown(sections: List<DomainSection>): String {
        if (sections.isEmpty()) return ""
        return sections.mapNotNull { section ->
            val prefix = if (section.icon.isNotBlank()) "${section.icon} " else ""
            val safeTitle = escapeMarkdownDynamic(section.title)
            when (section) {
                is DomainSection.KeyValues -> {
                    if (section.entries.isEmpty()) return@mapNotNull null
                    buildString {
                        append("#### ").append(prefix).appendLine(safeTitle)
                        for (entry in section.entries) {
                            append("- **").append(escapeMarkdownDynamic(entry.key)).append("**: ")
                                .appendLine(escapeMarkdownDynamic(entry.value))
                        }
                    }.trimEnd()
                }
                is DomainSection.ListBlock -> {
                    if (section.items.isEmpty()) return@mapNotNull null
                    buildString {
                        append("#### ").append(prefix).appendLine(safeTitle)
                        for (item in section.items) {
                            append("- ").appendLine(escapeMarkdownDynamic(item))
                        }
                    }.trimEnd()
                }
                is DomainSection.Notice -> {
                    if (section.text.isBlank()) return@mapNotNull null
                    val escaped = escapeMarkdownDynamic(section.text).replace("\n", "\n> ")
                    "#### $prefix$safeTitle\n> $escaped"
                }
            }
        }.joinToString("\n\n")
    }

    private fun renderSectionsCompact(sections: List<DomainSection>, markdownMode: Boolean = false): String {
        if (sections.isEmpty()) return ""
        val dyn: (String) -> String = if (markdownMode) ::escapeMarkdownDynamic else { it -> it }
        return sections.mapNotNull { section ->
            when (section) {
                is DomainSection.KeyValues -> section.entries.take(3)
                    .joinToString(" · ") { "${dyn(it.key)}: ${dyn(it.value)}" }
                    .takeIf(String::isNotBlank)
                is DomainSection.ListBlock -> section.items.take(2)
                    .joinToString(" · ") { dyn(it) }
                    .takeIf(String::isNotBlank)
                is DomainSection.Notice -> section.text.lineSequence().firstOrNull()?.trim()
                    ?.takeIf(String::isNotBlank)?.let(dyn)
            }
        }.joinToString("\n")
    }

    /** 对 Markdown 正文中的动态字段做最小安全转义，避免任务名/鱼名/报错里的特殊字符破坏排版。 */
    internal fun escapeMarkdownDynamic(text: String): String {
        if (text.isEmpty()) return text
        val targets = "\\*_`[]<>"
        return buildString(text.length + 8) {
            for (ch in text) {
                if (ch in targets) append('\\')
                append(ch)
            }
        }
    }

    private fun buildCompactSummary(
        event: TaskNotificationEvent,
        values: Map<String, String>,
    ): String = buildList {
        val summary = values["{summary}"].orEmpty().trim()
        if (summary.isNotEmpty()) add(summary)
        val duration = values["{duration}"].orEmpty().trim()
        if (duration.isNotEmpty()) add(duration)
        val queue = values["{queue}"].orEmpty().trim()
        if (queue.isNotEmpty()) add(queue)
        val timing = values["{timing_summary}"].orEmpty().trim()
        if (timing.isNotEmpty()) add(timing)
        if (isEmpty() && event.title.isNotBlank()) add(event.title)
    }.joinToString(" · ")

    private fun normalizeHeaderWhitespace(raw: String): String =
        raw.replace('\r', ' ')
            .replace('\n', ' ')
            .replace(Regex("[ \\t]{2,}"), " ")
            .trim()

    internal fun collapseBlankLines(raw: String): String {
        val lines = raw.replace("\r\n", "\n").replace('\r', '\n').split('\n')
        val out = ArrayList<String>(lines.size)
        var prevBlank = false
        for (line in lines) {
            val trimmed = line.trimEnd()
            if (trimmed.isBlank()) {
                if (out.isNotEmpty() && !prevBlank) {
                    out.add("")
                }
                prevBlank = true
            } else {
                out.add(trimmed)
                prevBlank = false
            }
        }
        while (out.isNotEmpty() && out.last().isEmpty()) {
            out.removeAt(out.lastIndex)
        }
        return out.joinToString("\n")
    }
}
