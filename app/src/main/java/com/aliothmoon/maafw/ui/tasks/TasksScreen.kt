package com.aliothmoon.maafw.ui.tasks

import android.graphics.Rect
import androidx.activity.compose.BackHandler
import androidx.compose.animation.Crossfade
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.DisplayResolution
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.search.SettingLocation
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.TourAnchor
import com.aliothmoon.maafw.ui.components.tourAnchor
import com.aliothmoon.maafw.ui.pip.LocalIsInPip
import com.aliothmoon.maafw.ui.pip.PipController
import com.aliothmoon.maafw.ui.pip.PipHost
import com.aliothmoon.maafw.ui.pip.PipRequest
import com.aliothmoon.maafw.ui.settings.search.pendingSearchLocation
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.distinctUntilChanged

/**
 * [previewContent] 由 AppRoot 创建并持有：全屏宿主必须在 pager 之外才能盖住底部 tab 栏，
 * 而 movableContent 要求两处调用点在同一棵组合树里，所以整份预览面的所有权提到了顶层
 * 为 null 表示画面已搬去全屏，这里显示占位
 */
@Composable
fun TasksScreen(
    state: SessionUiState,
    previewSurfaceReady: Boolean,
    previewContent: (@Composable () -> Unit)?,
    /** 实验性关闭实时预览：不挂载 SurfaceView，预览区折叠为低占用状态条并释放空间给任务区 */
    livePreviewDisabled: Boolean = false,
    onReenableLivePreview: () -> Unit = {},
    /** 用户停留的页是否是本页；画中画只在该页武装（pager 会预组合相邻页，组合≠可见） */
    isActivePage: Boolean,
    /** 软件屏保盖着时禁用画中画，免得误弹小窗 */
    screenSaverShowing: Boolean = false,
    /** 本页的面板该不该接返回键：除了停在本页，还得没有二级页盖在上面 */
    backEnabled: Boolean,
    pipOnHome: Boolean,
    /** 取值而不是值：日志面板没开时这一层不该跟着日志频率重组 */
    runLog: () -> RunLogSnapshot,
    /** 变了就切到日志页签：手动启动被受理时由 Route 递增 */
    runLogRequest: Int,
    onEnterFullscreen: () -> Unit,
    onExportLogs: () -> Unit,
    onIntent: (SessionIntent) -> Unit,
    onJumpSettingAnchor: (String) -> Unit = {},
    onOpenHelpCenter: () -> Unit = {},
    pendingSearchTaskId: String? = null,
    onConsumePendingSearchTaskId: () -> Unit = {},
    backendMode: String = "",
    activeVirtualDisplayId: Int = DefaultDisplayConfig.DISPLAY_NONE,
    isFloatingMinimapActive: Boolean = false,
    isFloatingLiveStatsEnabled: Boolean = false,
    onOpenMapEditor: () -> Unit = {},
    onOpenBlueprintManager: () -> Unit = {},
    onOpenRedeemCodes: () -> Unit = {},
    onOpenFishingStats: () -> Unit = {},
    onOpenFlowerWorkbench: () -> Unit = {},
    onOpenRecipeWorkbench: () -> Unit = {},
    onOpenCompostTimer: () -> Unit = {},
    onOpenCropWorkbench: () -> Unit = {},
    onOpenCreatureWorkbench: () -> Unit = {},
    onOpenFootprintsHandbook: () -> Unit = {},
    onOpenMusicWorkbench: () -> Unit = {},
    onOpenGalacticBazaar: () -> Unit = {},
    onOpenAggregator: () -> Unit = {},
    onOpenLocalGallery: () -> Unit = {},
    onOpenLivingWorkbench: () -> Unit = {},
    onOpenStarseaWorkbench: () -> Unit = {},
    onOpenNeighborHandbook: () -> Unit = {},
    onOpenDailyChecklist: () -> Unit = {},
    onToggleFloatingMinimap: (Boolean, String?) -> Unit = { _, _ -> },
    onToggleFloatingLiveStats: (Boolean) -> Unit = {},
    modifier: Modifier = Modifier,
) {
    Crossfade(
        targetState = state.projectState,
        animationSpec = MaaMotion.enter(),
        modifier = modifier,
    ) { projectState ->
        when (projectState) {
            is ProjectState.Loading -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                CircularProgressIndicator()
            }

            is ProjectState.Error -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                Column(
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.ErrorOutline,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.error,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.xl),
                    )
                    Text(stringResource(R.string.tasks_project_load_failed), color = MaterialTheme.colorScheme.error)
                    MaaOutlinedButton(onClick = { onIntent(SessionIntent.ReloadProject) }) {
                        Text(stringResource(R.string.tasks_reload))
                    }
                }
            }

            is ProjectState.Ready -> TasksContent(
                state = state,
                previewSurfaceReady = previewSurfaceReady,
                previewContent = previewContent,
                livePreviewDisabled = livePreviewDisabled,
                onReenableLivePreview = onReenableLivePreview,
                isActivePage = isActivePage,
                screenSaverShowing = screenSaverShowing,
                backEnabled = backEnabled,
                pipOnHome = pipOnHome,
                runLog = runLog,
                runLogRequest = runLogRequest,
                onEnterFullscreen = onEnterFullscreen,
                onExportLogs = onExportLogs,
                onIntent = onIntent,
                onJumpSettingAnchor = onJumpSettingAnchor,
                onOpenHelpCenter = onOpenHelpCenter,
                pendingSearchTaskId = pendingSearchTaskId,
                onConsumePendingSearchTaskId = onConsumePendingSearchTaskId,
                backendMode = backendMode,
                activeVirtualDisplayId = activeVirtualDisplayId,
                isFloatingMinimapActive = isFloatingMinimapActive,
                isFloatingLiveStatsEnabled = isFloatingLiveStatsEnabled,
                onOpenMapEditor = onOpenMapEditor,
                onOpenBlueprintManager = onOpenBlueprintManager,
                onOpenRedeemCodes = onOpenRedeemCodes,
                onOpenFishingStats = onOpenFishingStats,
                onOpenFlowerWorkbench = onOpenFlowerWorkbench,
                onOpenRecipeWorkbench = onOpenRecipeWorkbench,
                onOpenCompostTimer = onOpenCompostTimer,
                onOpenCropWorkbench = onOpenCropWorkbench,
                onOpenCreatureWorkbench = onOpenCreatureWorkbench,
                onOpenFootprintsHandbook = onOpenFootprintsHandbook,
                onOpenMusicWorkbench = onOpenMusicWorkbench,
                onOpenGalacticBazaar = onOpenGalacticBazaar,
                onOpenAggregator = onOpenAggregator,
                onOpenLocalGallery = onOpenLocalGallery,
                onOpenLivingWorkbench = onOpenLivingWorkbench,
                onOpenStarseaWorkbench = onOpenStarseaWorkbench,
                onOpenNeighborHandbook = onOpenNeighborHandbook,
                onOpenDailyChecklist = onOpenDailyChecklist,
                onToggleFloatingMinimap = onToggleFloatingMinimap,
                onToggleFloatingLiveStats = onToggleFloatingLiveStats,
            )
        }
    }
}

