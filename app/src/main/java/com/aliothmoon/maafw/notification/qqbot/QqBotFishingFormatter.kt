package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.SpeciesStatItem
import java.util.Locale

/** `/钓鱼进度` 权威只读快照（取自当前进行中或最近一轮钓鱼会话）。 */
data class QqBotFishingProgressSnapshot(
    val mode: FishingMode,
    val status: String,
    val durationSecs: Long,
    val casts: Int,
    val catches: Int,
    val catchRatePct: Double,
    val estimatedCatchesPerHour: Double,
    val goldCount: Int,
    val purpleCount: Int,
    val normalCount: Int,
    val radiantCount: Int,
    val unknownCount: Int,
    val unidentifiedCount: Int,
    val rareSpecies: List<SpeciesStatItem> = emptyList(),
    val stopOrInterruptReason: String? = null,
) {
    val isRunning: Boolean get() = status == FishingSessionRecord.STATUS_RUNNING
    val effectiveUnknownCount: Int get() = maxOf(unidentifiedCount, unknownCount)
}

/** `/钓鱼小结` 今日（06:00 游戏日口径）权威只读汇总快照。 */
data class QqBotFishingSummarySnapshot(
    val dayKey: String,
    val sessions: Int,
    val durationSecs: Long,
    val casts: Int,
    val catches: Int,
    val catchRatePct: Double,
    val estimatedCatchesPerHour: Double,
    val goldCount: Int,
    val purpleCount: Int,
    val normalCount: Int,
    val radiantCount: Int,
    val unknownCount: Int,
    val unidentifiedCount: Int,
    val rareSpecies: List<SpeciesStatItem> = emptyList(),
    val profitEstimate: NotificationReport.ProfitEstimate? = null,
) {
    val effectiveUnknownCount: Int get() = maxOf(unidentifiedCount, unknownCount)
}

/**
 * `/钓鱼进度` 与 `/钓鱼小结` 大厂级双模态卡片排版器（QQ 原生 Markdown + 精排纯文本降级）。
 *
 * 严格遵守：
 * - 彩色稀有度色块分组（🟨金 / 🟪紫 / ✨焕彩）；
 * - 已结束场次明确输出「停止原因」行（无记录时显示本地化「未记录」，绝不留空或猜测）；
 * - 仅当 `unknownCount > 0 || unidentifiedCount > 0` 时展示未识别渔获诚实提示，绝不造假。
 */
object QqBotFishingFormatter {

    private const val PLAIN_DIVIDER: String = "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
    private const val MAX_RARE_ITEMS: Int = 12

    fun formatFishingProgressReply(
        snapshot: QqBotFishingProgressSnapshot?,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        if (snapshot == null) {
            val md = "## \uD83C\uDFA3 ${e(labels.fishProgressTitle)}\n\n> ${e(labels.fishProgressNoSession)}"
            val plain = "[${labels.fishProgressTitle}]\n$PLAIN_DIVIDER\n${labels.fishProgressNoSession}"
            return QqBotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
            )
        }

