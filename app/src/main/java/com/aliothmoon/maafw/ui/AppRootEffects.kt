package com.aliothmoon.maafw.ui

import android.content.Context
import android.widget.Toast
import androidx.compose.foundation.pager.PagerState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.platform.LocalContext
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.navigation.NavHostController
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.di.FloatingMinimapNavigator
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskCatalogItem
import com.aliothmoon.maafw.domain.requiresExperimentalGuardrail
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.overlay.FloatingLiveStatsCardController
import com.aliothmoon.maafw.overlay.FloatingMinimapController
import com.aliothmoon.maafw.overlay.OverlayController
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.ShizukuInstallHelper
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.SystemPermissionRequester
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.schedule.ExactAlarmSettings
import com.aliothmoon.maafw.schedule.ScheduleEffect
import com.aliothmoon.maafw.schedule.ScheduleHealthIssue
import com.aliothmoon.maafw.schedule.ScheduleIntent
import com.aliothmoon.maafw.schedule.ScheduleViewModel
import com.aliothmoon.maafw.session.SessionEffect
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.session.TaskSurface
import com.aliothmoon.maafw.settings.SettingsEffect
import com.aliothmoon.maafw.settings.SettingsViewModel
import com.aliothmoon.maafw.ui.navigation.Routes
import com.aliothmoon.maafw.ui.tasks.PreviewInteractiveState
import com.aliothmoon.maafw.ui.tasks.resolveInactivePreviewHintRes
import com.aliothmoon.maafw.ui.tasks.resolvePreviewInteractiveState
import com.aliothmoon.maafw.util.Misc
import kotlin.time.Duration.Companion.seconds
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * 集中消费根部一次性副作用流与生命周期刷新事件：
 * 悬浮窗导出请求、透明小地图展开导航、Session/Settings/Schedule Effect 与 ON_RESUME 定时环境重检。
 */
@Composable
internal fun AppRootEffectListeners(
    viewModel: SessionViewModel,
    scheduleViewModel: ScheduleViewModel,
    settingsViewModel: SettingsViewModel,
    overlayController: OverlayController,
    floatingMinimapNavigator: FloatingMinimapNavigator,
    screenSaverManager: ScreenSaverOverlayManager,
    pureBlackScreensaverManager: PureBlackScreensaverManager,
    onShowExportSheet: () -> Unit,
    onOpenMapEditor: (islandId: String?) -> Unit,
    onShowDiagnostics: (List<Diagnostic>) -> Unit,
    onConfirmCloseTargetApp: () -> Unit,
    onRequestRunLog: () -> Unit,
) {
    val context = LocalContext.current
    val latestShowExportSheet by rememberUpdatedState(onShowExportSheet)
    val latestOpenMapEditor by rememberUpdatedState(onOpenMapEditor)
    val latestShowDiagnostics by rememberUpdatedState(onShowDiagnostics)
    val latestConfirmCloseTargetApp by rememberUpdatedState(onConfirmCloseTargetApp)
    val latestRequestRunLog by rememberUpdatedState(onRequestRunLog)

    // 悬浮窗面板的「导出」：先把应用拉到前面，再由这条流打开 Activity 里的导出 sheet
    LaunchedEffect(overlayController) {
        overlayController.exportLogRequests.collect { latestShowExportSheet() }
    }
    // 透明小地图浮窗的「展开全屏编辑器」：将待选中岛屿透传给编辑器路由按需消费，避免顶层预构造 IslandMapViewModel
    LaunchedEffect(floatingMinimapNavigator) {
        floatingMinimapNavigator.expandRequests.collect { islandId ->
            latestOpenMapEditor(islandId)
        }
    }
    LaunchedEffect(Unit) {
        viewModel.effects.collect { effect ->
            when (effect) {
                // ShowMessage 由进程级 SessionMessagePresenter 打 Toast
                is SessionEffect.ShowMessage -> Unit

                is SessionEffect.ShowDiagnostics -> latestShowDiagnostics(effect.diagnostics)

                is SessionEffect.ConfirmStart -> Unit // 走 pendingConfirm 状态，不经一次性 effect
                SessionEffect.ConfirmCloseTargetApp -> latestConfirmCloseTargetApp()
                // 悬浮窗那份由 OverlayController 自己收
                is SessionEffect.ShowRunLog -> if (effect.surface == TaskSurface.InApp) latestRequestRunLog()

                // 拉起外部 Activity 要 Context，只能落在 Route 层
                SessionEffect.InstallShizuku -> ShizukuInstallHelper.installShizuku(context)
                SessionEffect.OpenShizuku -> ShizukuInstallHelper.openShizuku(context)

                // 控制层挂在 WindowManager 上、跨 Activity 存活，由 Application 级单例持有
                SessionEffect.ShowOverlay -> overlayController.show()
                SessionEffect.ShowScreenSaver -> screenSaverManager.show()
                SessionEffect.ShowBlackScreensaver -> pureBlackScreensaverManager.show()

                SessionEffect.RestartApp -> Misc.restartApp(context)

                is SessionEffect.RequestSystemPermission -> {
                    // 系统权限页以调用方 Activity 为宿主；拿不到就只能放弃这次请求
                    val activity = context.findActivity()
                    if (activity != null) {
                        SystemPermissionRequester.request(activity, effect.permission)
                        viewModel.onIntent(SessionIntent.RefreshPermissions)
                    }
                }
            }
        }
    }

    LaunchedEffect(Unit) {
        settingsViewModel.effects.collect { effect ->
            when (effect) {
                is SettingsEffect.ShowMessage ->
                    Toast.makeText(context, effect.message.resolve(context), Toast.LENGTH_SHORT).show()
            }
        }
    }

    LaunchedEffect(Unit) {
        scheduleViewModel.effects.collect { effect ->
            when (effect) {
                // 系统页还在启动，此刻重读仍是改动前的值
                ScheduleEffect.RequestExactAlarmPermission -> ExactAlarmSettings.open(context)
            }
        }
    }

    // Activity 进出都会走这里；系统精确闹钟页没有结果回调
    val scheduleLifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(scheduleLifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                scheduleViewModel.onIntent(ScheduleIntent.RefreshEnvironment)
            }
        }
        scheduleLifecycleOwner.lifecycle.addObserver(observer)
        onDispose { scheduleLifecycleOwner.lifecycle.removeObserver(observer) }
    }
}

