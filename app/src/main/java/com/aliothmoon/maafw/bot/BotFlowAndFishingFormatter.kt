package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.SpeciesStatItem
import java.util.Locale

/**
 * 方案与任务流查看/修改指令（`/方案`、`/任务流`、`/切换方案`、`/启用任务`、`/禁用任务`、`/移动任务`、`/单跑任务`）
 * 的跨平台双模态排版器（Markdown + 等宽精排纯文本）。
 */
object BotFlowFormatter {

    private const val PLAIN_DIVIDER: String = BotMarkdownEscaper.PLAIN_DIVIDER
    private const val MAX_TASKS_DISPLAY: Int = 20

    fun formatProfilesReply(
        profiles: List<BotProfileItem>,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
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

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    fun formatFlowReply(
        flow: BotFlowSnapshot?,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        if (flow == null) {
            val md = "## \u26A0\uFE0F ${e(labels.ctrlStartBlockedTitle)}\n\n> ${e(labels.ctrlStartNoProfiles)}"
            val plain = "[${labels.ctrlStartBlockedTitle}]\n$PLAIN_DIVIDER\n${labels.ctrlStartNoProfiles}"
            return BotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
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

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    fun formatInvalidFlowArgReply(
        rawArg: String,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        val safeArg = NotificationTextSanitizer.sanitizeInline(rawArg.ifBlank { "-" }, 40)
        val body = labels.formatCtrlInvalidFlowArg(safeArg)
        val md = "## \u26A0\uFE0F ${e(labels.ctrlStartBlockedTitle)}\n\n> ${e(body)}"
        val plain = "[${labels.ctrlStartBlockedTitle}]\n$PLAIN_DIVIDER\n$body"
        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }
}

/**
 * `/钓鱼进度` 与 `/钓鱼小结` 跨平台双模态卡片排版器（Markdown + 精排纯文本降级）。
 */
object BotFishingFormatter {

    private const val PLAIN_DIVIDER: String = BotMarkdownEscaper.PLAIN_DIVIDER
    private const val MAX_RARE_ITEMS: Int = 12

    fun formatFishingProgressReply(
        snapshot: BotFishingProgressSnapshot?,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        if (snapshot == null) {
            val md = "## \uD83C\uDFA3 ${e(labels.fishProgressTitle)}\n\n> ${e(labels.fishProgressNoSession)}"
            val plain = "[${labels.fishProgressTitle}]\n$PLAIN_DIVIDER\n${labels.fishProgressNoSession}"
            return BotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
            )
        }

        val modeText = modeLabel(snapshot.mode, labels)
        val statusIcon = sessionStatusIcon(snapshot.status)
        val statusText = sessionStatusLabel(snapshot.status, labels)
        val elapsedText = NotificationReport.formatDurationSecs(
            snapshot.durationSecs,
            labels.unitHour,
            labels.unitMinute,
            labels.unitSecond,
        )
        val castsCatchesText = labels.formatFishCastsCatches(snapshot.casts, snapshot.catches)
        val rateSpeedText = labels.formatFishRateSpeed(
            NotificationReport.formatOneDecimal(snapshot.catchRatePct),
            NotificationReport.formatOneDecimal(snapshot.estimatedCatchesPerHour),
        )
        val rarityText = buildRarityLine(snapshot.goldCount, snapshot.purpleCount, snapshot.normalCount, snapshot.radiantCount, labels)
        val rareLines = buildGroupedRareSpeciesLines(snapshot.rareSpecies, labels)
        val stopReasonText = if (!snapshot.isRunning) {
            snapshot.stopOrInterruptReason?.takeIf(String::isNotBlank) ?: labels.fishStopReasonNotRecorded
        } else {
            snapshot.stopOrInterruptReason?.takeIf(String::isNotBlank)
        }
        val unknownCount = snapshot.effectiveUnknownCount

        val md = buildString {
            append("## \uD83C\uDFA3 ").append(e(labels.fishProgressTitle))
                .append(" \u00B7 ").append(statusIcon).append(' ').append(e(statusText)).append("\n\n")
            append("> **").append(e(modeText)).append("** \u00B7 ")
                .append(e(labels.fishFieldElapsed)).append(" `").append(elapsedText).append("`\n\n")
            append("***\n\n")
            append("- **").append(e(labels.fishFieldMode)).append("**").append(e(labels.colonSep)).append(e(modeText)).append('\n')
            append("- **").append(e(labels.fishFieldSessionStatus)).append("**").append(e(labels.colonSep))
                .append(statusIcon).append(' ').append(e(statusText)).append('\n')
            append("- **").append(e(labels.fishFieldCastsCatches)).append("**").append(e(labels.colonSep))
                .append(e(castsCatchesText)).append('\n')
            append("- **").append(e(labels.fishFieldRateSpeed)).append("**").append(e(labels.colonSep))
                .append(e(rateSpeedText)).append('\n')
            append("- **").append(e(labels.fishFieldRarity)).append("**").append(e(labels.colonSep))
                .append(e(rarityText)).append('\n')
            if (stopReasonText != null) {
                append("- **").append(e(labels.fishFieldStopReason)).append("**").append(e(labels.colonSep))
                    .append(e(NotificationTextSanitizer.sanitizeInline(stopReasonText, 96))).append('\n')
            }
            if (rareLines.isNotEmpty()) {
                append("\n### \u2728 ").append(e(labels.fishFieldRareSpecies)).append('\n')
                rareLines.forEach { line -> append("- ").append(e(line)).append('\n') }
            }
            if (unknownCount > 0) {
                append("\n> \u26A0\uFE0F ").append(e(labels.formatFishUnidentifiedNotice(unknownCount))).append('\n')
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.fishProgressTitle).append(" \u00B7 ").append(statusText).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append("\u2022 ").append(labels.fishFieldMode).append(labels.colonSep).append(modeText).append('\n')
            append("\u2022 ").append(labels.fishFieldElapsed).append(labels.colonSep).append(elapsedText).append('\n')
            append("\u2022 ").append(labels.fishFieldCastsCatches).append(labels.colonSep).append(castsCatchesText).append('\n')
            append("\u2022 ").append(labels.fishFieldRateSpeed).append(labels.colonSep).append(rateSpeedText).append('\n')
            append("\u2022 ").append(labels.fishFieldRarity).append(labels.colonSep).append(rarityText).append('\n')
            if (stopReasonText != null) {
                append("\u2022 ").append(labels.fishFieldStopReason).append(labels.colonSep)
                    .append(NotificationTextSanitizer.sanitizeInline(stopReasonText, 96)).append('\n')
            }
            if (rareLines.isNotEmpty()) {
                append('\n').append('[').append(labels.fishFieldRareSpecies).append("]\n")
                rareLines.forEach { line -> append("\u2022 ").append(line).append('\n') }
            }
            if (unknownCount > 0) {
                append("\n! ").append(labels.formatFishUnidentifiedNotice(unknownCount)).append('\n')
            }
        }.trimEnd()

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    fun formatFishingSummaryReply(
        snapshot: BotFishingSummarySnapshot?,
        labels: BotCommandLabels = BotCommandLabels(),
    ): BotRenderedMessage {
        val e = BotMarkdownEscaper::escapeMarkdown
        if (snapshot == null || (snapshot.sessions <= 0 && snapshot.catches <= 0 && snapshot.casts <= 0)) {
            val md = "## \uD83D\uDCCA ${e(labels.fishSummaryTitle)}\n\n> ${e(labels.fishSummaryNoData)}"
            val plain = "[${labels.fishSummaryTitle}]\n$PLAIN_DIVIDER\n${labels.fishSummaryNoData}"
            return BotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
            )
        }

        val elapsedText = NotificationReport.formatDurationSecs(
            snapshot.durationSecs,
            labels.unitHour,
            labels.unitMinute,
            labels.unitSecond,
        )
        val sessionsLine = "${labels.formatFishSessionCount(snapshot.sessions)} \u00B7 $elapsedText"
        val castsCatchesText = labels.formatFishCastsCatches(snapshot.casts, snapshot.catches)
        val rateSpeedText = labels.formatFishRateSpeed(
            NotificationReport.formatOneDecimal(snapshot.catchRatePct),
            NotificationReport.formatOneDecimal(snapshot.estimatedCatchesPerHour),
        )
        val rarityText = buildRarityLine(snapshot.goldCount, snapshot.purpleCount, snapshot.normalCount, snapshot.radiantCount, labels)
        val rareLines = buildGroupedRareSpeciesLines(snapshot.rareSpecies, labels)
        val profitText = snapshot.profitEstimate?.let { p ->
            buildList {
                add(labels.formatFishProfitDirect(p.directWeightedCoins))
                p.soupStrategyWeightedCoins?.let { soup ->
                    add(labels.formatFishProfitSoup(soup, p.soupPotCount))
                }
            }.joinToString(" / ")
        }
        val unknownCount = snapshot.effectiveUnknownCount

        val md = buildString {
            append("## \uD83D\uDCCA ").append(e(labels.fishSummaryTitle))
                .append(" \u00B7 `").append(NotificationTextSanitizer.sanitizeInline(snapshot.dayKey, 16)).append("`\n\n")
            append("> ").append(e(labels.statusFieldFishingToday)).append(" \u00B7 ")
                .append(e(sessionsLine)).append("\n\n")
            append("***\n\n")
            append("- **").append(e(labels.fishFieldTotalSessions)).append("**").append(e(labels.colonSep))
                .append(e(sessionsLine)).append('\n')
            append("- **").append(e(labels.fishFieldCastsCatches)).append("**").append(e(labels.colonSep))
                .append(e(castsCatchesText)).append('\n')
            append("- **").append(e(labels.fishFieldRateSpeed)).append("**").append(e(labels.colonSep))
                .append(e(rateSpeedText)).append('\n')
            append("- **").append(e(labels.fishFieldRarity)).append("**").append(e(labels.colonSep))
                .append(e(rarityText)).append('\n')
            if (profitText != null) {
                append("- **").append(e(labels.fishFieldProfit)).append("**").append(e(labels.colonSep))
                    .append(e(profitText)).append('\n')
            }
            if (rareLines.isNotEmpty()) {
                append("\n### \u2728 ").append(e(labels.fishFieldRareSpecies)).append('\n')
                rareLines.forEach { line -> append("- ").append(e(line)).append('\n') }
            }
            snapshot.profitEstimate?.disclaimer?.takeIf(String::isNotBlank)?.let { disc ->
                append("\n> ").append(e(NotificationTextSanitizer.sanitizeInline(disc, 140))).append('\n')
            }
            if (unknownCount > 0) {
                append("\n> \u26A0\uFE0F ").append(e(labels.formatFishUnidentifiedNotice(unknownCount))).append('\n')
            }
        }.trimEnd()

        val plain = buildString {
            append('[').append(labels.fishSummaryTitle).append(' ')
                .append(NotificationTextSanitizer.sanitizeInline(snapshot.dayKey, 16)).append("]\n")
            append(PLAIN_DIVIDER).append('\n')
            append("\u2022 ").append(labels.fishFieldTotalSessions).append(labels.colonSep).append(sessionsLine).append('\n')
            append("\u2022 ").append(labels.fishFieldCastsCatches).append(labels.colonSep).append(castsCatchesText).append('\n')
            append("\u2022 ").append(labels.fishFieldRateSpeed).append(labels.colonSep).append(rateSpeedText).append('\n')
            append("\u2022 ").append(labels.fishFieldRarity).append(labels.colonSep).append(rarityText).append('\n')
            if (profitText != null) {
                append("\u2022 ").append(labels.fishFieldProfit).append(labels.colonSep).append(profitText).append('\n')
            }
            if (rareLines.isNotEmpty()) {
                append('\n').append('[').append(labels.fishFieldRareSpecies).append("]\n")
                rareLines.forEach { line -> append("\u2022 ").append(line).append('\n') }
            }
            if (unknownCount > 0) {
                append("\n! ").append(labels.formatFishUnidentifiedNotice(unknownCount)).append('\n')
            }
        }.trimEnd()

        return BotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, BotMarkdownEscaper.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, BotMarkdownEscaper.PLAIN_MAX_CHARS),
        )
    }

