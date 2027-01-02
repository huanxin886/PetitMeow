package com.aliothmoon.maafw.ui.tasks

import com.aliothmoon.maafw.runner.visibleLines
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.config.StartAppServerMismatch
import com.aliothmoon.maafw.ui.components.currentRunLogVisibility

import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.PlaylistAdd
import androidx.compose.material.icons.outlined.BugReport
import androidx.compose.material.icons.outlined.CloseFullscreen
import androidx.compose.material.icons.outlined.KeyboardArrowDown
import androidx.compose.material.icons.outlined.KeyboardArrowUp
import androidx.compose.material.icons.outlined.OpenInFull
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.TaskLoopGroup
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.RunLogTaskStatus
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.maaClickable
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.withContext
import java.util.Locale

/**
 * 任务编辑内层：配置行、实时进度遥测条、任务列表、日志抽屉与诊断检查 sheet。
 *
 * [showLogToggle] 为 true 时日志停靠在底部可展开区域（任务页）；悬浮窗用 tab 承载日志，关掉这一颗。
 */
@Composable
internal fun TaskWorkspace(
    state: SessionUiState,
    runLog: () -> RunLogSnapshot,
    onExportLogs: () -> Unit,
    onIntent: (SessionIntent) -> Unit,
    showLogToggle: Boolean,
    /** 主 pager 会预组合相邻页：停在别的页、或二级页盖在上面时，收日志不该抢走返回键 */
    backEnabled: Boolean,
    /** 变了就打开日志；悬浮窗不传 */
    runLogRequest: Int = 0,
    modifier: Modifier = Modifier,
    liveMetricsState: StateFlow<LiveRunMetricsSnapshot> = LiveRunMetricsBus.state,
    onJumpSettingAnchor: (String) -> Unit = {},
    pendingEditTaskId: String? = null,
    onConsumePendingEditTaskId: () -> Unit = {},
    onOpenMapEditor: (() -> Unit)? = null,
    onOpenBlueprintManager: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    val locked = state.configurationLocked
    val active = state.activeConfiguration

    var showAddTasks by rememberSaveable { mutableStateOf(false) }
    var addTasksTargetLoopId by rememberSaveable { mutableStateOf<String?>(null) }
    var addTasksTargetLoopRounds by rememberSaveable { mutableIntStateOf(0) }
    var addTasksInitialQuery by rememberSaveable { mutableStateOf("") }
    var editingTaskInstanceId by rememberSaveable { mutableStateOf<String?>(null) }
    var showConfigSheet by rememberSaveable { mutableStateOf(false) }
    var showRunLog by rememberSaveable { mutableStateOf(false) }
    var logExpandedFull by rememberSaveable { mutableStateOf(false) }

    var showDiagnosticsSheet by rememberSaveable { mutableStateOf(false) }
    var diagnosticsInitialTab by rememberSaveable { mutableIntStateOf(DIAG_TAB_SUMMARY) }
    var diagnosticsFocusTask by rememberSaveable { mutableStateOf<String?>(null) }

    val openTaskOptionsById: (String) -> Unit = { taskId ->
        val matched = active?.tasks?.firstOrNull {
            it.taskName == taskId || it.instanceId == taskId || it.label == taskId
        }
        if (matched != null) {
            editingTaskInstanceId = matched.instanceId
        } else {
            val catalogHit = state.taskCatalog.asSequence()
                .flatMap { it.tasks.asSequence() }
                .firstOrNull { it.taskName == taskId || it.label == taskId }
            if (catalogHit != null && active != null && !locked) {
                addTasksTargetLoopId = null
                addTasksTargetLoopRounds = 0
                addTasksInitialQuery = catalogHit.label.ifBlank { catalogHit.taskName }
                showAddTasks = true
            } else {
                Toast.makeText(context, R.string.diag_action_task_not_in_queue, Toast.LENGTH_SHORT).show()
            }
        }
    }

    LaunchedEffect(pendingEditTaskId, active?.tasks) {
        val target = pendingEditTaskId?.takeIf(String::isNotBlank) ?: return@LaunchedEffect
        openTaskOptionsById(target)
        onConsumePendingEditTaskId()
    }

    var latestReport by remember { mutableStateOf<RunDiagnosticReport?>(null) }
    LaunchedEffect(locked, state.runner.latestResult) {
        if (!locked) {
            latestReport = withContext(MaaDispatchers.IO) {
                RunDiagnosticsStore.defaultOrNull()?.latestReport()
            }
        }
    }

    val logOpen = showLogToggle && showRunLog
    // 记下处理过的那次：首次组合与转屏重建时请求号没变，不该自己打开；外置 3 页签承载日志时交由外层切页
    var handledLogRequest by rememberSaveable { mutableIntStateOf(runLogRequest) }
    LaunchedEffect(showLogToggle, runLogRequest) {
        if (runLogRequest != handledLogRequest) {
            handledLogRequest = runLogRequest
            if (showLogToggle) {
                showRunLog = true
                logExpandedFull = false
            }
        }
    }

    val groupLookup = buildTaskGroupLookup(
        catalog = state.taskCatalog,
        tasks = active?.tasks.orEmpty(),
    )
    val serverMismatchByInstanceId = remember(active?.tasks, state.globalOptions) {
        buildMap {
            active?.tasks.orEmpty().forEach { task ->
                GameServerPackageResolver.detectStartAppServerMismatch(task, state.globalOptions)
                    ?.let { put(task.instanceId, it) }
            }
        }
    }

    val openDiagnostics: (Int, String?) -> Unit = { tab, focusTask ->
        diagnosticsInitialTab = tab
        diagnosticsFocusTask = focusTask
        showDiagnosticsSheet = true
    }

    val hasFailureResult = state.runner.latestResult is ExecutionResult.CompletedWithFailures ||
        state.runner.latestResult is ExecutionResult.Failed ||
        latestReport?.outcome == RunDiagnosticReport.OUTCOME_FAILED ||
        latestReport?.outcome == RunDiagnosticReport.OUTCOME_PARTIAL

    CompositionLocalProvider(LocalExperimentalTasksEnabled provides state.experimentalTasksEnabled) {
        Column(
            modifier = modifier.fillMaxSize(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            ConfigurationSelectorRow(
                active = active,
                locked = locked,
                logOpen = logOpen,
                onSelectConfig = { showConfigSheet = true },
                onAddTasks = {
                    addTasksTargetLoopId = null
                    addTasksTargetLoopRounds = 0
                    addTasksInitialQuery = ""
                    showAddTasks = true
                },
                onToggleLog = {
                    showRunLog = !showRunLog
                    if (!showRunLog) logExpandedFull = false
                },
                showLogToggle = showLogToggle,
            )

            SilentReadinessAndThermalStrip(
                state = state,
                onIntent = onIntent,
            )

            val taskStatusLookup = remember(
                active?.tasks,
                locked,
                latestReport,
                state.runner.activeExecution?.currentTaskName,
                state.runner.latestResult,
            ) {
                deriveTaskLastRunMap(
                    tasks = active?.tasks.orEmpty(),
                    runLog = runLog(),
                    running = locked,
                    latestReport = latestReport,
                    activeTaskName = state.runner.activeExecution?.currentTaskName,
                )
            }

            LiveProgressStrip(
                metricsFlow = liveMetricsState,
                running = locked,
                activeTaskName = state.runner.activeExecution?.currentTaskName,
                activeTaskLabel = state.runner.activeExecution?.currentTaskLabel,
                completedCount = state.runner.activeExecution?.completedTaskCount ?: 0,
                totalCount = state.runner.activeExecution?.totalTaskCount ?: 0,
                latestResult = state.runner.latestResult,
                latestReportOutcome = latestReport?.outcome,
                taskStatusLookup = taskStatusLookup,
                onOpenDiagnostics = { openErrorsTab ->
                    openDiagnostics(if (openErrorsTab) DIAG_TAB_ERRORS else DIAG_TAB_SUMMARY, null)
                },
            )

            // 任务列表常驻上方，运行日志仅在 showLogToggle = true 时停靠下方抽屉
            if (!logOpen || !logExpandedFull) {
                TaskWorkspaceBody(
                    logOpen = false,
                    active = active,
                    locked = locked,
                    runLog = runLog,
                    onExportLogs = onExportLogs,
                    onOpenDiagnostics = { openDiagnostics(DIAG_TAB_SUMMARY, null) },
                    onIntent = onIntent,
                    onRequestAddTasks = {
                        addTasksTargetLoopId = null
                        addTasksTargetLoopRounds = 0
                        addTasksInitialQuery = ""
                        showAddTasks = true
                    },
                    onRequestAddTasksToLoop = { loop ->
                        addTasksTargetLoopId = loop.id
                        addTasksTargetLoopRounds = loop.rounds
                        addTasksInitialQuery = ""
                        showAddTasks = true
                    },
                    onEditTask = { editingTaskInstanceId = it },
                    groupLookup = groupLookup,
                    taskStatusLookup = taskStatusLookup,
                    serverMismatchByInstanceId = serverMismatchByInstanceId,
                    onInspectTaskError = { taskName -> openDiagnostics(DIAG_TAB_ERRORS, taskName) },
                    experimentalTasksEnabled = state.experimentalTasksEnabled,
                    acknowledgedExperimentalTasks = state.acknowledgedExperimentalTasks,
                    onAcknowledgeExperimentalTask = { taskName ->
                        onIntent(SessionIntent.AcknowledgeExperimentalTask(taskName))
                    },
                    canUndoFlow = state.canUndoFlow,
                    canRedoFlow = state.canRedoFlow,
                    loopDrafts = state.flowLoopDrafts,
                    modifier = Modifier.weight(if (logOpen) 0.44f else 1f),
                )
            }

            if (showLogToggle) {
                AnimatedVisibility(
                    visible = logOpen,
                    enter = fadeIn(tween(FadeInMillis)) + expandVertically(tween(FadeInMillis)),
                    exit = fadeOut(tween(FadeOutMillis)) + shrinkVertically(tween(FadeOutMillis)),
                    modifier = if (logOpen) Modifier.weight(if (logExpandedFull) 1f else 0.56f) else Modifier,
                ) {
                    BottomRunLogDock(
                        runLog = runLog,
                        running = locked,
                        expandedFull = logExpandedFull,
                        hasErrorHighlight = hasFailureResult,
                        onToggleFull = { logExpandedFull = !logExpandedFull },
                        onClose = {
                            showRunLog = false
                            logExpandedFull = false
                        },
                        onExport = onExportLogs,
                        onOpenDiagnostics = {
                            openDiagnostics(if (hasFailureResult) DIAG_TAB_ERRORS else DIAG_TAB_SUMMARY, null)
                        },
                        onClear = { onIntent(SessionIntent.ClearRunLog) },
                        modifier = Modifier.fillMaxSize(),
                    )
                }
                if (!logOpen) {
                    CollapsedLogBar(
                        runLog = runLog,
                        running = locked,
                        hasDiagnosticsAvailable = latestReport != null || hasFailureResult,
                        hasErrorHighlight = hasFailureResult,
                        onOpen = {
                            showRunLog = true
                            logExpandedFull = false
                        },
                        onOpenDiagnostics = {
                            openDiagnostics(if (hasFailureResult) DIAG_TAB_ERRORS else DIAG_TAB_SUMMARY, null)
                        },
                    )
                }
            }
        }
    }

    BackHandler(enabled = logOpen && backEnabled && !showDiagnosticsSheet) {
        if (logExpandedFull) logExpandedFull = false else showRunLog = false
    }

    if (showAddTasks && active != null) {
        val activeTargetLoop = addTasksTargetLoopId?.let { id ->
            active.tasks.firstOrNull { it.loop?.id == id }?.loop
                ?: state.flowLoopDrafts.firstOrNull { it.id == id }
                ?: addTasksTargetLoopRounds.takeIf { it >= 2 }?.let { TaskLoopGroup(id = id, rounds = it) }
        }
        CompositionLocalProvider(LocalExperimentalTasksEnabled provides state.experimentalTasksEnabled) {
            AddTasksSheet(
                catalog = state.taskCatalog,
                locked = locked,
                targetLoop = activeTargetLoop,
                initialQuery = addTasksInitialQuery,
                onConfirm = { orderedNames ->
                    onIntent(
                        SessionIntent.ConfirmAddTasks(
                            configurationId = active.id,
                            orderedTaskNames = orderedNames,
                            targetLoop = activeTargetLoop,
                        ),
                    )
                    addTasksTargetLoopId = null
                    addTasksTargetLoopRounds = 0
                    addTasksInitialQuery = ""
                    showAddTasks = false
                },
                onDismiss = {
                    addTasksTargetLoopId = null
                    addTasksTargetLoopRounds = 0
                    addTasksInitialQuery = ""
                    showAddTasks = false
                },
                experimentalTasksEnabled = state.experimentalTasksEnabled,
                acknowledgedExperimentalTasks = state.acknowledgedExperimentalTasks,
                onAcknowledgeExperimentalTask = { taskName ->
                    onIntent(SessionIntent.AcknowledgeExperimentalTask(taskName))
                },
                onEnableExperimentalTasks = {
                    onIntent(SessionIntent.SetExperimentalTasksEnabled(true))
                },
            )
        }
    }

    val editingTask = editingTaskInstanceId?.let { id -> active?.tasks?.firstOrNull { it.instanceId == id } }
    if (editingTask != null && active != null) {
        val editingMeta = groupLookup[editingTask.taskName]
        val editingStatusMap = deriveTaskLastRunMap(
            tasks = listOf(editingTask),
            runLog = runLog(),
            running = locked,
            latestReport = latestReport,
            activeTaskName = state.runner.activeExecution?.currentTaskName,
        )
        val editingLastRun = editingStatusMap[editingTask.taskName] ?: editingStatusMap[editingTask.label]
        val modeBadge = resolveExecutionModeBadge(state.runMode, state.remoteAccess.configuredBackend)
        TaskOptionSheet(
            task = editingTask,
            locked = locked,
            onSetOption = { optionName, value ->
                onIntent(SessionIntent.SetTaskOption(active.id, editingTask.instanceId, optionName, value))
            },
            onDismiss = { editingTaskInstanceId = null },
            // 没勾选的不当起点：起点顺延到下一条已勾选的，用户点的和跑的就对不上了
            canRunFromHere = state.canStart && !locked && editingTask.effectiveEnabled,
            // 点名只跑这一条，不看勾选；当前环境跑不了的（不适用、已不在项目里）照样置灰
            canRunOnlyThis = state.canStart && !locked && !editingTask.skipped,
            onRunFromHere = {
                editingTaskInstanceId = null
                onIntent(SessionIntent.Start(range = TaskRange.From(editingTask.instanceId)))
            },
            onRunOnlyThis = {
                editingTaskInstanceId = null
                onIntent(SessionIntent.Start(range = TaskRange.Only(editingTask.instanceId)))
            },
            groupLabel = editingMeta?.label,
            groupTone = editingMeta?.tone,
            executionModeBadge = modeBadge,
            lastRunInfo = editingLastRun,
            serverMismatch = serverMismatchByInstanceId[editingTask.instanceId],
            onInspectDiagnostics = {
                val targetName = editingTask.taskName
                editingTaskInstanceId = null
                openDiagnostics(DIAG_TAB_ERRORS, targetName)
            },
            onOpenMapEditor = onOpenMapEditor?.let { callback ->
                {
                    editingTaskInstanceId = null
                    callback()
                }
            },
            onOpenBlueprintManager = onOpenBlueprintManager?.let { callback ->
                {
                    editingTaskInstanceId = null
                    callback()
                }
            },
        )
    }

    if (showConfigSheet) {
        ConfigurationSheet(
            state = state,
            templates = state.templates,
            locked = locked,
            onSelect = { id ->
                showConfigSheet = false
                onIntent(SessionIntent.SelectConfiguration(id))
            },
            onDuplicate = { id, name -> onIntent(SessionIntent.DuplicateConfiguration(id, name)) },
            onUpdate = { id, name, limit ->
                onIntent(SessionIntent.UpdateConfiguration(id, name, limit))
            },
            onDelete = { onIntent(SessionIntent.DeleteConfiguration(it)) },
            onCreateEmpty = { name ->
                showConfigSheet = false
                onIntent(SessionIntent.CreateConfiguration(name))
            },
            onCreateFromTemplate = { templateName, configurationName, taskNames ->
                showConfigSheet = false
                onIntent(SessionIntent.CreateFromTemplate(templateName, configurationName, taskNames))
            },
            onDismiss = { showConfigSheet = false },
        )
    }

    if (showDiagnosticsSheet) {
        val currentMetrics by liveMetricsState.collectAsStateWithLifecycle()
        RunDiagnosticsSheet(
            liveMetrics = currentMetrics,
            runLog = runLog(),
            running = locked,
            initialTab = diagnosticsInitialTab,
            focusTaskId = diagnosticsFocusTask,
            onExportLogs = onExportLogs,
            onDismiss = { showDiagnosticsSheet = false },
            onIntent = onIntent,
            onJumpSettingAnchor = onJumpSettingAnchor,
            onOpenTaskOptions = openTaskOptionsById,
        )
    }
}

/** Compact high-signal live progress & telemetry strip (active task, phase, elapsed, FPS, counters, match). */
@Composable
internal fun LiveProgressStrip(
    metricsFlow: StateFlow<LiveRunMetricsSnapshot>,
    running: Boolean,
    activeTaskName: String? = null,
    activeTaskLabel: String?,
    completedCount: Int,
    totalCount: Int,
    latestResult: ExecutionResult? = null,
    latestReportOutcome: String? = null,
    taskStatusLookup: Map<String, TaskLastRunInfo> = emptyMap(),
    onOpenDiagnostics: (openErrorsTab: Boolean) -> Unit,
    modifier: Modifier = Modifier,
) {
    val metrics by metricsFlow.collectAsStateWithLifecycle()
    if (!running && !metrics.hasMetrics) return

    var nowMs by remember { mutableLongStateOf(System.currentTimeMillis()) }
    LaunchedEffect(running, metrics.startedAtMs) {
        if (!running) {
            nowMs = System.currentTimeMillis()
            return@LaunchedEffect
        }
        while (true) {
            nowMs = System.currentTimeMillis()
            delay(1_000L)
        }
    }

    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val elapsedMs = when {
        metrics.startedAtMs > 0L && running -> (nowMs - metrics.startedAtMs).coerceAtLeast(0L)
        metrics.startedAtMs > 0L && metrics.updatedAtMs >= metrics.startedAtMs ->
            metrics.updatedAtMs - metrics.startedAtMs
        else -> 0L
    }
    val taskTitle = activeTaskLabel?.takeIf(String::isNotBlank)
        ?: metrics.activeTaskLabel?.takeIf(String::isNotBlank)
        ?: metrics.activeTaskName?.takeIf(String::isNotBlank)
        ?: stringResource(R.string.live_metrics_idle_task)

    val lastTaskStatus = activeTaskName?.let { taskStatusLookup[it]?.status }
        ?: activeTaskLabel?.let { taskStatusLookup[it]?.status }
        ?: metrics.activeTaskName?.let { taskStatusLookup[it]?.status }
        ?: metrics.activeTaskLabel?.let { taskStatusLookup[it]?.status }
    val visual = resolveLiveProgressVisualState(
        running = running,
        latestResult = latestResult,
        latestReportOutcome = latestReportOutcome,
        metricsErrorCode = metrics.errorCode,
        lastTaskStatus = lastTaskStatus,
    )
    val stripStatus = visual.status
    val hasError = visual.isError
    val isInterrupted = visual.isInterrupted
    val statusDotColor = when {
        hasError -> scheme.error
        running -> scheme.primary
        isInterrupted -> palette.warning.content
        stripStatus == RunLogTaskStatus.Succeeded -> palette.success.content
        else -> scheme.onSurfaceVariant
    }
    val localizedPhase = formatLivePhaseLabel(metrics.phase, allowRawInternalKey = false)
    val terminalBadge = if (!running && stripStatus != null && stripStatus != RunLogTaskStatus.Running) {
        taskStatusBadgeStyle(stripStatus)
    } else {
        null
    }

    if (style.isArcFlatLedger) {
        val stripShape = RoundedCornerShape(style.radii.card)
        val stripBorder = when {
            hasError -> BorderStroke(style.layout.hairlineThickness, scheme.error.copy(alpha = 0.6f))
            isInterrupted -> BorderStroke(style.layout.hairlineThickness, palette.warning.content.copy(alpha = 0.55f))
            else -> cardBorderOf(scheme, style)
        }
        val telemetrySegments = buildList {
            if (running) {
                localizedPhase?.let { add(it to scheme.onPrimaryContainer) }
            } else if (terminalBadge != null) {
                add(terminalBadge.first to terminalBadge.second)
            } else {
                localizedPhase?.let { add(it to scheme.onPrimaryContainer) }
            }
            if (metrics.fps.hasSamples) {
                add(
                    stringResource(
                        R.string.live_metrics_fps_fmt,
                        formatFps(metrics.fps.current),
                        formatFps(metrics.fps.p50),
                        formatFps(metrics.fps.p95),
                    ) to scheme.onSurfaceVariant,
                )
            }
            val targetsTotal = metrics.targetsTotal
            if (targetsTotal != null && targetsTotal > 0) {
                add(
                    stringResource(
                        R.string.live_metrics_targets_fmt,
                        metrics.targetsDone ?: 0,
                        targetsTotal,
                    ) to scheme.onSurfaceVariant,
                )
            }
            if (metrics.stepCount > 0) {
                add(stringResource(R.string.live_metrics_steps_fmt, metrics.stepCount) to scheme.onSurfaceVariant)
            }
            metrics.reprobes?.takeIf { it > 0 }?.let { reprobes ->
                add(stringResource(R.string.live_metrics_reprobes_fmt, reprobes) to palette.warning.content)
            }
            metrics.primaryMatchScore()?.let { (key, score) ->
                add(
                    stringResource(
                        R.string.live_metrics_match_fmt,
                        key,
                        String.format(Locale.ROOT, "%.2f", score),
                    ) to scheme.onSurfaceVariant,
                )
            }
            metrics.sigmaXy?.let { sigma ->
                add("sigma=${String.format(Locale.ROOT, "%.1f", sigma)}" to scheme.onSurfaceVariant)
            }
            visual.displayErrorCode?.let { code ->
                add(code to scheme.error)
            }
        }
        Surface(
            modifier = modifier
                .fillMaxWidth()
                .maaClickable(shape = stripShape, onClick = { onOpenDiagnostics(hasError) }),
            shape = stripShape,
            color = cardContainerColorOf(scheme, style),
            border = stripBorder,
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Box(
                        modifier = Modifier
                            .size(MaaDesignTokens.IconSize.dotSm)
                            .clip(CircleShape)
                            .background(statusDotColor),
                    )
                    Text(
                        text = if (running && totalCount > 0) {
                            "$taskTitle (${(completedCount + 1).coerceAtMost(totalCount)}/$totalCount)"
                        } else {
                            taskTitle
                        },
                        style = MaterialTheme.typography.labelLarge,
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    if (elapsedMs > 0L || running) {
                        Text(
                            text = formatExactDurationMs(elapsedMs),
                            style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                    }
                    Icon(
                        imageVector = Icons.Outlined.BugReport,
                        contentDescription = stringResource(R.string.run_log_diagnose),
                        tint = if (hasError) scheme.error else scheme.onSurfaceVariant,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                }

                if (telemetrySegments.isNotEmpty()) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        telemetrySegments.forEachIndexed { idx, (segment, tint) ->
                            if (idx > 0) {
                                Text(
                                    text = "·",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = scheme.onSurfaceVariant.copy(alpha = 0.55f),
                                )
                            }
                            Text(
                                text = segment,
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = tint,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }
        }
        return
    }

    val borderColor = when {
        hasError -> scheme.error.copy(alpha = 0.5f)
        running -> scheme.primary.copy(alpha = 0.4f)
        isInterrupted -> palette.warning.content.copy(alpha = 0.5f)
        else -> scheme.outlineVariant
    }

    Surface(
        modifier = modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(MaaTheme.style.radii.card))
            .clickable(onClick = { onOpenDiagnostics(hasError) }),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = scheme.surfaceContainerLow,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, borderColor),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = 6.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Box(
                    modifier = Modifier
                        .size(7.dp)
                        .clip(CircleShape)
                        .background(statusDotColor),
                )
                Text(
                    text = if (running && totalCount > 0) {
                        "$taskTitle (${(completedCount + 1).coerceAtMost(totalCount)}/$totalCount)"
                    } else {
                        taskTitle
                    },
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                if (running) {
                    localizedPhase?.let { phase ->
                        MetricPill(
                            text = phase,
                            fg = palette.info.content,
                            bg = palette.info.container,
                        )
                    }
                } else if (terminalBadge != null) {
                    MetricPill(
                        text = terminalBadge.first,
                        fg = terminalBadge.second,
                        bg = terminalBadge.third,
                    )
                } else {
                    localizedPhase?.let { phase ->
                        MetricPill(
                            text = phase,
                            fg = palette.info.content,
                            bg = palette.info.container,
                        )
                    }
                }
                if (elapsedMs > 0L || running) {
                    Text(
                        text = formatExactDurationMs(elapsedMs),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            fontSize = 11.sp,
                        ),
                        color = scheme.onSurfaceVariant,
                    )
                }
                Icon(
                    imageVector = Icons.Outlined.BugReport,
                    contentDescription = stringResource(R.string.run_log_diagnose),
                    tint = if (hasError) scheme.error else scheme.onSurfaceVariant,
                    modifier = Modifier.size(16.dp),
                )
            }

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                if (metrics.fps.hasSamples) {
                    MetricPill(
                        text = stringResource(
                            R.string.live_metrics_fps_fmt,
                            formatFps(metrics.fps.current),
                            formatFps(metrics.fps.p50),
                            formatFps(metrics.fps.p95),
                        ),
                        fg = scheme.onSecondaryContainer,
                        bg = scheme.surfaceContainerHigh,
                        monospace = true,
                    )
                }
                val targetsTotal = metrics.targetsTotal
                if (targetsTotal != null && targetsTotal > 0) {
                    MetricPill(
                        text = stringResource(
                            R.string.live_metrics_targets_fmt,
                            metrics.targetsDone ?: 0,
                            targetsTotal,
                        ),
                        fg = palette.violet.content,
                        bg = palette.violet.container,
                        monospace = true,
                    )
                }
                if (metrics.stepCount > 0) {
                    MetricPill(
                        text = stringResource(R.string.live_metrics_steps_fmt, metrics.stepCount),
                        fg = scheme.onSurfaceVariant,
                        bg = scheme.surfaceContainerHigh,
                        monospace = true,
                    )
                }
                metrics.reprobes?.takeIf { it > 0 }?.let { reprobes ->
                    MetricPill(
                        text = stringResource(R.string.live_metrics_reprobes_fmt, reprobes),
                        fg = palette.warning.content,
                        bg = palette.warning.container,
                        monospace = true,
                    )
                }
                metrics.primaryMatchScore()?.let { (key, score) ->
                    MetricPill(
                        text = stringResource(
                            R.string.live_metrics_match_fmt,
                            key,
                            String.format(Locale.ROOT, "%.2f", score),
                        ),
                        fg = palette.success.content,
                        bg = palette.success.container,
                        monospace = true,
                    )
                }
                metrics.sigmaXy?.let { sigma ->
                    MetricPill(
                        text = "sigma=${String.format(Locale.ROOT, "%.1f", sigma)}",
                        fg = scheme.onSurfaceVariant,
                        bg = scheme.surfaceContainerHigh,
                        monospace = true,
                    )
                }
                visual.displayErrorCode?.let { code ->
                    MetricPill(
                        text = code,
                        fg = scheme.onErrorContainer,
                        bg = scheme.errorContainer,
                        monospace = true,
                    )
                }
            }
        }
    }
}