@Composable
private fun TasksContent(
    state: SessionUiState,
    previewSurfaceReady: Boolean,
    previewContent: (@Composable () -> Unit)?,
    livePreviewDisabled: Boolean,
    onReenableLivePreview: () -> Unit,
    isActivePage: Boolean,
    screenSaverShowing: Boolean,
    backEnabled: Boolean,
    pipOnHome: Boolean,
    runLog: () -> RunLogSnapshot,
    runLogRequest: Int,
    onEnterFullscreen: () -> Unit,
    onExportLogs: () -> Unit,
    onIntent: (SessionIntent) -> Unit,
    onJumpSettingAnchor: (String) -> Unit,
    onOpenHelpCenter: () -> Unit,
    pendingSearchTaskId: String?,
    onConsumePendingSearchTaskId: () -> Unit,
    backendMode: String,
    activeVirtualDisplayId: Int,
    isFloatingMinimapActive: Boolean,
    isFloatingLiveStatsEnabled: Boolean,
    onOpenMapEditor: () -> Unit,
    onOpenBlueprintManager: () -> Unit,
    onOpenRedeemCodes: () -> Unit,
    onOpenFishingStats: () -> Unit,
    onOpenFlowerWorkbench: () -> Unit,
    onOpenRecipeWorkbench: () -> Unit,
    onOpenCompostTimer: () -> Unit,
    onOpenCropWorkbench: () -> Unit,
    onOpenCreatureWorkbench: () -> Unit,
    onOpenFootprintsHandbook: () -> Unit,
    onOpenMusicWorkbench: () -> Unit,
    onOpenGalacticBazaar: () -> Unit,
    onOpenAggregator: () -> Unit,
    onOpenLocalGallery: () -> Unit,
    onOpenLivingWorkbench: () -> Unit,
    onOpenStarseaWorkbench: () -> Unit,
    onOpenNeighborHandbook: () -> Unit,
    onOpenDailyChecklist: () -> Unit,
    onToggleFloatingMinimap: (Boolean, String?) -> Unit,
    onToggleFloatingLiveStats: (Boolean) -> Unit,
    modifier: Modifier = Modifier,
) {
    var showQuickOptions by rememberSaveable { mutableStateOf(false) }
    var activeSubTab by rememberSaveable { mutableStateOf(TasksSubTab.QUEUE) }
    var showLogsDiagnosticsSheet by rememberSaveable { mutableStateOf(false) }
    var pendingEditTaskId by rememberSaveable { mutableStateOf<String?>(null) }
    val subTabStateHolder = rememberSaveableStateHolder()

    // 记下已消费的请求号：首次组合与转屏重建不自动切页，用户手动开始任务递增时切到「日志」页签
    var handledLogRequest by rememberSaveable { mutableIntStateOf(runLogRequest) }
    LaunchedEffect(runLogRequest) {
        if (runLogRequest != handledLogRequest) {
            handledLogRequest = runLogRequest
            activeSubTab = TasksSubTab.LOGS
        }
    }

    // 设置搜索点中的是快捷面板里的项：面板是本页的局部状态，只能由本页自己打开
    val searchLocation = pendingSearchLocation()
    LaunchedEffect(searchLocation) {
        if (searchLocation == SettingLocation.TasksQuickOptions) showQuickOptions = true
    }

    // 统一搜索点击任务或任务参数后切到队列并透传至 TaskWorkspace 弹出对应参数抽屉
    LaunchedEffect(pendingSearchTaskId) {
        val target = pendingSearchTaskId?.takeIf(String::isNotBlank) ?: return@LaunchedEffect
        activeSubTab = TasksSubTab.QUEUE
        pendingEditTaskId = target
        onConsumePendingSearchTaskId()
    }

    // 小窗里只让出画面，本页其余部分照常组合——拆掉的话展开时要整页重组，
    // 列表滚动与面板开合也跟着丢
    val pipActive = LocalIsInPip.current

    // 全屏态不用显式排除：预览搬去全屏宿主后 previewContent == null，天然不在武装范围
    val context = LocalContext.current
    val pipHost = context as? PipHost
    val previewResolution = state.previewResolution
    // 坐标只在协程里读：预览随主导航滑动时它逐帧在变，进了组合就是逐帧整页重组 + 跨进程设参数
    val previewBounds = remember { mutableStateOf<Rect?>(null) }
    val pipEligible = pipOnHome &&
        isActivePage &&
        !screenSaverShowing &&
        previewContent != null &&
        previewResolution != null &&
        state.runMode == RunMode.BACKGROUND &&
        state.runner.phase.isBusy &&
        previewSurfaceReady &&
        pipHost != null &&
        PipController.isSupported(context)
    val currentEligible by rememberUpdatedState(pipEligible)
    val currentResolution by rememberUpdatedState(previewResolution)
    LaunchedEffect(pipHost) {
        val host = pipHost ?: return@LaunchedEffect
        val activity = host as? android.app.Activity ?: return@LaunchedEffect
        var resolution: DisplayResolution? = null
        var armedEligible: Boolean? = null
        fun arm(enabled: Boolean, sourceRect: Rect?) {
            val res = resolution ?: return
            val request = PipRequest(res, sourceRect)
            host.pipRequest = if (enabled) request else null
            PipController.updateParams(activity, enabled, request)
        }
        try {
            snapshotFlow {
                Triple(currentEligible, currentResolution, if (currentEligible) previewBounds.value else null)
            }.distinctUntilChanged().collectLatest { (eligible, res, bounds) ->
                // 只是坐标在动（主导航滑到一半）就等它停稳再设；开跑、停下这类变化立刻生效
                if (eligible && armedEligible == true && res == resolution) delay(BOUNDS_SETTLE_MS)
                resolution = res
                arm(eligible, bounds)
                armedEligible = eligible
            }
        } finally {
            arm(enabled = false, sourceRect = null)
        }
    }

    val enabledTaskCount = remember(state.activeConfiguration?.tasks) {
        state.activeConfiguration?.tasks?.count { it.effectiveEnabled } ?: 0
    }

    Box(modifier = modifier.fillMaxSize()) {
        Scaffold(
            modifier = Modifier.fillMaxSize(),
            containerColor = MaterialTheme.colorScheme.background,
            // AppRoot 已消费系统栏 inset，内层 Scaffold 不再重复
            contentWindowInsets = WindowInsets(),
        ) { padding ->
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(padding)
                    .padding(horizontal = MaaDesignTokens.Spacing.lg),
            ) {
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .padding(top = MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    if (livePreviewDisabled) {
                        LivePreviewDisabledBanner(
                            running = state.runner.phase.isBusy,
                            watchdogState = state.watchdogState,
                            onReenable = onReenableLivePreview,
                            modifier = Modifier
                                .fillMaxWidth()
                                .tourAnchor(TourAnchor.TASKS_PREVIEW),
                        )
                    } else {
                        LivePreview(
                            resolution = state.previewResolution,
                            running = state.runner.phase.isBusy,
                            watchdogState = state.watchdogState,
                            content = previewContent.takeUnless { pipActive },
                            onEnterFullscreen = onEnterFullscreen,
                            modifier = Modifier
                                .fillMaxWidth()
                                .weight(3f)
                                .tourAnchor(TourAnchor.TASKS_PREVIEW),
                            // 小窗里这张卡缩成了巴掌大，别拿它的坐标覆盖 sourceRectHint
                            onBoundsChanged = { if (!pipActive) previewBounds.value = it },
                        )
                    }

                    if (state.runMode == RunMode.BACKGROUND && state.virtualDisplayUntrustedOrGroup0) {
                        VirtualDisplayCompatFocusHintBanner(
                            running = state.runner.phase.isBusy,
                            onSwitchToForeground = { onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND)) },
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }

                    TasksSubTabBar(
                        selectedTab = activeSubTab,
                        enabledTaskCount = enabledTaskCount,
                        runLog = runLog,
                        onSelectTab = { activeSubTab = it },
                        onOpenHelpCenter = onOpenHelpCenter,
                    )

                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .weight(if (livePreviewDisabled) 1f else 7f)
                            .tourAnchor(TourAnchor.TASKS_WORKSPACE),
                    ) {
                        // 用 SaveableStateProvider 保活三页签内部 saveable 状态（日志筛选/暂停、队列滚动与成熟度筛选、快捷工具滚动）
                        subTabStateHolder.SaveableStateProvider(activeSubTab) {
                            when (activeSubTab) {
                                TasksSubTab.QUEUE -> CompositionLocalProvider(LocalOpenRedeemCodes provides onOpenRedeemCodes) {
                                    TaskWorkspace(
                                        state = state,
                                        runLog = runLog,
                                        runLogRequest = runLogRequest,
                                        onExportLogs = onExportLogs,
                                        onIntent = onIntent,
                                        onJumpSettingAnchor = onJumpSettingAnchor,
                                        pendingEditTaskId = pendingEditTaskId,
                                        onConsumePendingEditTaskId = { pendingEditTaskId = null },
                                        showLogToggle = false,
                                        backEnabled = backEnabled,
                                        onOpenMapEditor = onOpenMapEditor,
                                        onOpenBlueprintManager = onOpenBlueprintManager,
                                        modifier = Modifier.fillMaxSize(),
                                    )
                                }

                                TasksSubTab.TOOLS -> TasksQuickToolsTab(
                                    projectReady = state.projectState is ProjectState.Ready,
                                    isLivePollingActive = isActivePage && backEnabled && state.runner.phase.isBusy,
                                    backendMode = backendMode,
                                    activeVirtualDisplayId = activeVirtualDisplayId,
                                    isFloatingMinimapActive = isFloatingMinimapActive,
                                    isFloatingLiveStatsEnabled = isFloatingLiveStatsEnabled,
                                    onOpenMapEditor = onOpenMapEditor,
                                    onToggleFloatingMinimap = onToggleFloatingMinimap,
                                    onToggleFloatingLiveStats = onToggleFloatingLiveStats,
                                    onOpenFishingStats = onOpenFishingStats,
                                    onOpenFlowerWorkbench = onOpenFlowerWorkbench,
                                    onOpenRecipeWorkbench = onOpenRecipeWorkbench,
                                    onOpenCompostTimer = onOpenCompostTimer,
                                    onOpenCropWorkbench = onOpenCropWorkbench,
                                    onOpenCreatureWorkbench = onOpenCreatureWorkbench,
                                    onOpenFootprintsHandbook = onOpenFootprintsHandbook,
                                    onOpenMusicWorkbench = onOpenMusicWorkbench,
                                    onOpenGalacticBazaar = onOpenGalacticBazaar,
                                    onOpenAggregator = onOpenAggregator,
                                    onOpenLocalGallery = onOpenLocalGallery,
                                    onOpenLivingWorkbench = onOpenLivingWorkbench,
                                    onOpenStarseaWorkbench = onOpenStarseaWorkbench,
                                    onOpenNeighborHandbook = onOpenNeighborHandbook,
                                    onOpenDailyChecklist = onOpenDailyChecklist,
                                    onOpenRedeemCodes = onOpenRedeemCodes,
                                    onOpenBlueprintManager = onOpenBlueprintManager,
                                    modifier = Modifier.fillMaxSize(),
                                )

                                TasksSubTab.LOGS -> RunLogPanel(
                                    entries = runLog,
                                    running = state.configurationLocked,
                                    onExport = onExportLogs,
                                    onClear = { onIntent(SessionIntent.ClearRunLog) },
                                    onOpenDiagnostics = { showLogsDiagnosticsSheet = true },
                                    modifier = Modifier.fillMaxSize(),
                                )
                            }
                        }
                    }
                }
                Spacer(Modifier.height(MaaDesignTokens.Spacing.xs))
                RunnerToggleButton(
                    state = state,
                    quickOptionsOpen = showQuickOptions,
                    onIntent = onIntent,
                    onToggleQuickOptions = { showQuickOptions = !showQuickOptions },
                    modifier = Modifier
                        .fillMaxWidth()
                        .tourAnchor(TourAnchor.TASKS_RUNNER_BAR),
                )
            }
        }
        BackHandler(
            enabled = activeSubTab != TasksSubTab.QUEUE &&
                backEnabled &&
                !showQuickOptions &&
                !showLogsDiagnosticsSheet,
        ) {
            activeSubTab = TasksSubTab.QUEUE
        }
        BackHandler(enabled = showQuickOptions && backEnabled) { showQuickOptions = false }
        if (showQuickOptions) {
            TasksQuickOptionsPanel(
                state = state,
                onIntent = onIntent,
                onDismiss = { showQuickOptions = false },
            )
        }
        if (showLogsDiagnosticsSheet) {
            LogsDiagnosticsSheetHost(
                latestResult = state.runner.latestResult,
                running = state.configurationLocked,
                runLog = runLog,
                onExportLogs = onExportLogs,
                onIntent = onIntent,
                onJumpSettingAnchor = onJumpSettingAnchor,
                onOpenTaskOptions = { taskId ->
                    pendingEditTaskId = taskId
                    activeSubTab = TasksSubTab.QUEUE
                },
                onDismiss = { showLogsDiagnosticsSheet = false },
            )
        }
    }
}