    internal fun buildGroupedRareSpeciesLines(
        rareSpecies: List<SpeciesStatItem>,
        labels: BotCommandLabels,
    ): List<String> {
        if (rareSpecies.isEmpty()) return emptyList()
        val sorted = rareSpecies
            .filter { it.rarity == FishRarity.GOLD || it.rarity == FishRarity.PURPLE || it.radiantCount > 0 }
            .sortedWith(
                compareBy<SpeciesStatItem> { it.rarity.sortRank }
                    .thenByDescending { it.count }
                    .thenByDescending { it.radiantCount }
                    .thenBy { it.name },
            )
        if (sorted.isEmpty()) return emptyList()
        val shown = sorted.take(MAX_RARE_ITEMS).map { item ->
            val safeName = NotificationTextSanitizer.sanitizeInline(item.name, 40)
            val prefix = when (item.rarity) {
                FishRarity.GOLD -> "\uD83D\uDFE8${labels.fishRarityGoldShort}\u00B7"
                FishRarity.PURPLE -> "\uD83D\uDFEA${labels.fishRarityPurpleShort}\u00B7"
                else -> "\u2728${labels.fishRarityRadiantShort}\u00B7"
            }
            val radiantTag = if (item.radiantCount > 0 && item.rarity != FishRarity.NORMAL) {
                " (\u2728${labels.fishRarityRadiantShort}\u00D7${item.radiantCount})"
            } else {
                ""
            }
            "$prefix$safeName\u00D7${item.count}$radiantTag"
        }
        val overflow = sorted.size - shown.size
        return if (overflow > 0) shown + labels.formatTaskMore(overflow) else shown
    }

