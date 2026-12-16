package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import java.util.Locale

/**
 * 方案与任务流查看/修改指令（`/方案`、`/任务流`、`/切换方案`、`/启用任务`、`/禁用任务`、`/移动任务`、`/单跑任务`）
 * 的双模态排版器（QQ/Discord/KOOK 稳定 Markdown + 等宽精排纯文本）。
 */
object QqBotFlowFormatter {

    private const val PLAIN_DIVIDER: String = "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
    private const val MAX_TASKS_DISPLAY: Int = 20

    fun formatProfilesReply(
        profiles: List<QqBotProfileItem>,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val md = buildString {
            append("## \uD83D\uDCC2 ").append(e(labels.profilesTitle)).append("\n\n")
            if (profiles.isEmpty()) {
                append("> ").append(e(labels.menuProfileEmpty))
            } else {
                profiles.forEach { p ->
                    val safeName = NotificationTextSanitizer.sanitizeInline(p.name, 48)
                    val icon = when {
                        p.isRunning -> "\uD83D\uDFE2"
                        p.isSelected -> "\uD83D\uDD35"
                        else -> "\u26AA"
                    }
                    val badges = buildList {
                        if (p.isRunning) add(labels.menuProfileRunningTag) else add(labels.menuProfileIdleTag)
                        if (p.isSelected) add(labels.profilesActiveTag)
                    }.joinToString(" ")
                    val taskCount = if (p.totalTaskCount > 0) {
                        " (${labels.formatProfilesTaskCount(p.enabledTaskCount, p.totalTaskCount)})"
                    } else {
                        ""
                    }
                    append("- ").append(icon).append(' ').append(p.oneBasedIndex).append(". **")
                        .append(e(safeName)).append("** `").append(e(badges)).append('`')
                        .append(e(taskCount)).append('\n')
                }
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.profilesTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            if (profiles.isEmpty()) {
                append(labels.menuProfileEmpty)
            } else {
                profiles.forEach { p ->
                    val safeName = NotificationTextSanitizer.sanitizeInline(p.name, 48)
                    val tag = if (p.isRunning) labels.menuProfileRunningTag else labels.menuProfileIdleTag
                    val activeMark = if (p.isSelected) "*" else " "
                    val taskCount = if (p.totalTaskCount > 0) {
                        " (${labels.formatProfilesTaskCount(p.enabledTaskCount, p.totalTaskCount)})"
                    } else {
                        ""
                    }
                    append(String.format(Locale.US, "%s%2d. ", activeMark, p.oneBasedIndex))
                        .append(safeName).append(' ').append(tag).append(taskCount).append('\n')
                }
            }
        }.trimEnd()

        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    fun formatFlowReply(
        flow: QqBotFlowSnapshot?,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        if (flow == null) {
            val md = "## \u26A0\uFE0F ${e(labels.ctrlStartBlockedTitle)}\n\n> ${e(labels.ctrlStartNoProfiles)}"
            val plain = "[${labels.ctrlStartBlockedTitle}]\n$PLAIN_DIVIDER\n${labels.ctrlStartNoProfiles}"
            return QqBotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
            )
        }

        val safeProfile = NotificationTextSanitizer.sanitizeInline(flow.profileName, 48)
        val title = labels.formatFlowTitle("#${flow.profileIndex} $safeProfile")
        val statusTag = if (flow.isRunning) labels.menuProfileRunningTag else labels.menuProfileIdleTag

        val md = buildString {
            append("## \uD83D\uDCCB ").append(e(title)).append("\n\n")
            append("> `").append(e(statusTag)).append("`")
            if (flow.isActive) {
                append(" \u00B7 `").append(e(labels.profilesActiveTag)).append('`')
            }
            append("\n\n***\n\n")
            if (flow.tasks.isEmpty()) {
                append("- ").append(e(labels.flowEmpty)).append('\n')
            } else {
                flow.tasks.take(MAX_TASKS_DISPLAY).forEach { task ->
                    val icon = if (task.enabled) "\u2705" else "\u2B1C"
                    val stateText = if (task.enabled) labels.flowTaskEnabled else labels.flowTaskDisabled
                    val safeName = NotificationTextSanitizer.sanitizeInline(task.displayName, 48)
                    val opt = task.optionSummary.takeIf(String::isNotBlank)?.let {
                        " \u00B7 `${NotificationTextSanitizer.sanitizeInline(it, 48).replace('`', '\'')}`"
                    }.orEmpty()
                    append("- ").append(icon).append(' ').append(task.oneBasedIndex).append(". **")
                        .append(e(safeName)).append("** `").append(e(stateText)).append('`').append(opt).append('\n')
                }
                if (flow.tasks.size > MAX_TASKS_DISPLAY) {
                    append("- ").append(e(labels.formatTaskMore(flow.tasks.size - MAX_TASKS_DISPLAY))).append('\n')
                }
            }
            append("\n> ").append(e(labels.flowHint))
        }.trimEnd()

        val plain = buildString {
            append('[').append(title).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            if (flow.tasks.isEmpty()) {
                append(labels.flowEmpty).append('\n')
            } else {
                flow.tasks.take(MAX_TASKS_DISPLAY).forEach { task ->
                    val mark = if (task.enabled) "[+]" else "[-]"
                    val safeName = NotificationTextSanitizer.sanitizeInline(task.displayName, 48)
                    val opt = task.optionSummary.takeIf(String::isNotBlank)?.let {
                        " (${NotificationTextSanitizer.sanitizeInline(it, 48)})"
                    }.orEmpty()
                    append(String.format(Locale.US, "%2d. %s ", task.oneBasedIndex, mark))
                        .append(safeName).append(opt).append('\n')
                }
                if (flow.tasks.size > MAX_TASKS_DISPLAY) {
                    append(labels.formatTaskMore(flow.tasks.size - MAX_TASKS_DISPLAY)).append('\n')
                }
            }
            append('\n').append(labels.flowHint)
        }.trimEnd()

        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    fun formatInvalidFlowArgReply(
        rawArg: String,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        val safeArg = NotificationTextSanitizer.sanitizeInline(rawArg.ifBlank { "-" }, 40)
        val body = labels.formatCtrlInvalidFlowArg(safeArg)
        val md = "## \u26A0\uFE0F ${e(labels.ctrlStartBlockedTitle)}\n\n> ${e(body)}"
        val plain = "[${labels.ctrlStartBlockedTitle}]\n$PLAIN_DIVIDER\n$body"
        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }
}
