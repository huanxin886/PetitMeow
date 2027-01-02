package com.aliothmoon.maafw.ui.tasks

import android.content.ClipData
import android.content.ClipboardManager
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CheckCircleOutline
import androidx.compose.material.icons.outlined.FileUpload
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.diagnostics.DiagnosticAction
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.runner.groupRunLog
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.telemetry.AgentDiagTailBus
import com.aliothmoon.maafw.telemetry.ErrorHintKind
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.telemetry.SnapshotItem
import com.aliothmoon.maafw.telemetry.TelemetryScrubber
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.PetitHelpButton
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlinx.coroutines.withContext

internal const val DIAG_TAB_SUMMARY = 0
internal const val DIAG_TAB_ERRORS = 1
internal const val DIAG_TAB_SCREENSHOTS = 2

/**
 * 应用内结构化错误与调试诊断弹窗（Modal Sheet）：
 * - 摘要与指标：耗时、FPS 均值/P50/P95、后端与分辨率、逐任务明细（见 [SummaryMetricsTab]）
 * - 错误与日志：精确 error_code、脱敏错误原因、上下文排查建议、一键复制脱敏摘要/JSONL（见 [ErrorsAndLogsTab]）
 * - 脱敏截图画廊：`debug/runs/`、`on_error/`、`debug/inspect/` 双指缩放预览（见 [MaskedScreenshotsTab]）
 * - 底部一键导出离线调试 ZIP
 */
