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
import com.aliothmoon.maafw.runner.AppLogLevelFilter
import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.formatDiagnosticTailRedactedJsonl
import com.aliothmoon.maafw.runner.formatEntriesRedactedJsonl
import com.aliothmoon.maafw.runner.inferEntryTaskNames
import com.aliothmoon.maafw.runner.inferPlainLineSeverity
import com.aliothmoon.maafw.runner.isErrorLevel
import com.aliothmoon.maafw.runner.matches
import com.aliothmoon.maafw.runner.redactLogText
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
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
    var severityFilterName by rememberSaveable { mutableStateOf(LogSeverityFilter.ALL.name) }
    val severityFilter = runCatching { LogSeverityFilter.valueOf(severityFilterName) }
        .getOrDefault(LogSeverityFilter.ALL)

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
    val metricTotal = remember(useLiveEntries, runLog, report) {
        if (useLiveEntries) runLog.all.size else report.recentLogs.size + report.stderrTail.size
    }
    val metricErrors = remember(useLiveEntries, runLog, report) {
        if (useLiveEntries) {
            runLog.all.count { it.kind.isErrorLevel() }
        } else {
            report.recentLogs.count { inferPlainLineSeverity(it) == AppLogLevelFilter.ERROR } + report.stderrTail.size
        }
    }
    val metricWarns = remember(useLiveEntries, runLog, report) {
        if (useLiveEntries) {
            runLog.all.count { it.kind == RunLogKind.Warning }
        } else {
            report.recentLogs.count { inferPlainLineSeverity(it) == AppLogLevelFilter.WARN }
        }
    }
    val metricDropped = if (useLiveEntries) runLog.omittedRaw else 0L

    val filteredRecentLogs = remember(report.recentLogs, severityFilter) {
        when (severityFilter) {
            LogSeverityFilter.ERROR -> report.recentLogs.filter { inferPlainLineSeverity(it) == AppLogLevelFilter.ERROR }
            LogSeverityFilter.WARN -> report.recentLogs.filter { inferPlainLineSeverity(it) == AppLogLevelFilter.WARN }
            else -> report.recentLogs
        }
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
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.log_console_severity_all),
                        selected = severityFilter == LogSeverityFilter.ALL,
                        onClick = { severityFilterName = LogSeverityFilter.ALL.name },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.log_console_severity_error, metricErrors),
                        selected = severityFilter == LogSeverityFilter.ERROR,
                        onClick = {
                            severityFilterName = if (severityFilter == LogSeverityFilter.ERROR) {
                                LogSeverityFilter.ALL.name
                            } else {
                                LogSeverityFilter.ERROR.name
                            }
                        },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.log_console_severity_warn, metricWarns),
                        selected = severityFilter == LogSeverityFilter.WARN,
                        onClick = {
                            severityFilterName = if (severityFilter == LogSeverityFilter.WARN) {
                                LogSeverityFilter.ALL.name
                            } else {
                                LogSeverityFilter.WARN.name
                            }
                        },
                    )
                }
            }
        }

        item(key = "copy_bar") {
            val hasCopyableJsonl = when (severityFilter) {
                LogSeverityFilter.ERROR -> metricErrors > 0
                LogSeverityFilter.WARN -> metricWarns > 0
                else -> metricTotal > 0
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
                            val entries = runLog.all.filter { severityFilter.matches(it.kind) }
                            formatEntriesRedactedJsonl(
                                entries = entries,
                                textOf = { it.text.resolve(context) },
                                taskByEntryId = taskByEntryId,
                            )
                        } else {
                            formatDiagnosticTailRedactedJsonl(
                                recentLogs = filteredRecentLogs,
                                stderrTail = if (severityFilter == LogSeverityFilter.WARN) emptyList() else report.stderrTail,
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
                title = "${stringResource(R.string.diag_section_recent_logs)} (${filteredRecentLogs.size}/${report.recentLogs.size})",
                collapsible = true,
                initiallyExpanded = failedTasks.isNotEmpty() || severityFilter != LogSeverityFilter.ALL,
            ) {
                val scrubbedText = remember(filteredRecentLogs) {
                    filteredRecentLogs.takeLast(60).joinToString("\n") { redactLogText(it) }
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

        if (report.stderrTail.isNotEmpty() && severityFilter != LogSeverityFilter.WARN) {
            item(key = "stderr_tail") {
                MaaCard(
                    title = "${stringResource(R.string.diag_section_stderr)} (${report.stderrTail.size})",
                    collapsible = true,
                    initiallyExpanded = severityFilter == LogSeverityFilter.ERROR,
                ) {
                    val scrubbedStderr = remember(report.stderrTail) {
                        report.stderrTail.takeLast(60).joinToString("\n") { redactLogText(it) }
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
    }
}