    private fun buildRarityLine(
        gold: Int,
        purple: Int,
        normal: Int,
        radiant: Int,
        labels: BotCommandLabels,
    ): String = buildList {
        add("\uD83D\uDFE8${labels.fishRarityGoldShort} $gold")
        add("\uD83D\uDFEA${labels.fishRarityPurpleShort} $purple")
        add("${labels.fishRarityNormalShort} $normal")
        if (radiant > 0) add("\u2728${labels.fishRarityRadiantShort} $radiant")
    }.joinToString(" \u00B7 ")

    private fun modeLabel(mode: FishingMode, labels: BotCommandLabels): String = when (mode) {
        FishingMode.COASTAL -> labels.fishModeCoastal
        FishingMode.RIVER -> labels.fishModeRiver
        FishingMode.BAZAAR_BRIDGE -> labels.fishModeBazaarBridge
        FishingMode.POND -> labels.fishModePond
        FishingMode.SIX_POND -> labels.fishModeSixPond
        FishingMode.SPOT -> labels.fishModeSpot
        FishingMode.ASSIST -> labels.fishModeAssist
    }

    private fun sessionStatusIcon(status: String): String = when (status) {
        FishingSessionRecord.STATUS_RUNNING -> "\uD83D\uDFE2"
        FishingSessionRecord.STATUS_COMPLETED -> "\u2705"
        FishingSessionRecord.STATUS_STOPPED -> "\u23F9\uFE0F"
        FishingSessionRecord.STATUS_INTERRUPTED -> "\u26A0\uFE0F"
        else -> "\u2139\uFE0F"
    }

    private fun sessionStatusLabel(status: String, labels: BotCommandLabels): String = when (status) {
        FishingSessionRecord.STATUS_RUNNING -> labels.fishStatusRunning
        FishingSessionRecord.STATUS_COMPLETED -> labels.fishStatusCompleted
        FishingSessionRecord.STATUS_STOPPED -> labels.fishStatusStopped
        FishingSessionRecord.STATUS_INTERRUPTED -> labels.fishStatusInterrupted
        else -> labels.fishStatusCompleted
    }
}