@Composable
fun RunDiagnosticsSheet(
    liveMetrics: LiveRunMetricsSnapshot,
    runLog: RunLogSnapshot,
    running: Boolean,
    onExportLogs: () -> Unit,
    onDismiss: () -> Unit,
    initialTab: Int = DIAG_TAB_SUMMARY,
    focusTaskId: String? = null,
    onIntent: (SessionIntent) -> Unit = {},
    onJumpSettingAnchor: (String) -> Unit = {},
    onOpenTaskOptions: (String) -> Unit = {},
) {
    val context = LocalContext.current
    var selectedTab by rememberSaveable { mutableIntStateOf(initialTab.coerceIn(0, 2)) }
    var refreshNonce by remember { mutableIntStateOf(0) }
    var loading by remember { mutableStateOf(true) }
    var reports by remember { mutableStateOf<List<RunDiagnosticReport>>(emptyList()) }
    var snapshots by remember { mutableStateOf<List<SnapshotItem>>(emptyList()) }
    var selectedRunId by rememberSaveable { mutableStateOf<String?>(null) }
    var previewSnapshot by remember { mutableStateOf<SnapshotItem?>(null) }

    LaunchedEffect(refreshNonce, running) {
        loading = true
        val loaded = withContext(MaaDispatchers.IO) {
            val store = RunDiagnosticsStore.defaultOrNull()
            val list = store?.listReports().orEmpty()
            val shots = runCatching {
                store?.scanAvailableSnapshots(
                    logDir = AppPaths.LOG_DIR,
                    piRoot = File(AppPaths.ROOT, AppFiles.PI_DIR),
                ).orEmpty()
            }.getOrDefault(emptyList())
            list to shots
        }
        reports = loaded.first
        snapshots = loaded.second
        if (selectedRunId != null && selectedRunId != LIVE_RUN_KEY && reports.none { it.runId == selectedRunId }) {
            selectedRunId = null
        }
        loading = false
    }

    val liveFallbackReport = rememberLiveFallbackReport(liveMetrics, runLog, running)
    val showLiveOption = running || liveMetrics.hasMetrics || runLog.all.isNotEmpty()
    val activeReport: RunDiagnosticReport? = when {
        selectedRunId == LIVE_RUN_KEY -> liveFallbackReport
        selectedRunId != null -> reports.firstOrNull { it.runId == selectedRunId } ?: reports.firstOrNull()
        running -> liveFallbackReport
        reports.isNotEmpty() -> reports.first()
        showLiveOption -> liveFallbackReport
        else -> null
    }
    val timeFormatter = remember { SimpleDateFormat("MM-dd HH:mm:ss", Locale.US) }

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaSheetHeader(
                    title = stringResource(R.string.diag_sheet_title),
                    onClose = onDismiss,
                    trailing = { PetitHelpButton(workbenchId = "diagnostics") },
                )
            }

            // 标签页切换与刷新操作栏
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Row(
                    modifier = Modifier
                        .weight(1f)
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.diag_tab_summary),
                        selected = selectedTab == DIAG_TAB_SUMMARY,
                        onClick = { selectedTab = DIAG_TAB_SUMMARY },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.diag_tab_errors),
                        selected = selectedTab == DIAG_TAB_ERRORS,
                        onClick = { selectedTab = DIAG_TAB_ERRORS },
                    )
                    val shotTabLabel = if (snapshots.isNotEmpty()) {
                        "${stringResource(R.string.diag_tab_screenshots)} (${snapshots.size})"
                    } else {
                        stringResource(R.string.diag_tab_screenshots)
                    }
                    MaaChoiceChip(
                        label = shotTabLabel,
                        selected = selectedTab == DIAG_TAB_SCREENSHOTS,
                        onClick = { selectedTab = DIAG_TAB_SCREENSHOTS },
                    )
                }
                IconButton(
                    onClick = { refreshNonce++ },
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Refresh,
                        contentDescription = stringResource(R.string.diag_refresh),
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            // 多份运行报告并存时的场次选择条（摘要页与错误日志页复用）
            if (selectedTab != DIAG_TAB_SCREENSHOTS && (reports.size > 1 || (showLiveOption && reports.isNotEmpty()))) {
                LazyRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    if (showLiveOption) {
                        val isSelected = selectedRunId == LIVE_RUN_KEY || (selectedRunId == null && running)
                        item(key = LIVE_RUN_KEY) {
                            MaaChoiceChip(
                                label = stringResource(R.string.diag_run_live),
                                selected = isSelected,
                                onClick = { selectedRunId = LIVE_RUN_KEY },
                            )
                        }
                    }
                    items(reports.take(12), key = { it.runId }) { report ->
                        val isSelected = selectedRunId == report.runId ||
                            (selectedRunId == null && !running && reports.firstOrNull()?.runId == report.runId)
                        val stamp = timeFormatter.format(Date(report.startedAtMs))
                        val dotColor = outcomeColor(report.outcome, isRunning = false)
                        MaaChoiceChip(
                            label = stamp,
                            selected = isSelected,
                            onClick = { selectedRunId = report.runId },
                            leading = {
                                Box(
                                    modifier = Modifier
                                        .size(6.dp)
                                        .clip(CircleShape)
                                        .background(dotColor),
                                )
                            },
                        )
                    }
                }
            }

            Box(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
            ) {
                when {
                    loading && reports.isEmpty() && snapshots.isEmpty() && !showLiveOption -> {
                        Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                            CircularProgressIndicator()
                        }
                    }

                    selectedTab == DIAG_TAB_SUMMARY -> {
                        if (activeReport == null) {
                            MaaEmptyState(
                                icon = Icons.Outlined.CheckCircleOutline,
                                title = stringResource(R.string.diag_empty_runs_title),
                                hint = stringResource(R.string.diag_empty_runs_hint),
                                modifier = Modifier.fillMaxSize(),
                            )
                        } else {
                            val isLiveSelected = activeReport === liveFallbackReport
                            SummaryMetricsTab(
                                report = activeReport,
                                isLive = running && isLiveSelected,
                                liveMetrics = if (isLiveSelected) liveMetrics else null,
                                timeFormatter = timeFormatter,
                                onInspectError = { selectedTab = DIAG_TAB_ERRORS },
                            )
                        }
                    }

                    selectedTab == DIAG_TAB_ERRORS -> {
                        val isEnglish = AppLocales.currentProjectTag().equals("en", ignoreCase = true)
                        ErrorsAndLogsTab(
                            report = activeReport,
                            runLog = runLog,
                            isLiveReport = activeReport === liveFallbackReport,
                            focusTaskId = focusTaskId,
                            onCopyRedacted = { text ->
                                context.getSystemService(ClipboardManager::class.java)
                                    ?.setPrimaryClip(ClipData.newPlainText("PetitMeow Diagnostics", text))
                            },
                            onExecuteAction = { action, task, target, docSlug ->
                                dispatchDiagnosticAction(
                                    context = context,
                                    action = action,
                                    task = task,
                                    actionTarget = target,
                                    docSlug = docSlug,
                                    isEnglish = isEnglish,
                                    onIntent = onIntent,
                                    onJumpSettingAnchor = onJumpSettingAnchor,
                                    onOpenTaskOptions = onOpenTaskOptions,
                                    onExportLogs = onExportLogs,
                                    onDismissSheet = onDismiss,
                                )
                            },
                            onOpenOfficialDoc = { docSlug, code, en ->
                                openOfficialErrorGuide(
                                    context = context,
                                    docSlug = docSlug,
                                    errorCode = code,
                                    isEnglish = en,
                                )
                            },
                        )
                    }

                    else -> {
                        MaskedScreenshotsTab(
                            snapshots = snapshots,
                            timeFormatter = timeFormatter,
                            onOpenPreview = { previewSnapshot = it },
                        )
                    }
                }
            }

            HorizontalDivider(
                thickness = MaaDesignTokens.Separator.thickness,
                color = MaterialTheme.colorScheme.outline,
            )
            MaaButton(
                onClick = onExportLogs,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = MaaDesignTokens.Spacing.xs, bottom = MaaDesignTokens.Spacing.lg),
            ) {
                Icon(
                    imageVector = Icons.Outlined.FileUpload,
                    contentDescription = null,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                )
                Spacer(Modifier.width(MaaDesignTokens.Spacing.xs))
                Text(stringResource(R.string.diag_export_zip_button))
            }
        }
    }

    previewSnapshot?.let { item ->
        PinchZoomSnapshotDialog(
            item = item,
            timeFormatter = timeFormatter,
            onDismiss = { previewSnapshot = null },
        )
    }
}