        val modeText = modeLabel(snapshot.mode, labels)
        val statusIcon = sessionStatusIcon(snapshot.status)
        val statusText = sessionStatusLabel(snapshot.status, labels)
        val elapsedText = formatDurationSecs(snapshot.durationSecs, labels)
        val castsCatchesText = labels.formatFishCastsCatches(snapshot.casts, snapshot.catches)
        val rateSpeedText = labels.formatFishRateSpeed(
            formatOneDecimal(snapshot.catchRatePct),
            formatOneDecimal(snapshot.estimatedCatchesPerHour),
        )
        val rarityText = buildRarityLine(
            gold = snapshot.goldCount,
            purple = snapshot.purpleCount,
            normal = snapshot.normalCount,
            radiant = snapshot.radiantCount,
            labels = labels,
        )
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
                rareLines.forEach { line ->
                    append("- ").append(e(line)).append('\n')
                }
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
                rareLines.forEach { line ->
                    append("\u2022 ").append(line).append('\n')
                }
            }
            if (unknownCount > 0) {
                append("\n! ").append(labels.formatFishUnidentifiedNotice(unknownCount)).append('\n')
            }
        }.trimEnd()

        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    fun formatFishingSummaryReply(
        snapshot: QqBotFishingSummarySnapshot?,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): QqBotRenderedMessage {
        val e = QqBotMessageFormatter::escapeQqMarkdown
        if (snapshot == null || (snapshot.sessions <= 0 && snapshot.catches <= 0 && snapshot.casts <= 0)) {
            val md = "## \uD83D\uDCCA ${e(labels.fishSummaryTitle)}\n\n> ${e(labels.fishSummaryNoData)}"
            val plain = "[${labels.fishSummaryTitle}]\n$PLAIN_DIVIDER\n${labels.fishSummaryNoData}"
            return QqBotRenderedMessage(
                markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
                plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
            )
        }

        val elapsedText = formatDurationSecs(snapshot.durationSecs, labels)
        val sessionsLine = "${labels.formatFishSessionCount(snapshot.sessions)} \u00B7 $elapsedText"
        val castsCatchesText = labels.formatFishCastsCatches(snapshot.casts, snapshot.catches)
        val rateSpeedText = labels.formatFishRateSpeed(
            formatOneDecimal(snapshot.catchRatePct),
            formatOneDecimal(snapshot.estimatedCatchesPerHour),
        )
        val rarityText = buildRarityLine(
            gold = snapshot.goldCount,
            purple = snapshot.purpleCount,
            normal = snapshot.normalCount,
            radiant = snapshot.radiantCount,
            labels = labels,
        )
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
                rareLines.forEach { line ->
                    append("- ").append(e(line)).append('\n')
                }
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
                rareLines.forEach { line ->
                    append("\u2022 ").append(line).append('\n')
                }
            }
            if (unknownCount > 0) {
                append("\n! ").append(labels.formatFishUnidentifiedNotice(unknownCount)).append('\n')
            }
        }.trimEnd()

        return QqBotRenderedMessage(
            markdown = NotificationTextSanitizer.safeTruncateChars(md, QqBotMessageFormatter.MARKDOWN_MAX_CHARS),
            plainText = NotificationTextSanitizer.safeTruncateChars(plain, QqBotMessageFormatter.PLAIN_MAX_CHARS),
        )
    }

    internal fun buildGroupedRareSpeciesLines(
        rareSpecies: List<SpeciesStatItem>,
        labels: QqBotCommandLabels,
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
        return if (overflow > 0) {
            shown + labels.formatTaskMore(overflow)
        } else {
            shown
        }
    }

    private fun buildRarityLine(
        gold: Int,
        purple: Int,
        normal: Int,
        radiant: Int,
        labels: QqBotCommandLabels,
    ): String = buildList {
        add("\uD83D\uDFE8${labels.fishRarityGoldShort} $gold")
        add("\uD83D\uDFEA${labels.fishRarityPurpleShort} $purple")
        add("${labels.fishRarityNormalShort} $normal")
        if (radiant > 0) add("\u2728${labels.fishRarityRadiantShort} $radiant")
    }.joinToString(" \u00B7 ")

    private fun modeLabel(mode: FishingMode, labels: QqBotCommandLabels): String = when (mode) {
        FishingMode.COASTAL -> labels.fishModeCoastal
        FishingMode.RIVER -> labels.fishModeRiver
        FishingMode.BAZAAR_BRIDGE -> labels.fishModeBazaarBridge
        FishingMode.POND -> labels.fishModePond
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

    private fun sessionStatusLabel(status: String, labels: QqBotCommandLabels): String = when (status) {
        FishingSessionRecord.STATUS_RUNNING -> labels.fishStatusRunning
        FishingSessionRecord.STATUS_COMPLETED -> labels.fishStatusCompleted
        FishingSessionRecord.STATUS_STOPPED -> labels.fishStatusStopped
        FishingSessionRecord.STATUS_INTERRUPTED -> labels.fishStatusInterrupted
        else -> labels.fishStatusCompleted
    }

    private fun formatDurationSecs(durationSecs: Long, labels: QqBotCommandLabels): String {
        val safe = durationSecs.coerceAtLeast(0L)
        val hours = safe / 3_600L
        val mins = (safe % 3_600L) / 60L
        val secs = safe % 60L
        return when {
            hours > 0L && mins > 0L -> "$hours${labels.unitHour}$mins${labels.unitMinute}"
            hours > 0L -> "$hours${labels.unitHour}"
            mins > 0L && secs > 0L -> "$mins${labels.unitMinute}$secs${labels.unitSecond}"
            mins > 0L -> "$mins${labels.unitMinute}"
            else -> "$secs${labels.unitSecond}"
        }
    }

    private fun formatOneDecimal(value: Double): String =
        if (value.isFinite()) String.format(Locale.US, "%.1f", value) else "0.0"
}
