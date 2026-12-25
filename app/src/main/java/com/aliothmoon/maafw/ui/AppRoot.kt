package com.aliothmoon.maafw.ui

import android.view.WindowManager
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.consumeWindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.layout
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.zIndex
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LifecycleStartEffect
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.composable
import androidx.navigation.compose.currentBackStackEntryAsState
import androidx.navigation.compose.rememberNavController
import com.aliothmoon.maafw.announcement.AnnouncementRepository
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.di.FloatingMinimapNavigator
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskCatalogItem
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.overlay.FloatingMinimapController
import com.aliothmoon.maafw.overlay.OverlayController
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverContent
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.schedule.ScheduleHealthIssue
import com.aliothmoon.maafw.schedule.ScheduleViewModel
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.settings.SettingsViewModel
import com.aliothmoon.maafw.settings.search.SettingLocation
import com.aliothmoon.maafw.settings.search.SettingSearchNavigator
import com.aliothmoon.maafw.theme.LocalReduceMotion
import com.aliothmoon.maafw.theme.MaaFwTheme
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.WallpaperHost
import com.aliothmoon.maafw.ui.blueprint.BlueprintPackManagerSheet
import com.aliothmoon.maafw.ui.components.DefaultGuidedTourSteps
import com.aliothmoon.maafw.ui.components.GuidedTourOverlay
import com.aliothmoon.maafw.ui.components.LocalActiveTourAnchor
import com.aliothmoon.maafw.ui.components.LocalTourAnchorRegistry
import com.aliothmoon.maafw.ui.components.TourAnchorRegistry
import com.aliothmoon.maafw.ui.components.clearFocusOnBlankTap
import com.aliothmoon.maafw.ui.home.HomeScreen
import com.aliothmoon.maafw.ui.logs.LogExportController
import com.aliothmoon.maafw.ui.navigation.Routes
import com.aliothmoon.maafw.ui.pip.LocalIsInPip
import com.aliothmoon.maafw.ui.schedule.ScheduleScreen
import com.aliothmoon.maafw.ui.settings.ConfigBackupAction
import com.aliothmoon.maafw.ui.settings.ConfigBackupController
import com.aliothmoon.maafw.ui.settings.RedeemCodesScreen
import com.aliothmoon.maafw.ui.settings.SettingsScreen
import com.aliothmoon.maafw.ui.tasks.FullscreenPreview
import com.aliothmoon.maafw.ui.tasks.TasksScreen
import com.aliothmoon.maafw.ui.tasks.rememberMovablePreview
import com.aliothmoon.maafw.wallpaper.WallpaperStore
import kotlin.time.Duration.Companion.seconds
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import org.koin.androidx.compose.koinViewModel
import org.koin.compose.koinInject