/** 健康卡与保存后引导的修复入口：授权动作仍走 Session 那条路（先代授、不成再跳系统页） */
internal fun dispatchScheduleIssueFix(
    issue: ScheduleHealthIssue,
    backend: RemoteBackend,
    onSessionIntent: (SessionIntent) -> Unit,
    onScheduleIntent: (ScheduleIntent) -> Unit,
    onOpenWakeUnlock: () -> Unit,
) {
    when (issue) {
        // Shizuku 没在跑只能去它自己的界面启动；Root 不可用多半是 su 还没给，代授一次
        ScheduleHealthIssue.BACKEND_DOWN -> onSessionIntent(
            when (backend) {
                RemoteBackend.SHIZUKU -> SessionIntent.OpenShizuku
                RemoteBackend.ACCESSIBILITY -> SessionIntent.RequestSystemPermission(SystemPermission.Accessibility)
                RemoteBackend.ROOT -> SessionIntent.RequestRemoteAccess
            },
        )
        ScheduleHealthIssue.BACKEND -> onSessionIntent(SessionIntent.RequestRemoteAccess)
        ScheduleHealthIssue.BATTERY -> onSessionIntent(
            SessionIntent.RequestSystemPermission(SystemPermission.BatteryWhitelist),
        )
        ScheduleHealthIssue.NOTIFICATION -> onSessionIntent(
            SessionIntent.RequestSystemPermission(SystemPermission.Notification),
        )
        ScheduleHealthIssue.OVERLAY -> onSessionIntent(
            SessionIntent.RequestSystemPermission(SystemPermission.Overlay),
        )
        ScheduleHealthIssue.EXACT_ALARM ->
            onScheduleIntent(ScheduleIntent.RequestExactAlarmPermission)
        ScheduleHealthIssue.WAKE_CREDENTIAL -> onOpenWakeUnlock()
    }
}