@Composable
private fun MetricPill(
    text: String,
    fg: Color,
    bg: Color,
    leadingIcon: androidx.compose.ui.graphics.vector.ImageVector? = null,
    monospace: Boolean = false,
) {
    Surface(
        shape = RoundedCornerShape(6.dp),
        color = bg,
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(3.dp),
        ) {
            if (leadingIcon != null) {
                Icon(
                    imageVector = leadingIcon,
                    contentDescription = null,
                    tint = fg,
                    modifier = Modifier.size(11.dp),
                )
            }
            Text(
                text = text,
                style = MaterialTheme.typography.labelSmall.copy(
                    fontSize = 10.5.sp,
                    lineHeight = 14.sp,
                    fontWeight = FontWeight.Medium,
                    fontFamily = if (monospace) FontFamily.Monospace else FontFamily.Default,
                ),
                color = fg,
                maxLines = 1,
            )
        }
    }
}

private fun formatFps(value: Double): String = String.format(Locale.ROOT, "%.0f", value)

@Composable
private fun TaskWorkspaceBody(
    logOpen: Boolean,
    active: ResolvedRunConfiguration?,
    locked: Boolean,
    runLog: () -> RunLogSnapshot,
    onExportLogs: () -> Unit,
    onOpenDiagnostics: () -> Unit,
    onIntent: (SessionIntent) -> Unit,
    onRequestAddTasks: () -> Unit,
    onRequestAddTasksToLoop: (TaskLoopGroup) -> Unit,
    onEditTask: (String) -> Unit,
    groupLookup: Map<String, TaskGroupMeta>,
    taskStatusLookup: Map<String, TaskLastRunInfo>,
    serverMismatchByInstanceId: Map<String, StartAppServerMismatch>,
    onInspectTaskError: (String) -> Unit,
    experimentalTasksEnabled: Boolean,
    acknowledgedExperimentalTasks: Set<String>,
    onAcknowledgeExperimentalTask: (String) -> Unit,
    canUndoFlow: Boolean,
    canRedoFlow: Boolean,
    loopDrafts: List<TaskLoopGroup>,
    modifier: Modifier = Modifier,
) {
    when {
        logOpen -> RunLogPanel(
            entries = runLog,
            // 锁定唯一来源就是 RunnerPhase.isBusy，正是「这一轮还没收尾」
            running = locked,
            onExport = onExportLogs,
            onOpenDiagnostics = onOpenDiagnostics,
            onClear = { onIntent(SessionIntent.ClearRunLog) },
            modifier = modifier.fillMaxSize(),
        )

        active == null -> MaaEmptyState(
            icon = Icons.AutoMirrored.Outlined.PlaylistAdd,
            title = stringResource(R.string.tasks_empty_config_title),
            hint = stringResource(R.string.tasks_empty_config_hint),
            modifier = modifier.fillMaxSize(),
        )

        else -> TaskList(
            active = active,
            locked = locked,
            onIntent = onIntent,
            onRequestAddTasks = onRequestAddTasks,
            onEditTask = onEditTask,
            groupLookup = groupLookup,
            taskStatusLookup = taskStatusLookup,
            serverMismatchByInstanceId = serverMismatchByInstanceId,
            onInspectTaskError = onInspectTaskError,
            experimentalTasksEnabled = experimentalTasksEnabled,
            acknowledgedExperimentalTasks = acknowledgedExperimentalTasks,
            onAcknowledgeExperimentalTask = onAcknowledgeExperimentalTask,
            canUndoFlow = canUndoFlow,
            canRedoFlow = canRedoFlow,
            loopDrafts = loopDrafts,
            onRequestAddTasksToLoop = onRequestAddTasksToLoop,
            modifier = modifier.fillMaxSize(),
        )
    }
}

