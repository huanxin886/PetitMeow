package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

/**
 * `/状态` 双模态卡片排版器（原生 Markdown + 精排纯文本降级）。
 *
 * - 运行中与空闲态分流，严格遵守零伪造原则（无计划不画假进度条，无样本不写 0.0 FPS）；
 * - 接入 Phase U2/U4 Top 操作耗时瓶颈摘要（区分实时与最近一轮，无样本时不显示）。
 */
internal object BotStatusFormatter {

    private const val PLAIN_DIVIDER: String = BotMarkdownEscaper.PLAIN_DIVIDER
    private const val MAX_DISPLAY_TASKS: Int = 12
    private val DATE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm", Locale.US)

    fun formatStatusReply(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels = BotCommandLabels(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): BotRenderedMessage = BotRenderedMessage(
        markdown = formatStatusMarkdown(snapshot, labels, zoneId),
        plainText = formatStatusPlain(snapshot, labels, zoneId),
    )

    private fun formatStatusMarkdown(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val blocks = mutableListOf<String>()
        val phaseIcon = phaseIcon(snapshot.phase)
        val phaseText = phaseLabel(snapshot.phase, labels)
        blocks += "## $phaseIcon ${e(labels.statusTitlePrefix)} \u00B7 ${e(phaseText)}"

        val profileLabel = snapshot.profileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
        val modeText = modeLabel(snapshot.effectiveRunMode, labels)
        val backendText = backendLabel(snapshot.backend, labels)
        val isIdleNoRun = snapshot.phase == SessionLifecyclePhase.IDLE && snapshot.executionId == null

        if (isIdleNoRun) {
            val quoteParts = buildList {
                add(e(labels.statusIdleQuote))
                add("${e(modeText)} (${e(backendText)})")
                snapshot.runnerUnavailableReason?.takeIf(String::isNotBlank)?.let {
                    add(e(NotificationTextSanitizer.sanitizeInline(it, 100)))
                }
            }
            blocks += "> " + quoteParts.joinToString(" \u00B7 ")
        } else {
            val quoteParts = buildList {
                add("**${e(NotificationTextSanitizer.sanitizeInline(profileLabel, 48))}**")
                add("${e(modeText)} (${e(backendText)})")
                snapshot.elapsedMs?.let { elapsed ->
                    add("${e(labels.statusElapsedLabel)} `${formatDurationMs(elapsed, labels)}`")
                }
                if (snapshot.phase == SessionLifecyclePhase.ENDED) {
                    add(e(outcomeLabel(snapshot.outcome, labels)))
                }
            }
            blocks += "> " + quoteParts.joinToString(" \u00B7 ")
        }
        blocks += "***"

        if (!isIdleNoRun) {
            blocks += buildQueueBlockMarkdown(snapshot, labels)
            if (snapshot.tasks.isNotEmpty()) {
                blocks += buildTasksBlockMarkdown(snapshot.tasks, labels)
            }
            snapshot.primaryFailure?.let { failure ->
                val detail = buildString {
                    append('`').append(NotificationTextSanitizer.sanitizeInline(failure.errorCode, 64)).append('`')
                    if (failure.stage.isNotBlank()) {
                        append(" \u00B7 ").append(e(NotificationTextSanitizer.sanitizeInline(failure.stage, 48)))
                    }
                    if (failure.module.isNotBlank()) {
                        append(" (").append(e(NotificationTextSanitizer.sanitizeInline(failure.module, 48))).append(')')
                    }
                }
                blocks += "### \u26A0\uFE0F ${e(labels.statusSectionFailure)}\n- $detail"
            }
            if (snapshot.diagnosticsDegraded) {
                blocks += "> \u26A0\uFE0F ${e(labels.statusDiagnosticsDegraded)}"
            }
            blocks += "***"
        } else {
            blocks += buildLastRunBlockMarkdown(snapshot.lastRunSummary, labels, zoneId)
        }

        if (snapshot.timingBottlenecks.isNotEmpty()) {
            blocks += buildBottlenecksBlockMarkdown(snapshot.timingBottlenecks, labels)
        }

        blocks += buildDisplayBlockMarkdown(snapshot, labels)

        snapshot.fishing?.let { fish ->
            blocks += buildFishingBlockMarkdown(fish, labels)
        }

        return NotificationTextSanitizer.safeTruncateChars(
            blocks.filter(String::isNotBlank).joinToString("\n\n"),
            BotMarkdownEscaper.MARKDOWN_MAX_CHARS,
        )
    }

    private fun buildBottlenecksBlockMarkdown(
        bottlenecks: List<BotStatusSnapshot.TimingBottleneckView>,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val scopeTag = if (bottlenecks.first().fromHistoricalRun) {
            labels.statusBottleneckLastRunTag
        } else {
            labels.statusBottleneckLiveTag
        }
        val lines = mutableListOf("### \u23F1\uFE0F ${e(labels.statusSectionBottlenecks)} (`${e(scopeTag)}`)")
        bottlenecks.forEach { item ->
            val safeOp = NotificationTextSanitizer.sanitizeInline(item.displayOpName, 48)
            val formatted = labels.formatBottleneckItem(
                opName = safeOp,
                exclMsText = NotificationReport.formatOneDecimal(item.exclMs),
                count = item.count,
                avgMsText = NotificationReport.formatOneDecimal(item.avgMs),
                p95MsText = NotificationReport.formatOneDecimal(item.p95Ms),
            )
            lines += "- ${e(formatted)}"
        }
        return lines.joinToString("\n")
    }

    private fun buildQueueBlockMarkdown(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val q = snapshot.queue
        val lines = mutableListOf("### \uD83D\uDCCA ${e(labels.statusSectionQueue)}")
        if (q.planned > 0 && q.settledPermille != null) {
            lines += "`${BotMarkdownEscaper.renderProgressBar(q.settledPermille)}` \u00B7 ${e(labels.statusQueueSettledLabel)} **${q.settledCount} / ${q.planned}**"
        } else {
            lines += "- ${e(labels.statusQueueUnplanned)}"
        }

        val countParts = buildList {
            add("${labels.statusCountOk} ${q.succeeded}")
            add("${labels.statusCountFailed} ${q.failed}")
            if (q.blocked > 0) add("${labels.statusCountBlocked} ${q.blocked}")
            if (q.skipped > 0) add("${labels.statusCountSkipped} ${q.skipped}")
            if (q.cancelled > 0) add("${labels.statusCountCancelled} ${q.cancelled}")
            if (q.totalRetries > 0) add("${labels.statusCountRetries} ${q.totalRetries}")
        }
        if (q.planned > 0 || q.settledCount > 0) {
            lines += "- **${e(labels.statusFieldCounts)}**${e(labels.colonSep)}${e(countParts.joinToString(" \u00B7 "))}"
        }

        q.currentTaskLabel?.takeIf(String::isNotBlank)?.let { label ->
            val indexPart = if (q.currentTaskOneBasedIndex != null && q.planned > 0) {
                "#${q.currentTaskOneBasedIndex}/${q.planned} "
            } else {
                ""
            }
            val attemptMeta = buildList {
                q.currentTaskAttempt?.takeIf { it > 0 }?.let { add(labels.formatAttempt(it)) }
                if (q.currentTaskRetryCount > 0) add(labels.formatRetryTag(q.currentTaskRetryCount))
            }
            val attemptSuffix = if (attemptMeta.isNotEmpty()) {
                " (${e(attemptMeta.joinToString(" \u00B7 "))})"
            } else {
                ""
            }
            lines += "- **${e(labels.statusFieldCurrentTask)}**${e(labels.colonSep)}${indexPart}**${e(NotificationTextSanitizer.sanitizeInline(label, 64))}**$attemptSuffix"
        }

        snapshot.currentTaskProgress?.let { sub ->
            val subText = formatSubProgress(sub, labels)
            if (subText.isNotBlank()) {
                lines += "- **${e(labels.statusFieldSubProgress)}**${e(labels.colonSep)}${e(subText)}"
            }
        }
        return lines.joinToString("\n")
    }

    private fun buildTasksBlockMarkdown(
        tasks: List<BotStatusSnapshot.TaskItemView>,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val lines = mutableListOf("### \uD83D\uDCCB ${e(labels.statusSectionTasks)}")
        tasks.take(MAX_DISPLAY_TASKS).forEach { task ->
            val icon = taskStatusIcon(task.status)
            val name = e(NotificationTextSanitizer.sanitizeInline(task.label, 64))
            val meta = buildTaskMeta(task, labels)
            val suffix = if (meta.isNotBlank()) " (${e(meta)})" else ""
            lines += "- $icon ${task.planIndexOneBased}. $name$suffix"
        }
        if (tasks.size > MAX_DISPLAY_TASKS) {
            lines += "- ${e(labels.formatTaskMore(tasks.size - MAX_DISPLAY_TASKS))}"
        }
        return lines.joinToString("\n")
    }

    private fun buildLastRunBlockMarkdown(
        last: BotStatusSnapshot.LastRunSummaryView?,
        labels: BotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val lines = mutableListOf("### \uD83D\uDD52 ${e(labels.statusSectionLastRun)}")
        if (last == null) {
            lines += "- ${e(labels.statusNoLastRun)}"
            return lines.joinToString("\n")
        }
        val outcomeIcon = diagnosticOutcomeIcon(last.outcome)
        val outcomeText = diagnosticOutcomeLabel(last.outcome, labels)
        val startStr = Instant.ofEpochMilli(last.startedAtMs).atZone(zoneId).format(DATE_TIME_FMT)
        val durStr = formatDurationMs(last.durationMs, labels)
        lines += "- **${e(labels.statusFieldOutcome)}**${e(labels.colonSep)}$outcomeIcon ${e(outcomeText)}"
        lines += "- **${e(labels.statusFieldTimeDuration)}**${e(labels.colonSep)}`$startStr` \u00B7 `${durStr}`"
        val statParts = buildList {
            add("${labels.statusCountOk} ${last.succeeded}/${last.totalTasks}")
            if (last.failed > 0) add("${labels.statusCountFailed} ${last.failed}")
            if (last.blocked > 0) add("${labels.statusCountBlocked} ${last.blocked}")
            if (last.skipped > 0) add("${labels.statusCountSkipped} ${last.skipped}")
            if (last.totalRetries > 0) add("${labels.statusCountRetries} ${last.totalRetries}")
        }
        lines += "- **${e(labels.statusFieldTaskStats)}**${e(labels.colonSep)}${e(statParts.joinToString(" \u00B7 "))}"
        last.primaryErrorCode?.let { err ->
            lines += "- **${e(labels.statusSectionFailure)}**${e(labels.colonSep)}`${NotificationTextSanitizer.sanitizeInline(err, 64)}`"
        }
        last.fpsAvg?.let { fps ->
            lines += "- **${e(labels.statusFieldHistoryFps)}**${e(labels.colonSep)}`${NotificationReport.formatOneDecimal(fps)} FPS`"
        }
        return lines.joinToString("\n")
    }

    private fun buildDisplayBlockMarkdown(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val lines = mutableListOf("### \uD83D\uDDA5\uFE0F ${e(labels.statusSectionDisplay)}")
        lines += "- **${e(labels.statusFieldDisplay)}**${e(labels.colonSep)}${formatDisplaySummaryMarkdown(snapshot, labels)}"
        lines += "- **${e(labels.statusFieldFrame)}**${e(labels.colonSep)}${formatFrameSummaryMarkdown(snapshot, labels)}"
        snapshot.deviceBattery?.let { bat ->
            val batText = NotificationTextSanitizer.sanitizeInlineCodeContent(labels.formatBattery(bat))
            lines += "- **${e(labels.statusFieldBattery)}**${e(labels.colonSep)}`$batText`"
        }
        return lines.joinToString("\n")
    }

    private fun formatDisplaySummaryMarkdown(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        if (snapshot.effectiveRunMode == RunMode.FOREGROUND || snapshot.backend == RemoteBackend.ACCESSIBILITY) {
            return e(labels.statusDisplayForegroundNone)
        }
        val d = snapshot.display
        if (d == null) {
            return if (snapshot.privilegedState != PrivilegedServiceState.Connected) {
                e("${labels.statusDisplayDisconnected} (${privilegedStateLabel(snapshot.privilegedState, labels)})")
            } else {
                e(privilegedStateLabel(snapshot.privilegedState, labels))
            }
        }
        val parts = buildList {
            d.displayId?.let { add("`Display #$it`") }
            d.resolution?.let { add("`${NotificationTextSanitizer.sanitizeInline(it, 24).replace('`', '\'')}`") }
            d.readyForBusinessInput?.let { ready ->
                add(if (ready) "${e(labels.statusDisplayInputReady)} \u2705" else "${e(labels.statusDisplayInputNotReady)} \u26A0\uFE0F")
            }
            d.frameAgeMs?.let { age -> add("`${labels.formatFrameAge(age)}`") }
            d.errorCode?.takeIf(String::isNotBlank)?.let { add("`${NotificationTextSanitizer.sanitizeInline(it, 48).replace('`', '\'')}`") }
        }
        return if (parts.isNotEmpty()) parts.joinToString(" \u00B7 ") else e(privilegedStateLabel(snapshot.privilegedState, labels))
    }

    private fun formatFrameSummaryMarkdown(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val fps = snapshot.liveFps ?: return e(labels.statusFpsNoSamples)
        return e(
            labels.formatFpsLine(
                cur = NotificationReport.formatOneDecimal(fps.current),
                avg = NotificationReport.formatOneDecimal(fps.avg),
                p95 = NotificationReport.formatOneDecimal(fps.p95),
            ),
        )
    }

    private fun buildFishingBlockMarkdown(
        fish: BotStatusSnapshot.FishingOverviewView,
        labels: BotCommandLabels,
    ): String {
        val e = BotMarkdownEscaper::escapeMarkdown
        val lines = mutableListOf("### \uD83C\uDFA3 ${e(labels.statusSectionFishing)}")
        fish.today?.let { today ->
            val summary = labels.formatFishingToday(
                sessions = today.sessions,
                catches = today.catches,
                casts = today.casts,
                rateText = NotificationReport.formatOneDecimal(today.catchRatePct),
            )
            val rateSuffix = if (today.estimatedCatchesPerHour > 0.0) {
                " \u00B7 ${NotificationReport.formatOneDecimal(today.estimatedCatchesPerHour)}/h"
            } else {
                ""
            }
            lines += "- **${e(labels.statusFieldFishingToday)}**${e(labels.colonSep)}${e(summary + rateSuffix)}"
            val rarity = labels.formatFishingRarity(today.goldCount, today.purpleCount, today.normalCount, today.radiantCount)
            lines += "  - ${e(rarity)}"
        }
        fish.total?.let { total ->
            val totalStr = labels.formatFishingTotal(total.activeDays, total.totalSessions, total.totalCatches, total.radiantCount)
            lines += "- **${e(labels.statusFieldFishingTotal)}**${e(labels.colonSep)}${e(totalStr)}"
        }
        fish.latestStopReason?.takeIf(String::isNotBlank)?.let { raw ->
            val localized = labels.formatFishingStopReason(raw)
            lines += "- **${e(labels.fishFieldStopReason)}**${e(labels.colonSep)}${e(NotificationTextSanitizer.sanitizeInline(localized, 80))}"
        }
        return lines.joinToString("\n")
    }

    private fun formatStatusPlain(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
        zoneId: ZoneId,
    ): String {
        val sections = mutableListOf<String>()
        val phaseText = phaseLabel(snapshot.phase, labels)
        val profileLabel = snapshot.profileName?.takeIf(String::isNotBlank) ?: labels.statusDefaultProfile
        val modeText = modeLabel(snapshot.effectiveRunMode, labels)
        val backendText = backendLabel(snapshot.backend, labels)
        val isIdleNoRun = snapshot.phase == SessionLifecyclePhase.IDLE && snapshot.executionId == null

        val top = buildList {
            add("[${labels.statusTitlePrefix} \u00B7 $phaseText]")
            add(PLAIN_DIVIDER)
            if (isIdleNoRun) {
                add(labels.statusIdleQuote)
                add("$modeText ($backendText)")
            } else {
                add("${NotificationTextSanitizer.sanitizeInline(profileLabel, 48)} \u00B7 $modeText ($backendText)")
                snapshot.elapsedMs?.let { elapsed ->
                    add("${labels.statusElapsedLabel}${labels.colonSep}${formatDurationMs(elapsed, labels)}")
                }
            }
        }
        sections += top.joinToString("\n")

        if (!isIdleNoRun) {
            val q = snapshot.queue
            val queueLines = buildList {
                add("[${labels.statusSectionQueue}]")
                if (q.planned > 0 && q.settledPermille != null) {
                    add("${BotMarkdownEscaper.renderProgressBar(q.settledPermille)} (${q.settledCount}/${q.planned})")
                } else {
                    add(labels.statusQueueUnplanned)
                }
                val counts = buildList {
                    add("${labels.statusCountOk} ${q.succeeded}")
                    add("${labels.statusCountFailed} ${q.failed}")
                    if (q.blocked > 0) add("${labels.statusCountBlocked} ${q.blocked}")
                    if (q.skipped > 0) add("${labels.statusCountSkipped} ${q.skipped}")
                    if (q.totalRetries > 0) add("${labels.statusCountRetries} ${q.totalRetries}")
                }
                if (q.planned > 0 || q.settledCount > 0) {
                    add("\u2022 ${counts.joinToString(" \u00B7 ")}")
                }
                q.currentTaskLabel?.takeIf(String::isNotBlank)?.let { label ->
                    val idxPart = if (q.currentTaskOneBasedIndex != null && q.planned > 0) {
                        "#${q.currentTaskOneBasedIndex}/${q.planned} "
                    } else {
                        ""
                    }
                    add("\u2022 ${labels.statusFieldCurrentTask}${labels.colonSep}$idxPart${NotificationTextSanitizer.sanitizeInline(label, 60)}")
                }
                snapshot.currentTaskProgress?.let { sub ->
                    val subText = formatSubProgress(sub, labels)
                    if (subText.isNotBlank()) {
                        add("\u2022 ${labels.statusFieldSubProgress}${labels.colonSep}$subText")
                    }
                }
            }
            sections += queueLines.joinToString("\n")

            if (snapshot.tasks.isNotEmpty()) {
                val taskLines = buildList {
                    add("[${labels.statusSectionTasks}]")
                    snapshot.tasks.take(10).forEach { task ->
                        val mark = taskStatusPlainMark(task.status)
                        val meta = buildTaskMeta(task, labels)
                        val suffix = if (meta.isNotBlank()) " ($meta)" else ""
                        add("$mark ${task.planIndexOneBased}. ${NotificationTextSanitizer.sanitizeInline(task.label, 56)}$suffix")
                    }
                    if (snapshot.tasks.size > 10) {
                        add(labels.formatTaskMore(snapshot.tasks.size - 10))
                    }
                }
                sections += taskLines.joinToString("\n")
            }

            snapshot.primaryFailure?.let { failure ->
                sections += "[${labels.statusSectionFailure}]\n${NotificationTextSanitizer.sanitizeInline(failure.errorCode, 64)}"
            }
        } else {
            val last = snapshot.lastRunSummary
            val lastLines = buildList {
                add("[${labels.statusSectionLastRun}]")
                if (last == null) {
                    add(labels.statusNoLastRun)
                } else {
                    val startStr = Instant.ofEpochMilli(last.startedAtMs).atZone(zoneId).format(DATE_TIME_FMT)
                    add("\u2022 ${labels.statusFieldOutcome}${labels.colonSep}${diagnosticOutcomeLabel(last.outcome, labels)}")
                    add("\u2022 ${labels.statusFieldTimeDuration}${labels.colonSep}$startStr \u00B7 ${formatDurationMs(last.durationMs, labels)}")
                    add("\u2022 ${labels.statusFieldTaskStats}${labels.colonSep}${labels.statusCountOk} ${last.succeeded}/${last.totalTasks} \u00B7 ${labels.statusCountFailed} ${last.failed}")
                    last.fpsAvg?.let { fps ->
                        add("\u2022 ${labels.statusFieldHistoryFps}${labels.colonSep}${NotificationReport.formatOneDecimal(fps)} FPS")
                    }
                }
            }
            sections += lastLines.joinToString("\n")
        }

        if (snapshot.timingBottlenecks.isNotEmpty()) {
            val scopeTag = if (snapshot.timingBottlenecks.first().fromHistoricalRun) {
                labels.statusBottleneckLastRunTag
            } else {
                labels.statusBottleneckLiveTag
            }
            val lines = buildList {
                add("[${labels.statusSectionBottlenecks} ($scopeTag)]")
                snapshot.timingBottlenecks.forEach { item ->
                    val safeOp = NotificationTextSanitizer.sanitizeInline(item.displayOpName, 48)
                    val formatted = labels.formatBottleneckItem(
                        opName = safeOp,
                        exclMsText = NotificationReport.formatOneDecimal(item.exclMs),
                        count = item.count,
                        avgMsText = NotificationReport.formatOneDecimal(item.avgMs),
                        p95MsText = NotificationReport.formatOneDecimal(item.p95Ms),
                    )
                    add("\u2022 $formatted")
                }
            }
            sections += lines.joinToString("\n")
        }

        sections += buildString {
            append('[').append(labels.statusSectionDisplay).append("]\n")
            append("\u2022 ").append(formatDisplaySummaryText(snapshot, labels)).append('\n')
            append("\u2022 ").append(formatFrameSummaryText(snapshot, labels))
            snapshot.deviceBattery?.let { bat ->
                append("\n\u2022 ").append(labels.statusFieldBattery).append(labels.colonSep)
                    .append(labels.formatBattery(bat))
            }
        }

        snapshot.fishing?.let { fish ->
            val fishLines = buildList {
                add("[${labels.statusSectionFishing}]")
                fish.today?.let { today ->
                    add("\u2022 ${labels.statusFieldFishingToday}${labels.colonSep}${labels.formatFishingToday(today.sessions, today.catches, today.casts, NotificationReport.formatOneDecimal(today.catchRatePct))}")
                    add("  ${labels.formatFishingRarity(today.goldCount, today.purpleCount, today.normalCount, today.radiantCount)}")
                }
                fish.total?.let { total ->
                    add("\u2022 ${labels.statusFieldFishingTotal}${labels.colonSep}${labels.formatFishingTotal(total.activeDays, total.totalSessions, total.totalCatches, total.radiantCount)}")
                }
                fish.latestStopReason?.takeIf(String::isNotBlank)?.let { raw ->
                    val localized = labels.formatFishingStopReason(raw)
                    add("\u2022 ${labels.fishFieldStopReason}${labels.colonSep}${NotificationTextSanitizer.sanitizeInline(localized, 80)}")
                }
            }
            sections += fishLines.joinToString("\n")
        }

        return NotificationTextSanitizer.safeTruncateChars(
            sections.joinToString("\n\n"),
            BotMarkdownEscaper.PLAIN_MAX_CHARS,
        )
    }

    /** 严守细粒度子进度零伪造原则：`BoundedWait` 与 `Unbounded` 恒不输出百分比或假进度条。 */
    private fun formatSubProgress(progress: CurrentTaskProgress, labels: BotCommandLabels): String = when (progress) {
        is CurrentTaskProgress.Determinate -> {
            val pct = progress.percent
            val head = progress.stepLabel?.takeIf(String::isNotBlank)?.let {
                "${NotificationTextSanitizer.sanitizeInline(it, 48)} \u00B7 "
            }.orEmpty()
            val pctPart = if (pct != null) " ($pct%)" else ""
            "$head${progress.completedUnits}/${progress.totalUnits}$pctPart"
        }

        is CurrentTaskProgress.BoundedWait -> labels.formatWaitProgress(
            stage = NotificationTextSanitizer.sanitizeInline(progress.stage, 48),
            waited = formatDurationMs(progress.waitedMs, labels),
            limit = formatDurationMs(progress.timeoutMs, labels),
        )

        is CurrentTaskProgress.Unbounded -> {
            val base = labels.formatUnbounded(
                status = NotificationTextSanitizer.sanitizeInline(progress.status, 48),
                elapsed = formatDurationMs(progress.elapsedMs, labels),
            )
            val extra = progress.lastValidProgress?.takeIf(String::isNotBlank)?.let {
                " \u00B7 ${NotificationTextSanitizer.sanitizeInline(it, 48)}"
            }.orEmpty()
            base + extra
        }

        is CurrentTaskProgress.Patrol -> {
            val laps = if (progress.targetLaps != null && progress.targetLaps!! > 0) {
                "${progress.completedLaps}/${progress.targetLaps}"
            } else {
                progress.completedLaps.toString()
            }
            val cp = progress.checkpoint?.takeIf(String::isNotBlank)?.let {
                " \u00B7 ${NotificationTextSanitizer.sanitizeInline(it, 32)}"
            }.orEmpty()
            labels.formatPatrol(laps, progress.fullRoundTrips) + cp
        }

        is CurrentTaskProgress.CustomAction -> {
            val stepText = if (progress.totalSteps != null && progress.totalSteps!! > 0) {
                "${progress.currentStepOneBased}/${progress.totalSteps}"
            } else {
                "#${progress.currentStepOneBased}"
            }
            labels.formatCustomAction(
                stepText = stepText,
                kind = NotificationTextSanitizer.sanitizeInline(progress.stepKind, 32),
                inputs = progress.actualInjections,
                skipped = progress.ocrSkippedCount,
            )
        }
    }

    private fun formatDisplaySummaryText(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        if (snapshot.effectiveRunMode == RunMode.FOREGROUND || snapshot.backend == RemoteBackend.ACCESSIBILITY) {
            return labels.statusDisplayForegroundNone
        }
        val d = snapshot.display
        if (d == null) {
            return if (snapshot.privilegedState != PrivilegedServiceState.Connected) {
                "${labels.statusDisplayDisconnected} (${privilegedStateLabel(snapshot.privilegedState, labels)})"
            } else {
                privilegedStateLabel(snapshot.privilegedState, labels)
            }
        }
        val parts = buildList {
            d.displayId?.let { add("Display #$it") }
            d.resolution?.let { add(NotificationTextSanitizer.sanitizeInline(it, 24)) }
            d.readyForBusinessInput?.let { ready ->
                add(if (ready) labels.statusDisplayInputReady else labels.statusDisplayInputNotReady)
            }
            d.frameAgeMs?.let { age -> add(labels.formatFrameAge(age)) }
            d.errorCode?.takeIf(String::isNotBlank)?.let { add(NotificationTextSanitizer.sanitizeInline(it, 48)) }
        }
        return if (parts.isNotEmpty()) parts.joinToString(" \u00B7 ") else privilegedStateLabel(snapshot.privilegedState, labels)
    }

    private fun formatFrameSummaryText(
        snapshot: BotStatusSnapshot,
        labels: BotCommandLabels,
    ): String {
        val fps = snapshot.liveFps ?: return labels.statusFpsNoSamples
        return labels.formatFpsLine(
            cur = NotificationReport.formatOneDecimal(fps.current),
            avg = NotificationReport.formatOneDecimal(fps.avg),
            p95 = NotificationReport.formatOneDecimal(fps.p95),
        )
    }

    private fun buildTaskMeta(
        task: BotStatusSnapshot.TaskItemView,
        labels: BotCommandLabels,
    ): String = buildList {
        when (task.status) {
            TaskLifecycleStatus.RUNNING -> add(labels.statusTaskRunning)
            TaskLifecycleStatus.PLANNED -> add(labels.statusTaskPlanned)
            TaskLifecycleStatus.SKIPPED -> add(labels.statusCountSkipped)
            TaskLifecycleStatus.BLOCKED -> add(labels.statusCountBlocked)
            TaskLifecycleStatus.CANCELLED -> add(labels.statusCountCancelled)
            TaskLifecycleStatus.SUCCEEDED, TaskLifecycleStatus.FAILED -> Unit
        }
        task.durationMs?.takeIf { it > 0L }?.let { add(formatDurationMs(it, labels)) }
        if (task.retryCount > 0) add(labels.formatRetryTag(task.retryCount))
        task.errorCode?.takeIf(String::isNotBlank)?.let { add(NotificationTextSanitizer.sanitizeInline(it, 48)) }
    }.joinToString(" \u00B7 ")

    private fun formatDurationMs(durationMs: Long, labels: BotCommandLabels): String =
        NotificationReport.formatDurationSecs(
            durationSecs = durationMs / 1_000L,
            unitHour = labels.unitHour,
            unitMinute = labels.unitMinute,
            unitSecond = labels.unitSecond,
        )

    private fun phaseIcon(phase: SessionLifecyclePhase): String = when (phase) {
        SessionLifecyclePhase.RUNNING -> "\uD83D\uDFE2"
        SessionLifecyclePhase.PREPARING -> "\uD83D\uDFE1"
        SessionLifecyclePhase.STOPPING -> "\uD83D\uDFE0"
        SessionLifecyclePhase.ENDED -> "\uD83D\uDD35"
        SessionLifecyclePhase.IDLE -> "\u26AA"
    }

    private fun phaseLabel(phase: SessionLifecyclePhase, labels: BotCommandLabels): String = when (phase) {
        SessionLifecyclePhase.IDLE -> labels.phaseIdle
        SessionLifecyclePhase.PREPARING -> labels.phasePreparing
        SessionLifecyclePhase.RUNNING -> labels.phaseRunning
        SessionLifecyclePhase.STOPPING -> labels.phaseStopping
        SessionLifecyclePhase.ENDED -> labels.phaseEnded
    }

    private fun outcomeLabel(outcome: SessionOutcome, labels: BotCommandLabels): String = when (outcome) {
        SessionOutcome.COMPLETED -> labels.outcomeCompleted
        SessionOutcome.COMPLETED_WITH_FAILURES -> labels.outcomePartial
        SessionOutcome.FAILED -> labels.outcomeFailed
        SessionOutcome.CANCELLED -> labels.outcomeCancelled
        SessionOutcome.INTERRUPTED -> labels.outcomeInterrupted
        SessionOutcome.NOT_RUN -> labels.outcomeNotRun
        SessionOutcome.PENDING -> labels.outcomePending
    }

    private fun diagnosticOutcomeIcon(outcome: String): String = when (outcome) {
        RunDiagnosticReport.OUTCOME_OK -> "\u2705"
        RunDiagnosticReport.OUTCOME_PARTIAL -> "\u26A0\uFE0F"
        RunDiagnosticReport.OUTCOME_CANCELLED -> "\u23F9\uFE0F"
        RunDiagnosticReport.OUTCOME_NOT_RUN -> "\u26AA"
        else -> "\u274C"
    }

    private fun diagnosticOutcomeLabel(outcome: String, labels: BotCommandLabels): String = when (outcome) {
        RunDiagnosticReport.OUTCOME_OK -> labels.outcomeCompleted
        RunDiagnosticReport.OUTCOME_PARTIAL -> labels.outcomePartial
        RunDiagnosticReport.OUTCOME_CANCELLED -> labels.outcomeCancelled
        RunDiagnosticReport.OUTCOME_INTERRUPTED -> labels.outcomeInterrupted
        RunDiagnosticReport.OUTCOME_NOT_RUN -> labels.outcomeNotRun
        else -> labels.outcomeFailed
    }

    private fun modeLabel(mode: RunMode, labels: BotCommandLabels): String = when (mode) {
        RunMode.BACKGROUND -> labels.modeBackground
        RunMode.FOREGROUND -> labels.modeForeground
    }

    private fun backendLabel(backend: RemoteBackend, labels: BotCommandLabels): String = when (backend) {
        RemoteBackend.SHIZUKU -> labels.backendShizuku
        RemoteBackend.ROOT -> labels.backendRoot
        RemoteBackend.ACCESSIBILITY -> labels.backendAccessibility
    }

    private fun privilegedStateLabel(state: PrivilegedServiceState, labels: BotCommandLabels): String = when (state) {
        PrivilegedServiceState.Connected -> labels.privConnected
        PrivilegedServiceState.Connecting -> labels.privConnecting
        PrivilegedServiceState.Disconnected -> labels.privDisconnected
        PrivilegedServiceState.Died -> labels.privDied
        PrivilegedServiceState.Error -> labels.privError
    }

    private fun taskStatusIcon(status: TaskLifecycleStatus): String = when (status) {
        TaskLifecycleStatus.SUCCEEDED -> "\u2705"
        TaskLifecycleStatus.FAILED -> "\u274C"
        TaskLifecycleStatus.RUNNING -> "\u23F3"
        TaskLifecycleStatus.SKIPPED -> "\u23ED\uFE0F"
        TaskLifecycleStatus.BLOCKED -> "\u26D4"
        TaskLifecycleStatus.CANCELLED -> "\u23F9\uFE0F"
        TaskLifecycleStatus.PLANNED -> "\u25CB"
    }

    private fun taskStatusPlainMark(status: TaskLifecycleStatus): String = when (status) {
        TaskLifecycleStatus.SUCCEEDED -> "\u2713"
        TaskLifecycleStatus.FAILED -> "\u2717"
        TaskLifecycleStatus.RUNNING -> "\u25B6"
        TaskLifecycleStatus.SKIPPED -> "\u21B7"
        TaskLifecycleStatus.BLOCKED -> "!"
        TaskLifecycleStatus.CANCELLED -> "\u25A0"
        TaskLifecycleStatus.PLANNED -> "\u25CB"
    }
}