/** 切换透明小地图悬浮窗，按当前后端、虚拟屏与悬浮窗权限给出对应提示 */
internal fun toggleFloatingMinimapOverlay(
    enable: Boolean,
    context: Context,
    viewModel: SessionViewModel,
    targetIslandId: String?,
    floatingMinimapController: FloatingMinimapController,
    activeVirtualDisplayId: Int,
) {
    if (!enable) {
        floatingMinimapController.dismiss()
        return
    }
    val latestSession = viewModel.uiState.value
    val backendMode = PetitAgentEnv.backendModeValue(latestSession.remoteAccess.configuredBackend)
    val shown = floatingMinimapController.show(
        islandId = targetIslandId,
        backendMode = backendMode,
        activeVirtualDisplayId = activeVirtualDisplayId,
        onNoCachedIsland = {
            Toast.makeText(
                context,
                context.getString(R.string.map_empty_title),
                Toast.LENGTH_SHORT,
            ).show()
        },
    )
    if (!shown) {
        when {
            latestSession.remoteAccess.configuredBackend == RemoteBackend.ACCESSIBILITY ->
                Toast.makeText(
                    context,
                    context.getString(R.string.map_floating_disabled_accessibility),
                    Toast.LENGTH_SHORT,
                ).show()
            !FloatingMinimapController.canEnableFloatingMinimap(backendMode, activeVirtualDisplayId) ->
                Toast.makeText(
                    context,
                    context.getString(R.string.map_floating_disabled_no_vd),
                    Toast.LENGTH_SHORT,
                ).show()
            !android.provider.Settings.canDrawOverlays(context) ->
                viewModel.onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Overlay))
            else ->
                Toast.makeText(
                    context,
                    context.getString(R.string.map_empty_title),
                    Toast.LENGTH_SHORT,
                ).show()
        }
    }
}

/**
 * 切换轻量实时统计悬浮卡默认关闭开关：
 * - 严守虚拟屏物理隔离，无障碍模式直接拒绝；
 * - 未授悬浮窗权限时走系统授权页而不强行索要额外前台权限；
 * - 开启且当前任务正在虚拟屏运行时立即显示，关闭时立即撤窗。
 */
internal fun toggleFloatingLiveStatsOverlay(
    enable: Boolean,
    context: Context,
    scope: CoroutineScope,
    viewModel: SessionViewModel,
    appSettings: AppSettingsGateway,
    floatingLiveStatsCardController: FloatingLiveStatsCardController,
    activeVirtualDisplayId: Int,
) {
    if (!enable) {
        scope.launch { appSettings.setFloatingLiveStatsCardEnabled(false) }
        floatingLiveStatsCardController.dismiss()
        return
    }
    val latestSession = viewModel.uiState.value
    val configuredBackend = latestSession.remoteAccess.configuredBackend
    if (configuredBackend == RemoteBackend.ACCESSIBILITY) {
        Toast.makeText(
            context,
            context.getString(R.string.map_floating_disabled_accessibility),
            Toast.LENGTH_SHORT,
        ).show()
        return
    }
    if (!android.provider.Settings.canDrawOverlays(context)) {
        viewModel.onIntent(SessionIntent.RequestSystemPermission(SystemPermission.Overlay))
        return
    }
    scope.launch { appSettings.setFloatingLiveStatsCardEnabled(true) }
    val backendMode = PetitAgentEnv.backendModeValue(configuredBackend)
    if (latestSession.runner.phase.isBusy &&
        FloatingLiveStatsCardController.canShowLiveStatsCard(backendMode, activeVirtualDisplayId)
    ) {
        floatingLiveStatsCardController.show(configuredBackend, activeVirtualDisplayId)
    }
}