@Composable
private fun BottomRunLogDock(
    runLog: () -> RunLogSnapshot,
    running: Boolean,
    expandedFull: Boolean,
    hasErrorHighlight: Boolean,
    onToggleFull: () -> Unit,
    onClose: () -> Unit,
    onExport: () -> Unit,
    onOpenDiagnostics: () -> Unit,
    onClear: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Text(
                    text = stringResource(R.string.tasks_log_panel_title),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                    modifier = Modifier.weight(1f),
                )
                IconButton(
                    onClick = onOpenDiagnostics,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.BugReport,
                        contentDescription = stringResource(R.string.run_log_diagnose),
                        tint = if (hasErrorHighlight) {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaterialTheme.colorScheme.primary
                        },
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = onToggleFull,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = if (expandedFull) Icons.Outlined.CloseFullscreen else Icons.Outlined.OpenInFull,
                        contentDescription = stringResource(
                            if (expandedFull) R.string.tasks_log_restore else R.string.tasks_log_expand,
                        ),
                        modifier = Modifier.size(16.dp),
                    )
                }
                IconButton(
                    onClick = onClose,
                    modifier = Modifier.size(32.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.KeyboardArrowDown,
                        contentDescription = stringResource(R.string.common_close),
                        modifier = Modifier.size(18.dp),
                    )
                }
            }
            RunLogPanel(
                entries = runLog,
                running = running,
                onExport = onExport,
                onOpenDiagnostics = onOpenDiagnostics,
                onClear = onClear,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
            )
        }
    }
}

