package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/** 诊断弹窗「摘要与指标」页：展示总体结果、FPS/后端/分辨率 KPI、耗时画像、模型耗时分桶与逐任务明细 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun SummaryMetricsTab(
    report: RunDiagnosticReport,
    isLive: Boolean,
    liveMetrics: LiveRunMetricsSnapshot?,
    timeFormatter: SimpleDateFormat,
    onInspectError: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val outcomeLabel = when {
        isLive -> stringResource(R.string.diag_outcome_running)
        report.outcome == RunDiagnosticReport.OUTCOME_OK -> stringResource(R.string.diag_outcome_ok)
        report.outcome == RunDiagnosticReport.OUTCOME_FAILED -> stringResource(R.string.diag_outcome_failed)
        else -> stringResource(R.string.diag_outcome_cancelled)
    }
    val outcomeAccent = outcomeColor(report.outcome, isLive)

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.sm),
    ) {
        item(key = "hero") {
            Surface(
                shape = RoundedCornerShape(MaaTheme.style.radii.card),
                color = scheme.surfaceContainerLow,
                border = BorderStroke(MaaDesignTokens.Separator.thickness, outcomeAccent.copy(alpha = 0.45f)),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Box(
                        modifier = Modifier
                            .size(10.dp)
                            .clip(CircleShape)
                            .background(outcomeAccent),
                    )
                    Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(
                            text = outcomeLabel,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = outcomeAccent,
                        )
                        Text(
                            text = "${report.runId} · ${timeFormatter.format(Date(report.startedAtMs))}",
                            style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        RunTraceCorrelationBadges(
                            traceId = report.traceId,
                            totalRounds = report.tasks.sumOf { it.totalRounds }.takeIf { it > 0 }
                                ?: (liveMetrics?.totalRounds ?: 0),
                        )
                    }
                    Text(
                        text = formatExactDurationMs(report.durationMs),
                        style = MaterialTheme.typography.titleSmall.copy(fontFamily = FontFamily.Monospace),
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                    )
                }
            }
        }

        item(key = "kpi_grid") {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                DiagnosticKpiCard(
                    title = stringResource(R.string.diag_metric_fps_title),
                    value = stringResource(
                        R.string.diag_metric_fps_value,
                        formatOneDecimal(report.fpsAvg),
                        formatOneDecimal(report.fpsP50),
                        formatOneDecimal(report.fpsP95),
                    ),
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    DiagnosticKpiCard(
                        title = stringResource(R.string.diag_metric_backend_title),
                        value = listOf(report.backend, report.displayMode)
                            .filter(String::isNotBlank)
                            .joinToString(" / ")
                            .ifBlank { "-" },
                        modifier = Modifier.weight(1f),
                    )
                    DiagnosticKpiCard(
                        title = stringResource(R.string.diag_metric_resolution_title),
                        value = report.resolution.ifBlank { "-" },
                        subtitle = stringResource(R.string.diag_metric_insets_fmt, report.safeInsets),
                        modifier = Modifier.weight(1f),
                    )
                }
            }
        }

        val hasOpProfile = report.tasks.any {
            it.opTimings.isNotEmpty() || it.slowRounds.isNotEmpty() || it.fishingFunnel?.hasAnyEvent == true
        } || liveMetrics?.let {
            it.taskOpTimings.isNotEmpty() || it.slowRounds.isNotEmpty() ||
                it.fishingFunnel?.hasAnyEvent == true ||
                it.lastRoundTiming?.ops?.isNotEmpty() == true
        } == true
        if (hasOpProfile) {
            item(key = "op_timing_profile") {
                OperationTimingProfileCard(
                    tasks = report.tasks,
                    liveLastRound = liveMetrics?.lastRoundTiming,
                    liveTaskOpTimings = liveMetrics?.taskOpTimings.orEmpty(),
                    liveSlowRounds = liveMetrics?.slowRounds.orEmpty(),
                    liveFishingFunnel = liveMetrics?.fishingFunnel,
                    liveTotalRounds = liveMetrics?.totalRounds ?: 0,
                    traceId = report.traceId,
                )
            }
        }

        val hasModelTimings = report.tasks.any { it.modelTimings.isNotEmpty() } ||
            liveMetrics?.modelTimings?.isNotEmpty() == true
        if (hasModelTimings) {
            item(key = "model_timing_buckets") {
                ModelTimingBucketsCard(
                    tasks = report.tasks,
                    liveModelTimings = liveMetrics?.modelTimings.orEmpty(),
                )
            }
        }

        if (report.tasks.isNotEmpty()) {
            item(key = "tasks_header") {
                Text(
                    text = "${stringResource(R.string.diag_section_tasks)} (${report.tasks.size})",
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                )
            }
            itemsIndexed(report.tasks, key = { idx, t -> "${idx}_${t.taskId}" }) { _, task ->
                val isFailed = task.status == RunTaskDiagnostic.STATUS_FAILED
                val (statusLabel, fg, bg) = when (task.status) {
                    RunTaskDiagnostic.STATUS_OK -> taskStatusBadgeStyle(RunLogTaskStatus.Succeeded)
                    RunTaskDiagnostic.STATUS_FAILED -> taskStatusBadgeStyle(RunLogTaskStatus.Failed)
                    RunTaskDiagnostic.STATUS_RUNNING -> taskStatusBadgeStyle(RunLogTaskStatus.Running)
                    RunTaskDiagnostic.STATUS_PLANNED -> Triple(
                        stringResource(R.string.diag_task_status_planned),
                        scheme.onSurfaceVariant,
                        scheme.surfaceContainerHighest,
                    )
                    else -> taskStatusBadgeStyle(RunLogTaskStatus.Interrupted)
                }
                MaaCard(
                    modifier = Modifier
                        .fillMaxWidth()
                        .then(
                            if (isFailed) {
                                Modifier.clickable(onClick = onInspectError)
                            } else {
                                Modifier
                            },
                        ),
                    contentPadding = PaddingValues(MaaDesignTokens.Spacing.sm),
                ) {
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = task.label.ifBlank { task.taskId },
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f),
                            )
                            TaskInlineBadge(label = statusLabel, contentColor = fg, containerColor = bg)
                            Text(
                                text = formatExactDurationMs(task.durationMs),
                                style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            if (task.group.isNotBlank()) {
                                TaskInlineBadge(
                                    label = task.group,
                                    contentColor = scheme.onSurfaceVariant,
                                    containerColor = scheme.surfaceContainerHigh,
                                )
                            }
                            TaskInlineBadge(
                                label = stringResource(R.string.diag_task_steps_fmt, task.stepCount),
                                contentColor = scheme.onSurfaceVariant,
                                containerColor = scheme.surfaceContainerHigh,
                                monospace = true,
                            )
                            task.errorCode?.takeIf(String::isNotBlank)?.let { code ->
                                TaskInlineBadge(
                                    label = code,
                                    contentColor = scheme.onErrorContainer,
                                    containerColor = scheme.errorContainer,
                                    monospace = true,
                                )
                            }
                            task.routeTimingCounters.entries.filter { (key, _) ->
                                key.endsWith("_ms") && !key.endsWith("_max_ms")
                            }.forEach { (key, value) ->
                                Text(
                                    text = "${key.removeSuffix("_ms")}: ${value.toLong()} ms",
                                    style = MaterialTheme.typography.bodySmall,
                                )
                            }
                            task.counters.entries.take(6).forEach { (k, v) ->
                                val num = if (v == v.toLong().toDouble()) v.toLong().toString() else formatOneDecimal(v)
                                TaskInlineBadge(
                                    label = "$k=$num",
                                    contentColor = MaaTheme.palette.info.content,
                                    containerColor = MaaTheme.palette.info.container,
                                    monospace = true,
                                )
                            }
                            task.matchScores.entries.take(4).forEach { (k, v) ->
                                TaskInlineBadge(
                                    label = "$k=${String.format(Locale.ROOT, "%.2f", v)}",
                                    contentColor = MaaTheme.palette.success.content,
                                    containerColor = MaaTheme.palette.success.container,
                                    monospace = true,
                                )
                            }
                        }
                    }
                }
            }
        }
    }
}

/** 诊断关键指标卡片：单行标题 + 等宽主值 + 可选副标题 */
@Composable
internal fun DiagnosticKpiCard(
    title: String,
    value: String,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
) {
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(3.dp),
        ) {
            Text(
                text = title,
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = value,
                style = MaterialTheme.typography.bodyMedium.copy(
                    fontFamily = FontFamily.Monospace,
                    fontWeight = FontWeight.SemiBold,
                ),
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            if (subtitle != null) {
                Text(
                    text = subtitle,
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontSize = 10.sp,
                    ),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}