/** 通过既有 SessionViewModel / RunLauncher 流程拉起单次建图或增量更新任务 */
internal fun launchIslandMapTask(
    taskName: String,
    context: Context,
    scope: CoroutineScope,
    viewModel: SessionViewModel,
    navController: NavHostController,
    pagerState: PagerState,
) {
    val latest = viewModel.uiState.value
    val active = latest.activeConfiguration
    when {
        latest.configurationLocked ->
            Toast.makeText(context, context.getString(R.string.msg_locked_while_running), Toast.LENGTH_SHORT).show()
        active != null -> {
            scope.launch {
                val tail = active.tasks.lastOrNull()
                val targetInstanceId = if (tail?.taskName == taskName) {
                    if (!tail.enabled) {
                        viewModel.onIntent(SessionIntent.ToggleTask(active.id, tail.instanceId, true))
                        val enabledState = withTimeoutOrNull(2_000L) {
                            viewModel.uiState.first { s ->
                                s.activeConfiguration?.tasks?.any {
                                    it.instanceId == tail.instanceId && it.enabled
                                } == true
                            }
                        }
                        if (enabledState == null) null else tail.instanceId
                    } else {
                        tail.instanceId
                    }
                } else {
                    val existingIds = active.tasks.mapTo(HashSet(active.tasks.size)) { it.instanceId }
                    viewModel.onIntent(SessionIntent.ConfirmAddTasks(active.id, listOf(taskName)))
                    val updated = withTimeoutOrNull(2_000L) {
                        viewModel.uiState.first { s ->
                            s.activeConfiguration?.tasks?.any {
                                it.taskName == taskName && it.instanceId !in existingIds
                            } == true
                        }
                    }
                    updated?.activeConfiguration?.tasks
                        ?.lastOrNull { it.taskName == taskName && it.instanceId !in existingIds }
                        ?.instanceId
                }
                if (targetInstanceId != null) {
                    navController.popBackStack(Routes.ISLAND_MAP_EDITOR, inclusive = true)
                    pagerState.animateScrollToPage(TopDestination.Tasks.ordinal)
                    viewModel.onIntent(SessionIntent.Start(range = TaskRange.From(targetInstanceId)))
                }
            }
        }
    }
}

/** 发起岛屿建图任务前执行锁定/目录与实验任务确认护栏 */
internal fun handleRunIslandMapTask(
    taskName: String,
    context: Context,
    viewModel: SessionViewModel,
    onRequireExperimentalConfirm: (TaskCatalogItem) -> Unit,
    onLaunch: (String) -> Unit,
) {
    val latest = viewModel.uiState.value
    val active = latest.activeConfiguration
    val catalogItem = latest.taskCatalog.asSequence()
        .flatMap { it.tasks.asSequence() }
        .firstOrNull { it.taskName == taskName }
    when {
        latest.configurationLocked ->
            Toast.makeText(context, context.getString(R.string.msg_locked_while_running), Toast.LENGTH_SHORT).show()
        active == null ->
            Toast.makeText(context, context.getString(R.string.msg_project_not_loaded), Toast.LENGTH_SHORT).show()
        catalogItem == null ->
            Toast.makeText(context, context.getString(R.string.msg_no_executable_tasks), Toast.LENGTH_SHORT).show()
        requiresExperimentalGuardrail(
            maturity = catalogItem.maturity,
            enabling = true,
            experimentalTasksEnabled = latest.experimentalTasksEnabled,
            acknowledgedInSession = taskName in latest.acknowledgedExperimentalTasks,
        ) -> onRequireExperimentalConfirm(catalogItem)
        else -> onLaunch(taskName)
    }
}

/**
 * 复用既有 [SessionViewModel] / [TaskRange.Only] 单跑链路启动单个任务（可选先行写入任务选项）：
 * - 校验配置未锁定、项目已就绪且任务存在于目录；
 * - 优先复用当前配置中已有的同任务实例，缺失时先追加实例并等待其落入状态；
 * - 依次派发 [optionWrites]（`SessionViewModel` 通过 FIFO Channel 串行消费，确保写盘先于 `Start`）；
 * - 退回主标签栏并切至任务页，以 [TaskRange.Only] 仅单跑该任务而不牵连队列中其它已勾选任务。
 */