/** 从实时运行指标与内存日志拼装兜底诊断报告，供尚未落盘或进行中的场次直接检视 */
@Composable
private fun rememberLiveFallbackReport(
    liveMetrics: LiveRunMetricsSnapshot,
    runLog: RunLogSnapshot,
    running: Boolean,
): RunDiagnosticReport {
    val renderedProgress = runLog.progress.takeLast(60).map { entry ->
        "[${entry.kind.name}] ${TelemetryScrubber.scrubText(entry.text.asString())}"
    }
    val renderedStderr = runLog.all
        .filter { it.kind == RunLogKind.AgentError }
        .takeLast(40)
        .map { entry -> TelemetryScrubber.scrubText(entry.text.asString()) }
    val renderedAgentDiag = AgentDiagTailBus.snapshotLines(liveMetrics.runId)
        .map { line -> TelemetryScrubber.scrubText(line) }

    val groups = remember(runLog.progress) { groupRunLog(runLog.progress) }
    val taskRows = groups.mapIndexedNotNull { idx, grp ->
        val title = grp.title ?: return@mapIndexedNotNull null
        val isLast = idx == groups.lastIndex
        val st = grp.status(running = running, isLast = isLast)
        val statusWire = when (st) {
            RunLogTaskStatus.Succeeded -> RunTaskDiagnostic.STATUS_OK
            RunLogTaskStatus.Failed -> RunTaskDiagnostic.STATUS_FAILED
            RunLogTaskStatus.Running -> RunTaskDiagnostic.STATUS_RUNNING
            RunLogTaskStatus.Interrupted -> RunTaskDiagnostic.STATUS_CANCELLED
        }
        val errLine = grp.lines.lastOrNull { it.kind == RunLogKind.Error }?.text?.asString()
        RunTaskDiagnostic(
            taskId = if (isLast && !liveMetrics.activeTaskName.isNullOrBlank()) {
                liveMetrics.activeTaskName
            } else {
                title
            },
            label = title,
            status = statusWire,
            durationMs = grp.elapsedMillis ?: 0L,
            stepCount = if (isLast) liveMetrics.stepCount else 0,
            counters = if (isLast) liveMetrics.counters else emptyMap(),
            routeTimingCounters = if (isLast) liveMetrics.routeTimingCounters else emptyMap(),
            matchScores = if (isLast) liveMetrics.matchScores else emptyMap(),
            errorCode = if (st == RunLogTaskStatus.Failed && isLast) liveMetrics.errorCode else null,
            errorMessage = errLine?.let { TelemetryScrubber.scrubText(it) },
            opTimings = if (isLast) liveMetrics.taskOpTimings else emptyList(),
            modelTimings = if (isLast) liveMetrics.modelTimings.map { it.toSummary() } else emptyList(),
            slowRounds = if (isLast) liveMetrics.slowRounds else emptyList(),
            fishingFunnel = if (isLast) liveMetrics.fishingFunnel else null,
            totalRounds = if (isLast) liveMetrics.totalRounds else 0,
        )
    }

    val hasFailed = taskRows.any { it.status == RunTaskDiagnostic.STATUS_FAILED } ||
        runLog.progress.any { it.kind == RunLogKind.Error }
    val started = liveMetrics.startedAtMs.takeIf { it > 0L }
        ?: runLog.all.firstOrNull()?.atMillis
        ?: System.currentTimeMillis()
    val ended = if (running) System.currentTimeMillis() else {
        maxOf(liveMetrics.updatedAtMs, runLog.all.lastOrNull()?.atMillis ?: started)
    }

    return RunDiagnosticReport(
        runId = liveMetrics.runId ?: LIVE_RUN_KEY,
        startedAtMs = started,
        durationMs = (ended - started).coerceAtLeast(0L),
        outcome = if (hasFailed) RunDiagnosticReport.OUTCOME_FAILED else RunDiagnosticReport.OUTCOME_OK,
        fpsAvg = liveMetrics.fps.avg,
        fpsP50 = liveMetrics.fps.p50,
        fpsP95 = liveMetrics.fps.p95,
        tasks = taskRows,
        recentLogs = renderedProgress,
        stderrTail = renderedStderr,
        agentDiagTail = renderedAgentDiag,
        traceId = liveMetrics.traceId,
        spanId = liveMetrics.spanId,
    )
}