/** Route：收集 state、消费 Effect、承载四个主 tab 与二级页面的 NavHost；Session VM 是进程级单例 */
@Composable
fun AppRoot(
    onDarkThemeChanged: (Boolean) -> Unit,
    viewModel: SessionViewModel = koinInject(),
    scheduleViewModel: ScheduleViewModel = koinViewModel(),
    settingsViewModel: SettingsViewModel = koinViewModel(),
    islandMapViewModel: IslandMapViewModel = koinViewModel(),
    overlayController: OverlayController = koinInject(),
    floatingMinimapController: FloatingMinimapController = koinInject(),
    floatingMinimapNavigator: FloatingMinimapNavigator = koinInject(),
    servicePort: PrivilegedServicePort = koinInject(),
    screenSaverManager: ScreenSaverOverlayManager = koinInject(),
    pureBlackScreensaverManager: PureBlackScreensaverManager = koinInject(),
    searchNavigator: SettingSearchNavigator = koinInject(),
    wallpaperStore: WallpaperStore = koinInject(),
    announcementRepository: AnnouncementRepository = koinInject(),
) {
    val state by viewModel.uiState.collectAsStateWithLifecycle()
    val scheduleState by scheduleViewModel.uiState.collectAsStateWithLifecycle()
    val settingsState by settingsViewModel.uiState.collectAsStateWithLifecycle()
    val islandMapState by islandMapViewModel.uiState.collectAsStateWithLifecycle()
    val announcementState by announcementRepository.uiState.collectAsStateWithLifecycle()
    val isFloatingMinimapActive by floatingMinimapController.isShowing.collectAsStateWithLifecycle()
    val blackScreensaverFallback by pureBlackScreensaverManager.inAppFallbackActive.collectAsStateWithLifecycle()
    // 触点与运行日志各自单独一条流，不并进 SessionUiState（见 SessionViewModel）
    // 刻意不用 by 解构：在这一层读就等于让整棵树跟着触摸与日志频率重组，
    // 往下传取值函数，读推迟到真正显示它们的叶子
    val previewMarkersState = viewModel.previewMarkers.collectAsStateWithLifecycle()
    val gameFpsState = viewModel.gameFps.collectAsStateWithLifecycle()
    val previewSurfaceEpochState = viewModel.previewSurfaceEpoch.collectAsStateWithLifecycle()
    val runLogState = viewModel.runLog.collectAsStateWithLifecycle()

    // 语言重载唯一触发点：App/系统切语言都经 Activity 重建后到此
    val localeTag = LocalConfiguration.current.locales[0]?.toLanguageTag().orEmpty()
    var lastLocaleTag by rememberSaveable { mutableStateOf(localeTag) }
    LaunchedEffect(localeTag) {
        if (lastLocaleTag != localeTag) {
            lastLocaleTag = localeTag
            viewModel.onIntent(SessionIntent.LocaleChanged)
        }
    }

    val darkTheme = when (state.themeMode) {
        ThemeMode.System -> isSystemInDarkTheme()
        ThemeMode.Light -> false
        ThemeMode.Dark, ThemeMode.PureDark -> true
    }
    LaunchedEffect(darkTheme) { onDarkThemeChanged(darkTheme) }

    MaaFwTheme(
        themeStyle = state.themeStyle,
        darkTheme = darkTheme,
        pureBlack = state.themeMode == ThemeMode.PureDark,
        customThemeConfig = state.customThemeConfig,
    ) {
        val screenSaverShowingState = screenSaverManager.isShowing.collectAsStateWithLifecycle()
        val pureBlackShowingState = pureBlackScreensaverManager.isShowing.collectAsStateWithLifecycle()
        // 小窗与全屏同一套路数：主树原样留着，只把 movableContent 借给下面的小窗宿主
        val isInPip = LocalIsInPip.current

        // NavHost 只承载二级页面；主 tab 仍由下面的 HorizontalPager 渲染
        val navController = rememberNavController()
        val navBackStackEntry by navController.currentBackStackEntryAsState()
        // 首帧 backStackEntry 还没就绪，那时必然停在 startDestination
        val currentRoute = navBackStackEntry?.destination?.route
        val onSubPage = currentRoute != null && currentRoute !in Routes.mainTabs
        val pagerState = rememberPagerState(pageCount = { TopDestination.entries.size })

        // 预览面的所有权在这一层：全屏宿主必须在 Scaffold 之外才能盖住底部 tab 栏，
        // 而 movableContent 要求内嵌与全屏两处调用点同属一棵组合树
        var previewFullscreen by rememberSaveable { mutableStateOf(false) }
        var previewSurfaceReady by remember { mutableStateOf(false) }
        // pipEligible 已排除全屏态，但 setPictureInPictureParams 要跨进程生效，
        // 点开全屏后立刻按 Home 仍可能带着全屏态进小窗，进去就退掉；同时切换 20 FPS 限频
        LaunchedEffect(isInPip) {
            viewModel.onIntent(SessionIntent.SetPreviewPipMode(isInPip))
            if (isInPip) previewFullscreen = false
        }
        // App 在前台时持有空闲虚拟屏续命，避开离页停投后 Android 14/15 独立显示组休眠叫不醒
        LifecycleStartEffect(Unit) {
            viewModel.onIntent(SessionIntent.SetPreviewHeld(true))
            onStopOrDispose { viewModel.onIntent(SessionIntent.SetPreviewHeld(false)) }
        }
        val previewContent = state.previewResolution?.let { resolution ->
            rememberMovablePreview(
                resolution = resolution,
                markers = { previewMarkersState.value },
                fps = { gameFpsState.value },
                surfaceEpoch = { previewSurfaceEpochState.value },
                // 离页、进二级页或软件/纯黑屏保盖着时隐藏 SurfaceView 让远端停投；全屏与画中画保持显示
                hidePreview = {
                    !previewFullscreen && !isInPip && (
                        pagerState.settledPage != TopDestination.Tasks.ordinal ||
                            onSubPage ||
                            screenSaverShowingState.value ||
                            pureBlackShowingState.value
                    )
                },
                // 画中画武装不等 setFixedSize 那一轮，搬家时少 50ms 空窗
                onSurfaceCreated = { previewSurfaceReady = true },
                onSurfaceAvailable = {
                    viewModel.onIntent(SessionIntent.AttachPreviewSurface(it))
                },
                onSurfaceDestroyed = {
                    previewSurfaceReady = false
                    viewModel.onIntent(SessionIntent.DetachPreviewSurface)
                },
            )
        }
        // 项目重载后分辨率可能变；此时全屏没有内容可显示，先退回来
        LaunchedEffect(previewContent) {
            if (previewContent == null) previewFullscreen = false
        }
        val scope = rememberCoroutineScope()
        var diagnosticsDialog by remember { mutableStateOf<List<Diagnostic>?>(null) }
        var confirmCloseTargetApp by remember { mutableStateOf(false) }
        // 递增即「打开任务页日志」；Saveable 免得转屏后 TaskWorkspace 把同一次当成新的
        var runLogRequest by rememberSaveable { mutableIntStateOf(0) }
        var exportSheetVisible by remember { mutableStateOf(false) }
        var showBlueprintPackSheet by rememberSaveable { mutableStateOf(false) }
        var configBackupAction by remember { mutableStateOf<ConfigBackupAction?>(null) }
        var pendingExperimentalMapTask by remember { mutableStateOf<TaskCatalogItem?>(null) }

        // 从触发日志过来时栈上已有日志页，再推一层；单顶避免连点叠两页
        val openWakeUnlock: () -> Unit = {
            navController.navigate(Routes.SCHEDULE_WAKE_UNLOCK) { launchSingleTop = true }
        }
        val fixScheduleIssue: (ScheduleHealthIssue) -> Unit = { issue ->
            dispatchScheduleIssueFix(
                issue = issue,
                backend = scheduleState.backend,
                onSessionIntent = viewModel::onIntent,
                onScheduleIntent = scheduleViewModel::onIntent,
                onOpenWakeUnlock = openWakeUnlock,
            )
        }

        val context = LocalContext.current
        val backendMode = PetitAgentEnv.backendModeValue(state.remoteAccess.configuredBackend)
        var activeVirtualDisplayId by remember { mutableIntStateOf(DefaultDisplayConfig.DISPLAY_NONE) }
        var hadActiveVirtualDisplay by remember { mutableStateOf(false) }
        val isMapUiVisible = currentRoute == Routes.ISLAND_MAP_EDITOR ||
            (pagerState.settledPage == TopDestination.Tasks.ordinal && !onSubPage)

        // PI 解包就绪后刷新一次岛屿缓存列表，避免冷启动首帧 installedDir() 尚未提交
        LaunchedEffect(state.projectState is ProjectState.Ready) {
            if (state.projectState is ProjectState.Ready) {
                islandMapViewModel.refreshIslands()
            }
        }

        // 先无网加载本地公告缓存；开启自动拉取时轻微延后避开首帧竞争再触发受冷却保护的两阶段同步
        LaunchedEffect(announcementRepository) {
            announcementRepository.ensureOfflineLoaded()
        }
        LaunchedEffect(announcementRepository, settingsState.autoFetchAnnouncements) {
            if (settingsState.autoFetchAnnouncements) {
                delay(800L)
                announcementRepository.syncOnStartupIfEnabled()
            }
        }

        // 跟踪后台虚拟屏 displayId 并实时执行浮窗隔离：无障碍或虚拟屏停止时立即撤窗
        LaunchedEffect(
            state.remoteAccess.configuredBackend,
            state.privilegedServiceConnected,
            state.runMode,
            state.runner.phase,
            state.watchdogState,
            isMapUiVisible,
            isFloatingMinimapActive,
            previewFullscreen,
        ) {
            if (state.remoteAccess.configuredBackend == RemoteBackend.ACCESSIBILITY || !state.privilegedServiceConnected) {
                activeVirtualDisplayId = DefaultDisplayConfig.DISPLAY_NONE
                hadActiveVirtualDisplay = false
                floatingMinimapController.enforceIsolation(backendMode, activeVirtualDisplayId)
                return@LaunchedEffect
            }
            if (state.runMode != RunMode.BACKGROUND) {
                hadActiveVirtualDisplay = false
            }
            while (isActive) {
                val vdId = servicePort.callWithTimeout(2.seconds) { it.virtualDisplayId }
                    ?: DefaultDisplayConfig.DISPLAY_NONE
                val vdChanged = vdId != activeVirtualDisplayId
                activeVirtualDisplayId = vdId
                if (vdId > 0) {
                    hadActiveVirtualDisplay = true
                }
                if (vdChanged || previewFullscreen) {
                    viewModel.resyncPreviewCoordinateSource()
                }
                floatingMinimapController.enforceIsolation(backendMode, vdId)
                if (!isMapUiVisible && !isFloatingMinimapActive && !previewFullscreen) break
                delay(2_000L)
            }
        }

        // 任务页可见且正在运行时轮询小地图位姿（编辑器页由 IslandMapEditorScreen 自己管理）
        val pollOnTasksTab = pagerState.settledPage == TopDestination.Tasks.ordinal &&
            !onSubPage &&
            state.runner.phase.isBusy
        LaunchedEffect(currentRoute, pollOnTasksTab) {
            if (currentRoute == Routes.ISLAND_MAP_EDITOR) return@LaunchedEffect
            if (pollOnTasksTab) {
                // 等待编辑器退场转场完成后的 DisposableEffect.onDispose，防止刚开启就被停掉
                delay(400L)
                islandMapViewModel.startLivePolling()
            } else {
                islandMapViewModel.stopLivePolling()
            }
        }

        val openMapEditor: () -> Unit = {
            navController.navigate(Routes.ISLAND_MAP_EDITOR) { launchSingleTop = true }
        }
        val openFishingStats: () -> Unit = {
            navController.navigate(Routes.FISHING_STATS) { launchSingleTop = true }
        }
        val openFlowerWorkbench: () -> Unit = {
            navController.navigate(Routes.FLOWER_WORKBENCH) { launchSingleTop = true }
        }
        val openRecipeWorkbench: () -> Unit = {
            navController.navigate(Routes.RECIPE_WORKBENCH) { launchSingleTop = true }
        }
        val openCompostTimer: () -> Unit = {
            navController.navigate(Routes.COMPOST_TIMER) { launchSingleTop = true }
        }
        val openGalacticBazaar: () -> Unit = {
            navController.navigate(Routes.GALACTIC_BAZAAR) { launchSingleTop = true }
        }
        val openLocalGallery: () -> Unit = {
            navController.navigate(Routes.LOCAL_GALLERY) { launchSingleTop = true }
        }
        val openRedeemCodes: () -> Unit = {
            navController.navigate(Routes.REDEEM_CODES) { launchSingleTop = true }
        }
        val openAnnouncements: () -> Unit = {
            navController.navigate(Routes.ANNOUNCEMENTS) { launchSingleTop = true }
        }
        val toggleFloatingMinimap: (Boolean) -> Unit = { enable ->
            toggleFloatingMinimapOverlay(
                enable = enable,
                context = context,
                viewModel = viewModel,
                islandMapViewModel = islandMapViewModel,
                floatingMinimapController = floatingMinimapController,
                activeVirtualDisplayId = activeVirtualDisplayId,
            )
        }
        val launchMapTask: (String) -> Unit = { taskName ->
            launchIslandMapTask(
                taskName = taskName,
                context = context,
                scope = scope,
                viewModel = viewModel,
                navController = navController,
                pagerState = pagerState,
            )
        }
        val runMapTask: (String) -> Unit = { taskName ->
            handleRunIslandMapTask(
                taskName = taskName,
                context = context,
                viewModel = viewModel,
                onRequireExperimentalConfirm = { pendingExperimentalMapTask = it },
                onLaunch = launchMapTask,
            )
        }

        AppRootEffectListeners(
            viewModel = viewModel,
            scheduleViewModel = scheduleViewModel,
            settingsViewModel = settingsViewModel,
            islandMapViewModel = islandMapViewModel,
            overlayController = overlayController,
            floatingMinimapNavigator = floatingMinimapNavigator,
            screenSaverManager = screenSaverManager,
            pureBlackScreensaverManager = pureBlackScreensaverManager,
            onShowExportSheet = { exportSheetVisible = true },
            onOpenMapEditor = openMapEditor,
            onShowDiagnostics = { diagnosticsDialog = it },
            onConfirmCloseTargetApp = { confirmCloseTargetApp = true },
            onRequestRunLog = { runLogRequest++ },
        )

        // 刻意不进快照：只在测量里读写，做成 State 就是测量期写入引发的重组
        val fullWindow = remember { intArrayOf(0, 0) }

        val wallpaperImage by wallpaperStore.image.collectAsStateWithLifecycle()
        val wallpaperSettings by wallpaperStore.settings.collectAsStateWithLifecycle()
        // 背景跟着主 tab 横移；读在 graphicsLayer 里，滑动只重铺图层不重组
        val wallpaperParallax = remember(pagerState) {
            {
                val last = pagerState.pageCount - 1
                if (last <= 0) 0f
                else (pagerState.currentPage + pagerState.currentPageOffsetFraction) / last * 2f - 1f
            }
        }

        val tourRegistry = remember { TourAnchorRegistry() }
        var guidedTourVisible by rememberSaveable { mutableStateOf(false) }
        var guidedTourStep by rememberSaveable { mutableIntStateOf(0) }

        // 整窗的空白失焦铺在这一层；另开窗口的（sheet、Dialog）不在这棵命中树里，各自挂
        CompositionLocalProvider(
            LocalTourAnchorRegistry provides tourRegistry,
            LocalActiveTourAnchor provides (
                if (guidedTourVisible) DefaultGuidedTourSteps.getOrNull(guidedTourStep)?.anchor else null
                ),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .clearFocusOnBlankTap()
                    // 小窗期间钉在进小窗前的窗口尺寸下测量：按巴掌大重排会让任务列表丢掉视口外的行
                    .layout { measurable, constraints ->
                        val pinned = isInPip && fullWindow[0] > 0
                        if (!pinned) {
                            fullWindow[0] = constraints.maxWidth
                            fullWindow[1] = constraints.maxHeight
                        }
                        val placeable = measurable.measure(
                            if (pinned) Constraints.fixed(fullWindow[0], fullWindow[1]) else constraints,
                        )
                        layout(constraints.maxWidth, constraints.maxHeight) { placeable.place(0, 0) }
                    },
            ) {
                // 主 tab 与二级页面共用一张背景；弹窗另开窗口，在这层之外，配色仍是不透明的
                WallpaperHost(image = wallpaperImage, settings = wallpaperSettings, parallax = wallpaperParallax) {
                    Scaffold(
                        modifier = Modifier.fillMaxSize(),
                        containerColor = MaterialTheme.colorScheme.background,
                        bottomBar = {
                            MaaBottomNavBar(
                                currentPage = pagerState.currentPage,
                                onSelectPage = { index -> scope.launch { pagerState.animateScrollToPage(index) } },
                            )
                        },
                    ) { padding ->
                        // 首帧保持 1 不拖慢冷启动；350ms 后常驻全部 4 个主 tab，消除跨页（如首页↔设置）切页现组合掉帧
                        var beyondPageCount by remember { mutableIntStateOf(1) }
                        LaunchedEffect(Unit) {
                            delay(350L)
                            beyondPageCount = (TopDestination.entries.size - 1).coerceAtLeast(1)
                        }
                        HorizontalPager(
                            state = pagerState,
                            beyondViewportPageCount = beyondPageCount,
                            modifier = Modifier
                                .fillMaxSize()
                                .padding(padding)
                                // 页内 imePadding 量的是到窗口底边的距离，而这里的底边已经被底栏顶高了一截；
                                // 不声明这份已让位的 inset，页内就会多减一个底栏，正文与键盘之间空出一条
                                // 键盘让位交给具体页去挂：挂在这里等于每帧重测四个 tab
                                .consumeWindowInsets(padding),
                        ) { page ->
                            when (TopDestination.entries[page]) {
                                TopDestination.Home -> HomeScreen(
                                    state = state,
                                    onIntent = viewModel::onIntent,
                                    update = settingsState.update,
                                    onSettingsIntent = settingsViewModel::onIntent,
                                    announcementUnreadCount = announcementState.unreadCount,
                                    onOpenAnnouncements = openAnnouncements,
                                    onOpenFishingStats = openFishingStats,
                                    onOpenFlowerWorkbench = openFlowerWorkbench,
                                    modifier = Modifier.fillMaxSize(),
                                )
                                TopDestination.Tasks -> TasksScreen(
                                    state = state,
                                    previewSurfaceReady = previewSurfaceReady,
                                    // 全屏时这里让位，同一份 previewContent 搬到下面的全屏宿主
                                    previewContent = previewContent.takeUnless { previewFullscreen },
                                    // settledPage 只在滑动落定后翻页，手势中途弹回去仍是旧页——组合≠可见
                                    isActivePage = pagerState.settledPage == page,
                                    screenSaverShowing = screenSaverShowingState.value || pureBlackShowingState.value,
                                    backEnabled = pagerState.settledPage == page && !onSubPage,
                                    pipOnHome = settingsState.pipOnHome,
                                    runLog = { runLogState.value },
                                    runLogRequest = runLogRequest,
                                    onEnterFullscreen = {
                                        handleEnterFullscreenPreview(
                                            context = context,
                                            scope = scope,
                                            servicePort = servicePort,
                                            stateProvider = { state },
                                            activeVirtualDisplayId = activeVirtualDisplayId,
                                            hadActiveVirtualDisplay = { hadActiveVirtualDisplay },
                                            onVirtualDisplayIdUpdated = { activeVirtualDisplayId = it },
                                            onMarkHadActiveVirtualDisplay = { hadActiveVirtualDisplay = true },
                                            onEnterFullscreen = { previewFullscreen = true },
                                        )
                                    },
                                    onExportLogs = { exportSheetVisible = true },
                                    onIntent = viewModel::onIntent,
                                    islandMapState = islandMapState,
                                    backendMode = backendMode,
                                    activeVirtualDisplayId = activeVirtualDisplayId,
                                    isFloatingMinimapActive = isFloatingMinimapActive,
                                    onOpenMapEditor = openMapEditor,
                                    onOpenBlueprintManager = { showBlueprintPackSheet = true },
                                    onOpenRedeemCodes = openRedeemCodes,
                                    onOpenFishingStats = openFishingStats,
                                    onOpenFlowerWorkbench = openFlowerWorkbench,
                                    onOpenRecipeWorkbench = openRecipeWorkbench,
                                    onOpenCompostTimer = openCompostTimer,
                                    onOpenGalacticBazaar = openGalacticBazaar,
                                    onOpenLocalGallery = openLocalGallery,
                                    onToggleFloatingMinimap = toggleFloatingMinimap,
                                    modifier = Modifier.fillMaxSize(),
                                )
                                TopDestination.Schedule -> ScheduleScreen(
                                    state = scheduleState,
                                    onIntent = scheduleViewModel::onIntent,
                                    onEdit = { id ->
                                        navController.navigate(
                                            if (id == null) Routes.SCHEDULE_EDIT_NEW else Routes.scheduleEdit(id),
                                        )
                                    },
                                    onOpenLog = { navController.navigate(Routes.SCHEDULE_TRIGGER_LOG) },
                                    onFixIssue = fixScheduleIssue,
                                    onOpenWakeUnlock = openWakeUnlock,
                                    onOpenAppBlacklist = { navController.navigate(Routes.SCHEDULE_APP_BLACKLIST) },
                                    modifier = Modifier.fillMaxSize(),
                                )
                                TopDestination.Settings -> SettingsScreen(
                                    state = state,
                                    onIntent = viewModel::onIntent,
                                    settingsState = settingsState,
                                    onSettingsIntent = settingsViewModel::onIntent,
                                    onOpenRunLogArchive = { navController.navigate(Routes.RUN_LOG_ARCHIVE) },
                                    onOpenAppLog = { navController.navigate(Routes.APP_LOG) },
                                    onOpenNotificationSettings = { navController.navigate(Routes.NOTIFICATION_SETTINGS) },
                                    onOpenWallpaper = { navController.navigate(Routes.WALLPAPER) },
                                    onOpenMcpSettings = { navController.navigate(Routes.MCP_SETTINGS) { launchSingleTop = true } },
                                    onOpenAiSettings = { navController.navigate(Routes.AI_SETTINGS) { launchSingleTop = true } },
                                    onOpenFishingStats = openFishingStats,
                                    onOpenFlowerWorkbench = openFlowerWorkbench,
                                    onOpenRecipeWorkbench = openRecipeWorkbench,
                                    onOpenRedeemCodes = openRedeemCodes,
                                    announcementUnreadCount = announcementState.unreadCount,
                                    onOpenAnnouncements = openAnnouncements,
                                    onStartGuidedTour = {
                                        guidedTourStep = 0
                                        guidedTourVisible = true
                                    },
                                    onExportLogs = { exportSheetVisible = true },
                                    onConfigBackup = { configBackupAction = it },
                                    onOpenSearchResult = { entry ->
                                        // 先发请求再切页：目标页一进组合就能读到它
                                        searchNavigator.request(entry)
                                        when (val location = entry.location) {
                                            // 就在本页：锚点自己滚过去，可折叠卡自己展开
                                            is SettingLocation.Section -> Unit
                                            is SettingLocation.Page ->
                                                navController.navigate(location.route) { launchSingleTop = true }
                                            is SettingLocation.Home ->
                                                scope.launch { pagerState.animateScrollToPage(TopDestination.Home.ordinal) }
                                            SettingLocation.TasksQuickOptions ->
                                                scope.launch { pagerState.animateScrollToPage(TopDestination.Tasks.ordinal) }
                                        }
                                    },
                                    modifier = Modifier.fillMaxSize(),
                                )
                            }
                        }
                    }

                    // 二级页面自成一层：留在 Scaffold 体内会被底栏从高度里扣掉一截，盖不住它；
                    // inset 也随之归各页自己吃
                    // imePadding 排在指针修饰符之后，命中区仍是整屏，只有内容被压
                    Box(
                        modifier = Modifier
                            .fillMaxSize()
                            .then(if (onSubPage) Modifier.subPageOverlayInput() else Modifier)
                            .imePadding(),
                    ) {
                        val navStyle = MaaTheme.style
                        val reduceMotion = LocalReduceMotion.current
                        NavHost(
                            navController = navController,
                            startDestination = Routes.HOME,
                            modifier = Modifier.fillMaxSize(),
                            enterTransition = { appSubPageEnterTransition(navStyle, reduceMotion) },
                            exitTransition = { appSubPageExitTransition(navStyle, reduceMotion) },
                            popEnterTransition = { appSubPagePopEnterTransition(navStyle, reduceMotion) },
                            popExitTransition = { appSubPagePopExitTransition(navStyle, reduceMotion) },
                        ) {
                            // 主 tab 路由空占位：真实内容由上面的 HorizontalPager 渲染
                            composable(Routes.HOME) {}
                            composable(Routes.TASKS) {}
                            composable(Routes.SCHEDULE) {}
                            composable(Routes.SETTINGS) {}
                            subPage(Routes.REDEEM_CODES) {
                                RedeemCodesScreen(onBack = { navController.popBackStack() })
                            }
                            registerAppSubPages(
                                navController = navController,
                                scope = scope,
                                viewModel = viewModel,
                                scheduleViewModel = scheduleViewModel,
                                islandMapViewModel = islandMapViewModel,
                                openWakeUnlock = openWakeUnlock,
                                onOpenBlueprintManager = { showBlueprintPackSheet = true },
                                backendMode = { PetitAgentEnv.backendModeValue(state.remoteAccess.configuredBackend) },
                                activeVirtualDisplayId = { activeVirtualDisplayId },
                                isFloatingMinimapActive = { isFloatingMinimapActive },
                                onToggleFloatingMinimap = toggleFloatingMinimap,
                                onRunMapTask = runMapTask,
                            )
                        }
                    }
                }
                if (guidedTourVisible) {
                    GuidedTourOverlay(
                        steps = DefaultGuidedTourSteps,
                        currentStepIndex = guidedTourStep,
                        registry = tourRegistry,
                        onNavigateToPage = { page ->
                            scope.launch { pagerState.animateScrollToPage(page) }
                        },
                        onStepChange = { guidedTourStep = it },
                        onDismiss = { guidedTourVisible = false },
                    )
                }
            }
        }

        // 无条件挂在这一层：它注册的 SAF launcher 要活得比 sheet 的显隐久
        LogExportController(
            visible = exportSheetVisible,
            onDismiss = { exportSheetVisible = false },
            onMessage = { message -> Toast.makeText(context, message, Toast.LENGTH_SHORT).show() },
        )
        ConfigBackupController(
            action = configBackupAction,
            onActionConsumed = { configBackupAction = null },
            onMessage = { message -> Toast.makeText(context, message, Toast.LENGTH_SHORT).show() },
        )
        if (showBlueprintPackSheet) {
            BlueprintPackManagerSheet(onDismiss = { showBlueprintPackSheet = false })
        }

        // 挂在 Scaffold 之外，才盖得住底部 tab 栏与系统栏
        val fullscreenResolution = state.previewResolution
        val fullscreenDisplayGeneration = state.previewDisplayGeneration
        if (previewFullscreen && previewContent != null && fullscreenResolution != null) {
            FullscreenPreview(
                resolution = fullscreenResolution,
                onExit = { previewFullscreen = false },
                onTouch = { x, y, action, contact ->
                    viewModel.onIntent(
                        SessionIntent.PreviewTouch(
                            x = x,
                            y = y,
                            action = action,
                            contact = contact,
                            displayGeneration = fullscreenDisplayGeneration,
                        ),
                    )
                },
                onSendText = { text -> viewModel.sendPreviewText(text) },
                content = previewContent,
                activeVirtualDisplayId = activeVirtualDisplayId,
                hadActiveVirtualDisplay = hadActiveVirtualDisplay,
                runMode = state.runMode,
                privilegedConnected = state.privilegedServiceConnected,
                watchdogState = state.watchdogState,
                running = state.runner.phase.isBusy,
            )
        }

        // 与全屏宿主同一层才盖得住底栏与系统栏
        if (isInPip && !previewFullscreen && previewContent != null) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(Color.Black),
                contentAlignment = Alignment.Center,
            ) {
                previewContent()
            }
        }

        // 未授悬浮窗权限或系统拒挂 Overlay 时的应用内全屏纯黑 OLED 屏保兜底层
        if (blackScreensaverFallback) {
            val hostView = LocalView.current
            val fallbackLifecycleOwner = LocalLifecycleOwner.current
            BackHandler(enabled = true) {
                scope.launch { pureBlackScreensaverManager.hide() }
            }
            DisposableEffect(fallbackLifecycleOwner) {
                val observer = LifecycleEventObserver { _, event ->
                    // 兜底层仅在 Activity 前台可见；切回桌面时立即释放，避免无可见遮罩仍长持 WakeLock
                    if (event == Lifecycle.Event.ON_STOP) {
                        scope.launch { pureBlackScreensaverManager.hide() }
                    }
                }
                fallbackLifecycleOwner.lifecycle.addObserver(observer)
                onDispose { fallbackLifecycleOwner.lifecycle.removeObserver(observer) }
            }
            DisposableEffect(Unit) {
                val window = context.findActivity()?.window
                val prevBrightness = window?.attributes?.screenBrightness
                val hadKeepScreenOn = window != null &&
                    (window.attributes.flags and WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON) != 0
                val insetsController = window?.let { WindowInsetsControllerCompat(it, hostView) }
                if (window != null) {
                    window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                    window.attributes = window.attributes.apply {
                        screenBrightness = PureBlackScreensaverManager.DIM_BRIGHTNESS
                    }
                    insetsController?.systemBarsBehavior =
                        WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                    insetsController?.hide(WindowInsetsCompat.Type.systemBars())
                }
                onDispose {
                    if (window != null) {
                        if (!hadKeepScreenOn) {
                            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                        }
                        if (prevBrightness != null) {
                            window.attributes = window.attributes.apply {
                                screenBrightness = prevBrightness
                            }
                        }
                        if (!previewFullscreen) {
                            insetsController?.show(WindowInsetsCompat.Type.systemBars())
                        }
                    }
                }
            }
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .zIndex(999f),
            ) {
                PureBlackScreensaverContent(
                    onExit = { scope.launch { pureBlackScreensaverManager.hide() } },
                )
            }
        }

        AppRootDialogs(
            state = state,
            settingsState = settingsState,
            announcementState = announcementState,
            currentRoute = currentRoute,
            viewModel = viewModel,
            settingsViewModel = settingsViewModel,
            onAcknowledgeAnnouncementPopup = { item ->
                scope.launch { announcementRepository.acknowledgePopup(item.id, item.revision) }
            },
            onOpenAnnouncements = openAnnouncements,
            pendingExperimentalMapTask = pendingExperimentalMapTask,
            onDismissExperimentalMapTask = { pendingExperimentalMapTask = null },
            onLaunchMapTask = launchMapTask,
            confirmCloseTargetApp = confirmCloseTargetApp,
            onDismissConfirmCloseTargetApp = { confirmCloseTargetApp = false },
            diagnosticsDialog = diagnosticsDialog,
            onDismissDiagnosticsDialog = { diagnosticsDialog = null },
        )
    }
}