internal fun launchSingleTaskWithOptions(
    taskName: String,
    context: Context,
    scope: CoroutineScope,
    viewModel: SessionViewModel,
    navController: NavHostController,
    pagerState: PagerState,
    optionWrites: Map<String, OptionValue> = emptyMap(),
) {
    val latest = viewModel.uiState.value
    val active = latest.activeConfiguration
    val catalogItem = latest.taskCatalog.asSequence()
        .flatMap { it.tasks.asSequence() }
        .firstOrNull { it.taskName == taskName }
    when {
        latest.configurationLocked -> {
            Toast.makeText(context, context.getString(R.string.msg_locked_while_running), Toast.LENGTH_SHORT).show()
            return
        }
        active == null -> {
            Toast.makeText(context, context.getString(R.string.msg_project_not_loaded), Toast.LENGTH_SHORT).show()
            return
        }
        catalogItem == null -> {
            Toast.makeText(context, context.getString(R.string.msg_no_executable_tasks), Toast.LENGTH_SHORT).show()
            return
        }
    }
    scope.launch {
        val existing = active.tasks.firstOrNull {
            it.taskName == taskName && it.enabled && !it.missingDefinition
        } ?: active.tasks.firstOrNull {
            it.taskName == taskName && !it.missingDefinition
        }
        val targetInstanceId = if (existing != null) {
            existing.instanceId
        } else {
            val existingIds = active.tasks.mapTo(HashSet(active.tasks.size)) { it.instanceId }
            viewModel.onIntent(SessionIntent.ConfirmAddTasks(active.id, listOf(taskName)))
            val updated = withTimeoutOrNull(2_000L) {
                viewModel.uiState.first { s ->
                    s.activeConfiguration?.tasks?.any {
                        it.taskName == taskName && it.instanceId !in existingIds
                    } == true
                }
            }
            updated?.activeConfiguration?.tasks
                ?.lastOrNull { it.taskName == taskName && it.instanceId !in existingIds }
                ?.instanceId
        }
        if (targetInstanceId == null) {
            Toast.makeText(context, context.getString(R.string.msg_no_executable_tasks), Toast.LENGTH_SHORT).show()
            return@launch
        }
        for ((optionName, optionValue) in optionWrites) {
            viewModel.onIntent(
                SessionIntent.SetTaskOption(
                    configurationId = active.id,
                    taskInstanceId = targetInstanceId,
                    optionName = optionName,
                    value = optionValue,
                ),
            )
        }
        // 清理全部推入式二级页回主界面，避免从多层二级页（如每日清单 -> 生活工作台）发起单跑时被下层页遮挡
        navController.popBackStack(Routes.HOME, inclusive = false)
        pagerState.animateScrollToPage(TopDestination.Tasks.ordinal)
        viewModel.onIntent(SessionIntent.Start(range = TaskRange.Only(targetInstanceId)))
    }
}

/** 进入实时预览全屏前校验虚拟屏活跃状态，消除 2s 轮询空窗并在无活跃屏时提示原因 */
internal fun handleEnterFullscreenPreview(
    context: Context,
    scope: CoroutineScope,
    servicePort: PrivilegedServicePort,
    stateProvider: () -> SessionUiState,
    activeVirtualDisplayId: Int,
    hadActiveVirtualDisplay: () -> Boolean,
    onVirtualDisplayIdUpdated: (Int) -> Unit,
    onMarkHadActiveVirtualDisplay: () -> Unit,
    onEnterFullscreen: () -> Unit,
) {
    val initialState = stateProvider()
    val currentInteractive = resolvePreviewInteractiveState(
        runMode = initialState.runMode,
        privilegedConnected = initialState.privilegedServiceConnected,
        activeVirtualDisplayId = activeVirtualDisplayId,
        watchdogState = initialState.watchdogState,
        running = initialState.runner.phase.isBusy,
        hadActiveVirtualDisplay = hadActiveVirtualDisplay(),
    )
    if (currentInteractive == PreviewInteractiveState.INTERACTIVE) {
        onEnterFullscreen()
    } else if (initialState.runMode == RunMode.BACKGROUND && initialState.privilegedServiceConnected) {
        // 进入全屏前即时回读一次虚拟屏 ID，消除 2s 轮询空窗；确认无活跃屏则明确提示而非静默无响应
        scope.launch {
            val liveVdId = servicePort.callWithTimeout(1.seconds) { it.virtualDisplayId }
                ?: DefaultDisplayConfig.DISPLAY_NONE
            onVirtualDisplayIdUpdated(liveVdId)
            if (liveVdId > 0) {
                onMarkHadActiveVirtualDisplay()
                onEnterFullscreen()
            } else {
                val latestState = stateProvider()
                val resolved = resolvePreviewInteractiveState(
                    runMode = latestState.runMode,
                    privilegedConnected = latestState.privilegedServiceConnected,
                    activeVirtualDisplayId = liveVdId,
                    watchdogState = latestState.watchdogState,
                    running = latestState.runner.phase.isBusy,
                    hadActiveVirtualDisplay = hadActiveVirtualDisplay(),
                )
                Toast.makeText(
                    context,
                    context.getString(resolveInactivePreviewHintRes(resolved)),
                    Toast.LENGTH_SHORT,
                ).show()
            }
        }
    } else {
        Toast.makeText(
            context,
            context.getString(resolveInactivePreviewHintRes(currentInteractive)),
            Toast.LENGTH_SHORT,
        ).show()
    }
}