/** 按运行结果状态映射对应语义色 */
@Composable
internal fun outcomeColor(outcome: String, isRunning: Boolean): Color {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    return when {
        isRunning -> palette.info.content
        outcome == RunDiagnosticReport.OUTCOME_OK -> palette.success.content
        outcome == RunDiagnosticReport.OUTCOME_FAILED ||
            outcome == RunDiagnosticReport.OUTCOME_PARTIAL -> scheme.error
        else -> palette.warning.content
    }
}

/** 按错误分类映射本地化排查建议文案 */
@Composable
internal fun errorHintText(kind: ErrorHintKind): String = when (kind) {
    ErrorHintKind.DISPLAY_TARGET_DRIFTED -> stringResource(R.string.diag_hint_vd_drifted)
    ErrorHintKind.VIRTUAL_DISPLAY_DISCONNECTED -> stringResource(R.string.diag_hint_vd_disconnected)
    ErrorHintKind.APP_START_PACKAGE_NOT_FOUND -> stringResource(R.string.diag_hint_app_start_package_not_found)
    ErrorHintKind.APP_START_ACTIVITY_FAILED -> stringResource(R.string.diag_hint_app_start_activity_failed)
    ErrorHintKind.WHITE_SPLASH_TIMEOUT -> stringResource(R.string.diag_hint_white_splash)
    ErrorHintKind.LOW_STAMINA -> stringResource(R.string.diag_hint_low_stamina)
    ErrorHintKind.ACCESSIBILITY_PINCH -> stringResource(R.string.diag_hint_a11y_pinch)
    ErrorHintKind.ADB_INPUT_RESTRICTED -> stringResource(R.string.diag_hint_adb_input)
    ErrorHintKind.AGENT_CRASH -> stringResource(R.string.diag_hint_agent_crash)
    ErrorHintKind.CONFIG_VALIDATION_FAILED -> stringResource(R.string.diag_hint_config_validation)
    ErrorHintKind.TEMPLATE_NOT_FOUND -> stringResource(R.string.diag_hint_template_not_found)
    ErrorHintKind.UNKNOWN -> stringResource(R.string.diag_hint_unknown)
}

/** 固定使用 Locale.ROOT 保留一位小数，避免不同地区小数点符号差异 */
internal fun formatOneDecimal(value: Double): String = String.format(Locale.ROOT, "%.1f", value)

private const val LIVE_RUN_KEY = "__live__"