@Composable
private fun CollapsedLogBar(
    runLog: () -> RunLogSnapshot,
    running: Boolean,
    hasDiagnosticsAvailable: Boolean,
    hasErrorHighlight: Boolean,
    onOpen: () -> Unit,
    onOpenDiagnostics: () -> Unit,
) {
    val snapshot = runLog()
    val policy = currentRunLogVisibility()
    val count = remember(snapshot, policy) { snapshot.visibleLines(policy, progressOnly = true).size }
    val logHasError = hasErrorHighlight || snapshot.all.any {
        it.kind == RunLogKind.Error || it.kind == RunLogKind.AgentError
    }
    if (count == 0 && !running && !hasDiagnosticsAvailable) return
    val style = MaaTheme.style
    val scheme = MaterialTheme.colorScheme
    val barShape = RoundedCornerShape(style.radii.card)
    val barBorder = when {
        logHasError -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.error.copy(alpha = 0.5f))
        style.isArcFlatLedger -> cardBorderOf(scheme, style)
        else -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant)
    }
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .then(
                if (style.isArcFlatLedger) {
                    Modifier.maaClickable(shape = barShape, onClick = onOpen)
                } else {
                    Modifier.clickable(onClick = onOpen)
                },
            ),
        shape = barShape,
        color = if (style.isArcFlatLedger) cardContainerColorOf(scheme, style) else scheme.surfaceContainerLow,
        border = barBorder,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Text(
                text = stringResource(R.string.tasks_log_panel_title),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.Medium,
                color = MaterialTheme.colorScheme.primary,
            )
            Text(
                text = pluralStringResource(R.plurals.run_log_count, count, count),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            TaskInlineBadge(
                label = stringResource(R.string.run_log_diagnose),
                contentColor = if (logHasError) MaterialTheme.colorScheme.onErrorContainer else MaterialTheme.colorScheme.primary,
                containerColor = if (logHasError) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.55f),
                onClick = onOpenDiagnostics,
            )
            Icon(
                imageVector = Icons.Outlined.KeyboardArrowUp,
                contentDescription = stringResource(R.string.tasks_log),
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(18.dp),
            )
        }
    }
}

private const val FadeOutMillis = 120
private const val FadeInMillis = MaaMotion.DURATION_MEDIUM - 60
