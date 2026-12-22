package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import java.time.ZoneId
import java.util.Locale

/**
 * `/信息`、`/状态`、`/菜单`、启停、权限拒绝与指令帮助的跨平台双模态排版器（Markdown + 精排纯文本降级）。
 */
object BotCommandFormatter {

    const val MENU_MAX_PROFILE_BUTTONS: Int = 3
    private const val PLAIN_DIVIDER: String = BotMarkdownEscaper.PLAIN_DIVIDER

    /** 格式化 `/信息` 回复卡片（严格脱敏，非绑定者绝不暴露运行概览）。 */
    fun formatInfoReply(
        info: BotInfoSnapshot,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val openId = NotificationTextSanitizer.sanitizeInline(info.senderOpenId, 96).replace('`', '\'')
        val version = NotificationTextSanitizer.sanitizeInline(info.appVersion, 48)
        val bindingIcon = when (info.bindingState) {
            BotInfoSnapshot.BindingState.BOUND_MATCHED -> "\u2705"
            BotInfoSnapshot.BindingState.NOT_CONFIGURED -> "\u2139\uFE0F"
            BotInfoSnapshot.BindingState.UNAUTHORIZED -> "\u26A0\uFE0F"
        }
        val bindingText = when (info.bindingState) {
            BotInfoSnapshot.BindingState.BOUND_MATCHED -> labels.infoBindingMatched
            BotInfoSnapshot.BindingState.NOT_CONFIGURED -> labels.infoBindingNotConfigured
            BotInfoSnapshot.BindingState.UNAUTHORIZED -> labels.infoBindingUnauthorized
        }
        val gatewayBadge = if (info.gatewayOnline) "\uD83D\uDFE2 ${labels.infoGatewayOnline}" else "\u26AA ${labels.infoGatewayOffline}"
        val overviewText = info.authorizedPhaseSummary?.let { phase ->
            when (phase) {
                SessionLifecyclePhase.PREPARING,
                SessionLifecyclePhase.RUNNING,
                SessionLifecyclePhase.STOPPING,
                -> labels.infoOverviewRunningHint
                else -> labels.infoOverviewIdleHint
            }
        }

        val md = buildString {
            append("## \uD83E\uDD16 ").append(e(labels.infoTitle)).append("\n\n")
            append("> ").append(e(labels.infoSubtitle)).append("\n\n")
            append("***\n\n")
            append("- **").append(e(labels.infoFieldOpenId)).append("**").append(e(labels.colonSep)).append('`').append(openId).append("`\n")
            append("- **").append(e(labels.infoFieldBinding)).append("**").append(e(labels.colonSep)).append(bindingIcon).append(' ').append(e(bindingText)).append('\n')
            append("- **").append(e(labels.infoFieldVersion)).append("**").append(e(labels.colonSep)).append("`v").append(version).append("`\n")
            append("- **").append(e(labels.infoFieldGateway)).append("**").append(e(labels.colonSep)).append(e(gatewayBadge)).append('\n')
            if (overviewText != null) {
                append("- **").append(e(labels.infoFieldOverview)).append("**").append(e(labels.colonSep)).append(e(overviewText)).append('\n')
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.infoTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append("\u2022 ").append(labels.infoFieldOpenId).append(labels.colonSep).append(openId).append('\n')
            append("\u2022 ").append(labels.infoFieldBinding).append(labels.colonSep).append(bindingIcon).append(' ').append(bindingText).append('\n')
            append("\u2022 ").append(labels.infoFieldVersion).append(labels.colonSep).append('v').append(version).append('\n')
            append("\u2022 ").append(labels.infoFieldGateway).append(labels.colonSep).append(gatewayBadge).append('\n')
            if (overviewText != null) {
                append("\u2022 ").append(labels.infoFieldOverview).append(labels.colonSep).append(overviewText).append('\n')
            }
        }.trimEnd()

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化权限拒绝与未绑定引导卡片（严禁泄露任何配置列表、运行状态或渔获数据）。 */
    fun formatAccessDeniedReply(
        notConfigured: Boolean,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val reason = if (notConfigured) labels.deniedNotConfigured else labels.deniedUnauthorized
        val md = buildString {
            append("## \uD83D\uDD12 ").append(e(labels.deniedTitle)).append("\n\n")
            append("> ").append(e(reason))
            if (notConfigured && labels.deniedUnboundGuide.isNotBlank()) {
                append("\n\n***\n\n")
                append("### \uD83D\uDCD6 ").append(e(labels.deniedUnboundSectionHelp)).append('\n')
                labels.deniedUnboundGuide.lineSequence().forEach { line ->
                    val trimmed = line.trim()
                    if (trimmed.isNotEmpty()) {
                        append("- ").append(e(trimmed)).append('\n')
                    }
                }
            }
        }.trimEnd()
        val plain = buildString {
            append('[').append(labels.deniedTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append(reason)
            if (notConfigured && labels.deniedUnboundGuide.isNotBlank()) {
                append("\n\n[").append(labels.deniedUnboundSectionHelp).append("]\n")
                append(labels.deniedUnboundGuide)
            }
        }.trimEnd()
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/菜单` 交互控制台卡片（指令清单 + 1-based 方案状态列表，Markdown + 等宽纯文本双模态）。 */
    fun formatMenuReply(
        profiles: List<BotProfileItem>,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val cmds = listOf(
            labels.menuCmdMenu,
            labels.menuCmdStatus,
            labels.menuCmdProfiles,
            labels.menuCmdFlow,
            labels.menuCmdSwitch,
            labels.menuCmdToggle,
            labels.menuCmdMove,
            labels.menuCmdStart,
            labels.menuCmdRunSingle,
            labels.menuCmdStop,
            labels.menuCmdFishingProgress,
            labels.menuCmdFishingSummary,
            labels.helpCmdInfo,
        )

        val md = buildString {
            append("## \uD83C\uDFAE ").append(e(labels.menuTitle)).append("\n\n")
            append("> ").append(e(labels.menuSubtitle)).append("\n\n")
            append("***\n\n")
            append("### \uD83D\uDCE1 ").append(e(labels.menuSectionCommands)).append('\n')
            cmds.forEach { cmd ->
                append("- ").append(e(cmd)).append('\n')
            }
            append("\n### \uD83D\uDCC2 ").append(e(labels.menuSectionProfiles)).append('\n')
            if (profiles.isEmpty()) {
                append("- ").append(e(labels.menuProfileEmpty)).append('\n')
            } else {
                profiles.forEach { p ->
                    val safeName = NotificationTextSanitizer.sanitizeInline(p.name, 48)
                    val icon = if (p.isRunning) "\uD83D\uDFE2" else "\u26AA"
                    val tag = if (p.isRunning) labels.menuProfileRunningTag else labels.menuProfileIdleTag
                    append("- ").append(icon).append(' ').append(p.oneBasedIndex).append(". **")
                        .append(e(safeName)).append("** `").append(tag).append("`\n")
                }
                if (profiles.size > MENU_MAX_PROFILE_BUTTONS) {
                    append("\n> ").append(e(labels.menuMoreProfilesHint)).append('\n')
                }
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.menuTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append(labels.menuSubtitle).append("\n\n")
            append('[').append(labels.menuSectionCommands).append("]\n")
            cmds.forEach { cmd ->
                append("\u2022 ").append(cmd).append('\n')
            }
            append('\n').append('[').append(labels.menuSectionProfiles).append("]\n")
            if (profiles.isEmpty()) {
                append("\u2022 ").append(labels.menuProfileEmpty).append('\n')
            } else {
                profiles.forEach { p ->
                    val safeName = NotificationTextSanitizer.sanitizeInline(p.name, 48)
                    val tag = if (p.isRunning) labels.menuProfileRunningTag else labels.menuProfileIdleTag
                    append(String.format(Locale.US, "%2d. ", p.oneBasedIndex))
                        .append(safeName).append(' ').append(tag).append('\n')
                }
                if (profiles.size > MENU_MAX_PROFILE_BUTTONS) {
                    append("\u2022 ").append(labels.menuMoreProfilesHint).append('\n')
                }
            }
        }.trimEnd()

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/开始自动流` 及任务流修改执行结果卡片。 */
    fun formatStartResultReply(
        result: BotControlResult,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val (icon, title, body) = when (result) {
            is BotControlResult.Started -> {
                val safeName = NotificationTextSanitizer.sanitizeInline(result.profileName, 56)
                val label = if (result.oneBasedIndex != null) "#${result.oneBasedIndex} $safeName" else safeName
                Triple("\u25B6\uFE0F", labels.ctrlStartTitle, labels.formatCtrlStartStarted(label))
            }

            is BotControlResult.SingleTaskStarted -> {
                val safeProfile = NotificationTextSanitizer.sanitizeInline(result.profileName, 40)
                val safeTask = NotificationTextSanitizer.sanitizeInline(result.taskName, 48)
                Triple(
                    "\u25B6\uFE0F",
                    labels.ctrlStartTitle,
                    labels.formatCtrlSingleStarted(safeProfile, result.oneBasedTaskIndex, safeTask),
                )
            }

            is BotControlResult.AlreadyRunning -> {
                val runningName = result.runningProfileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
                Triple("\u26A0\uFE0F", labels.ctrlStartBlockedTitle, labels.formatCtrlStartAlreadyRunning(runningName))
            }

            is BotControlResult.BusyCannotModify -> {
                val runningName = result.runningProfileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
                Triple("\u26A0\uFE0F", labels.ctrlStartBlockedTitle, labels.formatCtrlBusyCannotModify(runningName))
            }

            is BotControlResult.InvalidIndex -> Triple(
                "\u26A0\uFE0F",
                labels.ctrlStartBlockedTitle,
                labels.formatCtrlStartInvalidIndex(result.requestedIndex, result.totalProfiles),
            )

            is BotControlResult.InvalidTaskIndex -> Triple(
                "\u26A0\uFE0F",
                labels.ctrlStartBlockedTitle,
                labels.formatCtrlInvalidTaskIndex(result.requestedIndex, result.totalTasks),
            )

            BotControlResult.NoProfiles -> Triple(
                "\u26A0\uFE0F",
                labels.ctrlStartBlockedTitle,
                labels.ctrlStartNoProfiles,
            )

            is BotControlResult.NoTasks -> Triple(
                "\u26A0\uFE0F",
                labels.ctrlStartBlockedTitle,
                labels.formatCtrlNoTasksInProfile(NotificationTextSanitizer.sanitizeInline(result.profileName, 48)),
            )

            is BotControlResult.ProfileSwitched -> Triple(
                "\u2705",
                labels.ctrlFlowUpdatedTitle,
                labels.formatCtrlSwitchOk(
                    result.oneBasedIndex,
                    NotificationTextSanitizer.sanitizeInline(result.profileName, 48),
                ),
            )

            is BotControlResult.TaskToggled -> Triple(
                "\u2705",
                labels.ctrlFlowUpdatedTitle,
                labels.formatCtrlTaskToggled(
                    NotificationTextSanitizer.sanitizeInline(result.profileName, 40),
                    result.oneBasedTaskIndex,
                    NotificationTextSanitizer.sanitizeInline(result.taskName, 48),
                    result.enabled,
                ),
            )

            is BotControlResult.TaskMoved -> Triple(
                "\u2705",
                labels.ctrlFlowUpdatedTitle,
                labels.formatCtrlTaskMoved(
                    NotificationTextSanitizer.sanitizeInline(result.profileName, 40),
                    NotificationTextSanitizer.sanitizeInline(result.taskName, 48),
                    result.fromIndex,
                    result.toIndex,
                ),
            )

            is BotControlResult.Rejected -> Triple(
                "\u274C",
                labels.ctrlStartBlockedTitle,
                labels.formatCtrlStartRejected(NotificationTextSanitizer.sanitizeInline(result.reason, 220)),
            )

            is BotControlResult.Stopped,
            BotControlResult.NotRunning,
            -> Triple("\u2139\uFE0F", labels.ctrlStartBlockedTitle, labels.ctrlStopIdleBody)
        }

        val md = "## $icon ${e(title)}\n\n> ${e(body)}"
        val plain = "[$title]\n$PLAIN_DIVIDER\n$body"
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/开始自动流` 非法参数提示卡片。 */
    fun formatInvalidStartArgReply(
        rawArg: String,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val safeArg = NotificationTextSanitizer.sanitizeInline(rawArg, 32)
        val body = labels.formatCtrlStartInvalidArg(safeArg)
        val md = "## \u26A0\uFE0F ${e(labels.ctrlStartBlockedTitle)}\n\n> ${e(body)}"
        val plain = "[${labels.ctrlStartBlockedTitle}]\n$PLAIN_DIVIDER\n$body"
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/停止自动流` 执行结果卡片。 */
    fun formatStopResultReply(
        result: BotControlResult,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val md: String
        val plain: String
        when (result) {
            is BotControlResult.Stopped -> {
                val safeName = NotificationTextSanitizer.sanitizeInline(
                    result.profileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile,
                    56,
                )
                val body = labels.formatCtrlStopSent(safeName)
                val phase = result.phaseSummary?.takeIf(String::isNotBlank)?.let {
                    NotificationTextSanitizer.sanitizeInline(it, 64)
                }
                md = buildString {
                    append("## \u23F9\uFE0F ").append(e(labels.ctrlStopTitle)).append("\n\n")
                    append("> ").append(e(body))
                    if (phase != null) {
                        append("\n\n***\n\n")
                        append("- **").append(e(labels.ctrlFieldPhase)).append("**").append(e(labels.colonSep))
                            .append(e(phase))
                    }
                }
                plain = buildString {
                    append('[').append(labels.ctrlStopTitle).append("]\n")
                    append(PLAIN_DIVIDER).append('\n')
                    append(body)
                    if (phase != null) {
                        append("\n\u2022 ").append(labels.ctrlFieldPhase).append(labels.colonSep).append(phase)
                    }
                }
            }

            is BotControlResult.Rejected -> {
                val reason = NotificationTextSanitizer.sanitizeInline(result.reason, 200)
                md = "## \u26A0\uFE0F ${e(labels.ctrlStopIdleTitle)}\n\n> ${e(reason)}"
                plain = "[${labels.ctrlStopIdleTitle}]\n$PLAIN_DIVIDER\n$reason"
            }

            else -> {
                md = "## \u2139\uFE0F ${e(labels.ctrlStopIdleTitle)}\n\n> ${e(labels.ctrlStopIdleBody)}"
                plain = "[${labels.ctrlStopIdleTitle}]\n$PLAIN_DIVIDER\n${labels.ctrlStopIdleBody}"
            }
        }
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化极简指令帮助卡片（仅对已绑定接收者发送）。 */
    fun formatHelpReply(
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val lines = listOf(
            labels.menuCmdMenu,
            labels.menuCmdStatus,
            labels.menuCmdStart,
            labels.menuCmdStop,
            labels.menuCmdFishingProgress,
            labels.menuCmdFishingSummary,
            labels.helpCmdInfo,
        )
        val md = buildString {
            append("## \uD83E\uDD16 ").append(e(labels.helpTitle)).append("\n\n")
            append("> ").append(e(labels.helpSubtitle)).append("\n\n")
            append("***\n\n")
            lines.forEach { line ->
                append("- ").append(e(line)).append('\n')
            }
        }.trimEnd()
        val plain = buildString {
            append('[').append(labels.helpTitle).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            lines.forEach { line ->
                append("\u2022 ").append(line).append('\n')
            }
        }.trimEnd()
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    /** 格式化 `/状态` 完整运行状态卡片（委托 [BotStatusFormatter]）。 */
    fun formatStatusReply(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels = BotCommandLabels(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): BotRenderedMessage = BotStatusFormatter.formatStatusReply(snapshot, labels, zoneId)
}