/**
 * 独立叶子宿主：隔离 [LiveRunMetricsBus] 与 [runLog] 订阅，避免诊断弹窗打开期间的高频更新牵连 [TasksContent] 整页重组。
 */
@Composable
private fun LogsDiagnosticsSheetHost(
    latestResult: ExecutionResult?,
    running: Boolean,
    runLog: () -> RunLogSnapshot,
    onExportLogs: () -> Unit,
    onIntent: (SessionIntent) -> Unit,
    onJumpSettingAnchor: (String) -> Unit,
    onOpenTaskOptions: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    val currentMetrics by LiveRunMetricsBus.state.collectAsState()
    val snapshot = runLog()
    val hasFailureResult = latestResult is ExecutionResult.CompletedWithFailures ||
        latestResult is ExecutionResult.Failed ||
        snapshot.all.any { it.kind == RunLogKind.Error || it.kind == RunLogKind.AgentError }
    RunDiagnosticsSheet(
        liveMetrics = currentMetrics,
        runLog = snapshot,
        running = running,
        initialTab = if (hasFailureResult) DIAG_TAB_ERRORS else DIAG_TAB_SUMMARY,
        onExportLogs = onExportLogs,
        onDismiss = onDismiss,
        onIntent = onIntent,
        onJumpSettingAnchor = onJumpSettingAnchor,
        onOpenTaskOptions = onOpenTaskOptions,
    )
}

/** 主导航滑动时预览坐标逐帧在变；停稳这么久才把它设给系统 */
private const val BOUNDS_SETTLE_MS = 150L
