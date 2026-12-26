package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CheckCircleOutline
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.DataObject
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.Lightbulb
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.RunLogFilterState
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.filterDiagnosticTailLines
import com.aliothmoon.maafw.runner.filterRunLogEntries
import com.aliothmoon.maafw.runner.formatDiagnosticTailRedactedJsonl
import com.aliothmoon.maafw.runner.formatEntriesRedactedJsonl
import com.aliothmoon.maafw.runner.inferEntryTaskNames
import com.aliothmoon.maafw.runner.isErrorLevel
import com.aliothmoon.maafw.runner.redactLogText
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.logs.LogConsoleBar
import kotlinx.coroutines.delay

/** 诊断弹窗「错误与日志」页：按级别筛选错误/警告、展示失败任务诊断卡与排查建议，并支持复制脱敏摘要/JSONL */
@Composable
internal fun ErrorsAndLogsTab(
    report: RunDiagnosticReport?,
    runLog: RunLogSnapshot,
    isLiveReport: Boolean,
    focusTaskId: String?,
    onCopyRedacted: (String) -> Unit,
) {
    val context = LocalContext.current
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    var copied by remember { mutableStateOf(false) }
    var copiedJsonl by remember { mutableStateOf(false) }
    var filterState by rememberSaveable(stateSaver = RunLogFilterStateSaver) {
        mutableStateOf(RunLogFilterState())
    }

    LaunchedEffect(copied) {
        if (copied) {
            delay(1_800L)
            copied = false
        }
    }
    LaunchedEffect(copiedJsonl) {
        if (copiedJsonl) {
            delay(1_800L)
            copiedJsonl = false
        }
    }

    if (report == null) {
        MaaEmptyState(
            icon = Icons.Outlined.CheckCircleOutline,
            title = stringResource(R.string.diag_errors_none_title),
            hint = stringResource(R.string.diag_errors_none_hint),
            modifier = Modifier.fillMaxSize(),
        )
        return
    }

    val useLiveEntries = isLiveReport && runLog.all.isNotEmpty()
    val tailFilterResult = remember(report.recentLogs, report.stderrTail, report.agentDiagTail, filterState) {
        filterDiagnosticTailLines(
            recentLogs = report.recentLogs,
            stderrTail = report.stderrTail,
            agentDiagTail = report.agentDiagTail,
            state = filterState,
        )
    }
    val liveFilterResult = remember(useLiveEntries, runLog.all, filterState, context) {
        if (!useLiveEntries) {
            null
        } else {
            filterRunLogEntries(
                entries = runLog.all,
                state = filterState,
                textOf = { it.text.resolve(context) },
            )
        }
    }
    val liveFilteredEntries = liveFilterResult?.entries.orEmpty()
    val metricTotal = if (useLiveEntries) runLog.all.size else tailFilterResult.totalCount
    val metricErrors = remember(useLiveEntries, runLog.all, tailFilterResult.errorCount) {
        if (useLiveEntries) {
            runLog.all.count { it.kind.isErrorLevel() }
        } else {
            tailFilterResult.errorCount
        }
    }
    val metricWarns = remember(useLiveEntries, runLog.all, tailFilterResult.warnCount) {
        if (useLiveEntries) {
            runLog.all.count { it.kind == RunLogKind.Warning }
        } else {
            tailFilterResult.warnCount
        }
    }
    val metricDropped = if (useLiveEntries) {
        runLog.omittedRaw
    } else {
        (report.appLogDropped ?: 0L) + (report.droppedNonCriticalLogs ?: 0L)
    }

    val failedTasks = remember(report, focusTaskId) {
        val raw = report.tasks.filter {
            it.status == RunTaskDiagnostic.STATUS_FAILED || !it.errorCode.isNullOrBlank()
        }
        if (focusTaskId.isNullOrBlank()) {
            raw
        } else {
            raw.sortedByDescending { it.taskId == focusTaskId || it.label == focusTaskId }
        }
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.sm),
    ) {
        item(key = "metrics_and_filter") {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    TaskInlineBadge(
                        label = stringResource(R.string.log_console_diag_metric_total, metricTotal),
                        contentColor = scheme.onSurfaceVariant,
                        containerColor = scheme.surfaceContainerHighest,
                        monospace = true,
                    )
                    TaskInlineBadge(
                        label = stringResource(R.string.log_console_diag_metric_error, metricErrors),
                        contentColor = if (metricErrors > 0) scheme.onErrorContainer else scheme.onSurfaceVariant,
                        containerColor = if (metricErrors > 0) scheme.errorContainer else scheme.surfaceContainerHighest,
                        monospace = true,
                    )
                    TaskInlineBadge(
                        label = stringResource(R.string.log_console_diag_metric_warn, metricWarns),
                        contentColor = if (metricWarns > 0) palette.warning.content else scheme.onSurfaceVariant,
                        containerColor = if (metricWarns > 0) palette.warning.container else scheme.surfaceContainerHighest,
                        monospace = true,
                    )
                    TaskInlineBadge(
                        label = stringResource(R.string.log_console_diag_metric_dropped, metricDropped),
                        contentColor = if (metricDropped > 0L) palette.warning.content else scheme.onSurfaceVariant,
                        containerColor = if (metricDropped > 0L) palette.warning.container else scheme.surfaceContainerHighest,
                        monospace = true,
                    )
                }
                LogConsoleBar(
                    state = filterState,
                    onStateChange = { updated -> filterState = updated },
                    matchedCount = liveFilterResult?.entries?.size ?: tailFilterResult.allLines.size,
                    totalCount = liveFilterResult?.totalCount ?: tailFilterResult.totalCount,
                    debugCount = liveFilterResult?.debugCount ?: tailFilterResult.debugCount,
                    infoCount = liveFilterResult?.infoCount ?: tailFilterResult.infoCount,
                    successCount = liveFilterResult?.successCount ?: tailFilterResult.successCount,
                    warnCount = liveFilterResult?.warnCount ?: tailFilterResult.warnCount,
                    errorCount = liveFilterResult?.errorCount ?: tailFilterResult.errorCount,
                    channelCounts = liveFilterResult?.channelCounts ?: tailFilterResult.channelCounts,
                    regexError = liveFilterResult?.regexError ?: tailFilterResult.regexError,
                    errorJumpIndex = 0,
                    errorJumpTotal = 0,
                    onPrevError = {},
                    onNextError = {},
                    onCopyRedactedText = {},
                    showExtendedSeverities = false,
                    showDensityAndTimestamp = false,
                    showCopyActions = false,
                )
            }
        }

        item(key = "copy_bar") {
            val hasCopyableJsonl = if (useLiveEntries) {
                liveFilteredEntries.isNotEmpty() || tailFilterResult.agentDiagTail.isNotEmpty()
            } else {
                tailFilterResult.allLines.isNotEmpty()
            }
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs, Alignment.End),
            ) {
                FilledTonalButton(
                    onClick = {
                        val jsonl = if (useLiveEntries) {
                            val taskByEntryId = inferEntryTaskNames(runLog.all)
                            val livePart = formatEntriesRedactedJsonl(
                                entries = liveFilteredEntries,
                                textOf = { it.text.resolve(context) },
                                taskByEntryId = taskByEntryId,
                            )
                            val agentDiagPart = formatDiagnosticTailRedactedJsonl(
                                recentLogs = emptyList(),
                                stderrTail = emptyList(),
                                agentDiagTail = tailFilterResult.agentDiagTail,
                            )
                            listOf(livePart, agentDiagPart)
                                .filter(String::isNotBlank)
                                .joinToString("\n")
                        } else {
                            formatDiagnosticTailRedactedJsonl(
                                recentLogs = tailFilterResult.recentLogs,
                                stderrTail = tailFilterResult.stderrTail,
                                agentDiagTail = tailFilterResult.agentDiagTail,
                            )
                        }
                        onCopyRedacted(jsonl)
                        copiedJsonl = true
                    },
                    enabled = hasCopyableJsonl,
                ) {
                    Icon(
                        imageVector = if (copiedJsonl) Icons.Outlined.Check else Icons.Outlined.DataObject,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = stringResource(
                            if (copiedJsonl) R.string.log_console_copied else R.string.log_console_copy_jsonl,
                        ),
                    )
                }
                FilledTonalButton(
                    onClick = {
                        onCopyRedacted(redactLogText(RunDiagnosticsStore.formatRedactedTextSummary(report)))
                        copied = true
                    },
                ) {
                    Icon(
                        imageVector = if (copied) Icons.Outlined.Check else Icons.Outlined.ContentCopy,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Spacer(Modifier.width(6.dp))
                    Text(
                        text = stringResource(
                            if (copied) R.string.diag_copied_redacted else R.string.diag_copy_redacted,
                        ),
                    )
                }
            }
        }

        if (failedTasks.isEmpty()) {
            item(key = "no_errors") {
                Surface(
                    shape = RoundedCornerShape(MaaTheme.style.radii.card),
                    color = MaaTheme.palette.success.container.copy(alpha = 0.5f),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.CheckCircleOutline,
                            contentDescription = null,
                            tint = MaaTheme.palette.success.content,
                        )
                        Column {
                            Text(
                                text = stringResource(R.string.diag_errors_none_title),
                                style = MaterialTheme.typography.titleSmall,
                                color = MaaTheme.palette.success.content,
                            )
                            Text(
                                text = stringResource(R.string.diag_errors_none_hint),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        } else {
            itemsIndexed(failedTasks, key = { idx, t -> "err_${idx}_${t.taskId}" }) { _, task ->
                val hintKind = RunDiagnosticsStore.classifyErrorHint(
                    errorCode = task.errorCode,
                    errorMessage = task.errorMessage,
                    failureNode = task.failureNode,
                )
                val highlighted = !focusTaskId.isNullOrBlank() &&
                    (task.taskId == focusTaskId || task.label == focusTaskId)
                Surface(
                    shape = RoundedCornerShape(MaaTheme.style.radii.card),
                    color = scheme.errorContainer.copy(alpha = if (highlighted) 0.55f else 0.35f),
                    border = BorderStroke(
                        if (highlighted) 1.dp else MaaDesignTokens.Separator.thickness,
                        scheme.error.copy(alpha = if (highlighted) 0.8f else 0.45f),
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.ErrorOutline,
                                contentDescription = null,
                                tint = scheme.error,
                                modifier = Modifier.size(18.dp),
                            )
                            Text(
                                text = task.label.ifBlank { task.taskId },
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onErrorContainer,
                                modifier = Modifier.weight(1f),
                            )
                            task.errorCode?.takeIf(String::isNotBlank)?.let { code ->
                                TaskInlineBadge(
                                    label = stringResource(R.string.diag_error_code_fmt, code),
                                    contentColor = scheme.onError,
                                    containerColor = scheme.error,
                                    monospace = true,
                                )
                            }
                        }
                        if (!task.failureNode.isNullOrBlank()) {
                            Text(
                                text = stringResource(
                                    R.string.diag_error_node_fmt,
                                    task.failureNode,
                                    task.failureStage ?: "unknown",
                                ),
                                style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                                color = scheme.onErrorContainer.copy(alpha = 0.88f),
                            )
                        }
                        task.errorMessage?.takeIf(String::isNotBlank)?.let { rawMsg ->
                            Text(
                                text = redactLogText(rawMsg),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onErrorContainer,
                            )
                        }
                        Surface(
                            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
                            color = scheme.surface.copy(alpha = 0.85f),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Row(
                                modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalAlignment = Alignment.Top,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.Lightbulb,
                                    contentDescription = null,
                                    tint = MaaTheme.palette.warning.content,
                                    modifier = Modifier.size(16.dp),
                                )
                                Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                    Text(
                                        text = stringResource(R.string.diag_error_hint_label),
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = FontWeight.SemiBold,
                                        color = MaaTheme.palette.warning.content,
                                    )
                                    Text(
                                        text = errorHintText(hintKind),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = scheme.onSurface,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        item(key = "recent_logs") {
            MaaCard(
                title = "${stringResource(R.string.diag_section_recent_logs)} (${tailFilterResult.recentLogs.size}/${report.recentLogs.size})",
                collapsible = true,
                initiallyExpanded = failedTasks.isNotEmpty() || filterState.hasActiveFilter,
                revealToken = filterState.takeIf { it.hasActiveFilter },
            ) {
                val scrubbedText = remember(tailFilterResult.recentLogs) {
                    tailFilterResult.recentLogs.takeLast(60).joinToString("\n") { redactLogText(it) }
                }
                Text(
                    text = scrubbedText.ifBlank {
                        stringResource(
                            if (report.recentLogs.isEmpty()) R.string.diag_logs_empty else R.string.log_console_filter_empty,
                        )
                    },
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        lineHeight = 16.sp,
                    ),
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        if (tailFilterResult.stderrTail.isNotEmpty()) {
            item(key = "stderr_tail") {
                MaaCard(
                    title = "${stringResource(R.string.diag_section_stderr)} (${tailFilterResult.stderrTail.size}/${report.stderrTail.size})",
                    collapsible = true,
                    initiallyExpanded = filterState.severity == LogSeverityFilter.ERROR || filterState.hasActiveFilter,
                    revealToken = filterState.takeIf { it.hasActiveFilter },
                ) {
                    val scrubbedStderr = remember(tailFilterResult.stderrTail) {
                        tailFilterResult.stderrTail.takeLast(60).joinToString("\n") { redactLogText(it) }
                    }
                    Text(
                        text = scrubbedStderr,
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            lineHeight = 16.sp,
                        ),
                        color = scheme.error,
                    )
                }
            }
        }

        if (tailFilterResult.agentDiagTail.isNotEmpty()) {
            item(key = "agent_diag_tail") {
                MaaCard(
                    title = "${stringResource(R.string.diag_section_agent_diag)} (${tailFilterResult.agentDiagTail.size}/${report.agentDiagTail.size})",
                    collapsible = true,
                    initiallyExpanded = failedTasks.isNotEmpty() || filterState.hasActiveFilter,
                    revealToken = filterState.takeIf { it.hasActiveFilter },
                ) {
                    val scrubbedAgentDiag = remember(tailFilterResult.agentDiagTail) {
                        tailFilterResult.agentDiagTail.takeLast(60).joinToString("\n") { redactLogText(it) }
                    }
                    Text(
                        text = scrubbedAgentDiag,
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            lineHeight = 16.sp,
                        ),
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}
