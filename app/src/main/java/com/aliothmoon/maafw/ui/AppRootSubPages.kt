package com.aliothmoon.maafw.ui

import android.content.ActivityNotFoundException
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.EnterTransition
import androidx.compose.animation.ExitTransition
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.material3.SnackbarHostState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.lifecycle.ViewModelStoreOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.LocalViewModelStoreOwner
import org.koin.androidx.compose.koinViewModel
import androidx.navigation.NamedNavArgument
import androidx.navigation.NavBackStackEntry
import androidx.navigation.NavGraphBuilder
import androidx.navigation.NavHostController
import androidx.navigation.NavType
import androidx.navigation.compose.composable
import androidx.navigation.navArgument
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.ai.AiAssistantScreen
import com.aliothmoon.maafw.ai.AiSettingsScreen
import com.aliothmoon.maafw.benchmark.OnnxBenchmarkBridge
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.cooking.COOKING_PLAN_FIELD_NAME
import com.aliothmoon.maafw.cooking.COOKING_PLAN_OPTION
import com.aliothmoon.maafw.cooking.COOKING_UNLIMITED_PORTIONS
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.map.IslandMapEditorScreen
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.mcp.McpSettingsScreen
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.SystemPermissionRequester
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.schedule.AutoStartHelper
import com.aliothmoon.maafw.schedule.ScheduleFixAction
import com.aliothmoon.maafw.schedule.ScheduleIntent
import com.aliothmoon.maafw.schedule.ScheduleViewModel
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.theme.MaaStyleTokens
import com.aliothmoon.maafw.theme.WallpaperBackdrop
import com.aliothmoon.maafw.ui.aggregator.AggregatorScreen
import com.aliothmoon.maafw.ui.announcement.AnnouncementCenterScreen
import com.aliothmoon.maafw.ui.bazaar.GalacticBazaarScreen
import com.aliothmoon.maafw.ui.components.clearFocusOnBlankTap
import com.aliothmoon.maafw.ui.compost.CompostTimerScreen
import com.aliothmoon.maafw.ui.cooking.CookingPlanMutationResult
import com.aliothmoon.maafw.ui.cooking.RecipeWorkbenchScreen
import com.aliothmoon.maafw.ui.cooking.addRecipeToCookingPlanDocument
import com.aliothmoon.maafw.ui.cooking.mergeAppliedCookingPlanDocument
import com.aliothmoon.maafw.ui.creatures.CreatureWorkbenchScreen
import com.aliothmoon.maafw.ui.crop.CropWorkbenchScreen
import com.aliothmoon.maafw.ui.flower.FlowerWorkbenchScreen
import com.aliothmoon.maafw.ui.footprints.FootprintsHandbookScreen
import com.aliothmoon.maafw.ui.gallery.LocalGalleryScreen
import com.aliothmoon.maafw.ui.living.LivingWorkbenchScreen
import com.aliothmoon.maafw.ui.logs.AppLogDetailScreen
import com.aliothmoon.maafw.ui.logs.AppLogScreen
import com.aliothmoon.maafw.ui.logs.RunLogArchiveScreen
import com.aliothmoon.maafw.ui.logs.RunLogDetailScreen
import com.aliothmoon.maafw.ui.music.MusicWorkbenchScreen
import com.aliothmoon.maafw.ui.navigation.Routes
import com.aliothmoon.maafw.ui.neighbor.NeighborHandbookScreen
import com.aliothmoon.maafw.ui.notification.LiveStyleScreen
import com.aliothmoon.maafw.ui.notification.NotificationSettingsScreen
import com.aliothmoon.maafw.ui.schedule.ScheduleAppBlacklistScreen
import com.aliothmoon.maafw.ui.schedule.ScheduleEditScreen
import com.aliothmoon.maafw.ui.schedule.ScheduleTriggerLogScreen
import com.aliothmoon.maafw.ui.schedule.ScheduleWakeUnlockScreen
import com.aliothmoon.maafw.ui.settings.OnnxBenchmarkScreen
import com.aliothmoon.maafw.ui.starsea.StarseaWorkbenchScreen
import com.aliothmoon.maafw.ui.stats.DailyChecklistScreen
import com.aliothmoon.maafw.ui.stats.FishingStatsScreen
import com.aliothmoon.maafw.ui.wallpaper.WallpaperScreen
import com.aliothmoon.maafw.util.PinyinSearch
import java.io.File
import java.io.IOException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

internal const val TASK_ISLAND_MAP_INIT = "PetitIslandMapInit"
internal const val TASK_ISLAND_MAP_UPDATE = "PetitIslandMapUpdate"
internal const val TASK_BACKPACK_SCAN = "PetitBackpackScan"
internal const val TASK_CRAFT_QUEUE = "PetitCraftQueue"
internal const val TASK_FLOWER_PLACEMENT = "PetitFlowerPlacement"
internal const val TASK_VISIT_STAR_CODE = "PetitVisitStarCode"
internal const val TASK_SHOP_ITEM_SCAN = "PetitShopItemScan"
internal const val TASK_GLEN_SELL_DISHES = "PetitGlenSellDishes"
internal const val TASK_COOKING_INVENTORY_SCAN = "PetitCookingInventoryScan"
internal const val TASK_COOKING_RECIPE_SCAN = "PetitCookingRecipeScan"
internal const val TASK_RECIPE_EXPLORE = "PetitRecipeExplore"
internal const val TASK_NEIGHBOR_PREF_SCAN = "PetitNeighborPreferenceScan"
internal const val TASK_MUSIC_PLAY = "PetitMusicPlay"
internal const val OPTION_CRAFT_QUEUE_PLAN_JSON = "CraftQueue_PlanJson"
internal const val OPTION_FLOWER_PLACEMENT_MODE = "FlowerPlacement_Mode"
internal const val OPTION_FLOWER_PLACEMENT_PLAN_JSON = "FlowerPlacement_PlanJson"
internal const val OPTION_GLEN_SELL_DISHES_MODE = "GlenSellDishes_Mode"
internal const val OPTION_GLEN_SELL_DISHES_PLAN_JSON = "GlenSellDishes_PlanJson"
internal const val OPTION_RECIPE_EXPLORE_PLAN_JSON = "RecipeExplore_PlanJson"
internal const val OPTION_MUSIC_PLAY_PLAN_JSON = "MusicPlay_PlanJson"
internal const val OPTION_STAR_VISIT_CODE = "StarVisit_Code"
internal const val FIELD_PLAN_JSON = "plan_json"
internal const val FIELD_STAR_CODE = "star_code"
internal const val FLOWER_PLACEMENT_MODE_PLACE = "place"
internal const val GLEN_SELL_DISHES_MODE_SCAN = "scan"
internal const val GLEN_SELL_DISHES_MODE_PRESELECT = "preselect"

/** 二级页面：有自定义背景时自带一层同样的背景，随转场一起滑，盖住下面的主 tab */
internal fun NavGraphBuilder.subPage(
    route: String,
    arguments: List<NamedNavArgument> = emptyList(),
    content: @Composable (NavBackStackEntry) -> Unit,
) = composable(route = route, arguments = arguments) { entry -> WallpaperBackdrop { content(entry) } }

/**
 * 二级页面盖在主 tab 之上时这层的输入处理
 *
 * 主 tab 那层还活着只是被盖住，不截断命中测试就能隔着二级页横滑切页、点到底栏；
 * 截断之后根部那层空白失焦也够不着了，两者必须成对出现
 *
 * 截断靠的是这里有个指针节点、占住命中测试（重叠的兄弟节点里只有最上面命中的那个收事件），
 * 不能靠消费：拖动在越过 touch slop 之前每个事件都会在 Final pass 回看父节点消费了没有，
 * 消费了就当父节点接手、整次放弃。之前这里在 Main pass 全量消费，起手慢、首个事件没过 slop
 * 的拖动一律被掐掉，二级页的列表看着像偶发拖不动
 */
@Composable
internal fun Modifier.subPageOverlayInput(): Modifier = this
    .pointerInput(Unit) {
        awaitPointerEventScope {
            while (true) awaitPointerEvent()
        }
    }
    // 排在截断内侧，先于它拿到 Press
    .clearFocusOnBlankTap()

/** 二级页面统一进场转场动画 */
internal fun appSubPageEnterTransition(navStyle: MaaStyleTokens, reduceMotion: Boolean): EnterTransition = when {
    reduceMotion -> fadeIn(MaaMotion.reduceMotionFade())
    navStyle.isArcFlatLedger ->
        slideInHorizontally(tween(220, easing = MaaMotion.ArcEaseOut)) { it / 6 } +
            fadeIn(MaaMotion.styleEnter(navStyle))
    else -> slideInHorizontally { it } + fadeIn()
}

/** 二级页面统一离场转场动画 */
internal fun appSubPageExitTransition(navStyle: MaaStyleTokens, reduceMotion: Boolean): ExitTransition = when {
    reduceMotion -> fadeOut(MaaMotion.reduceMotionFade())
    navStyle.isArcFlatLedger -> fadeOut(MaaMotion.styleExit(navStyle))
    else -> slideOutHorizontally { -it } + fadeOut()
}

/** 二级页面返回栈恢复进场转场动画 */
internal fun appSubPagePopEnterTransition(navStyle: MaaStyleTokens, reduceMotion: Boolean): EnterTransition = when {
    reduceMotion -> fadeIn(MaaMotion.reduceMotionFade())
    navStyle.isArcFlatLedger -> fadeIn(tween(180, easing = MaaMotion.ArcEaseOut))
    else -> slideInHorizontally { -it } + fadeIn()
}

/** 二级页面返回出栈离场转场动画 */
internal fun appSubPagePopExitTransition(navStyle: MaaStyleTokens, reduceMotion: Boolean): ExitTransition = when {
    reduceMotion -> fadeOut(MaaMotion.reduceMotionFade())
    navStyle.isArcFlatLedger ->
        slideOutHorizontally(tween(180, easing = MaaMotion.ArcEaseOut)) { it / 6 } +
            fadeOut(MaaMotion.styleExit(navStyle))
    else -> slideOutHorizontally { it } + fadeOut()
}

/**
 * 注册除 [Routes.REDEEM_CODES] 外的全部二级页面路由。
 * 动态状态参数以取值 lambda 传入，使读取发生在具体二级页组合作用域内，避免 NavGraph 捕获过期快照。
 */
internal fun NavGraphBuilder.registerAppSubPages(
    navController: NavHostController,
    scope: CoroutineScope,
    viewModel: SessionViewModel,
    scheduleViewModel: ScheduleViewModel,
    projectReady: () -> Boolean,
    pendingExpandMapIslandId: () -> String?,
    onConsumePendingExpandMapIslandId: () -> Unit,
    openWakeUnlock: () -> Unit,
    onOpenBlueprintManager: () -> Unit,
    backendMode: () -> String,
    activeVirtualDisplayId: () -> Int,
    isFloatingMinimapActive: () -> Boolean,
    onToggleFloatingMinimap: (Boolean, String?) -> Unit,
    onRunMapTask: (String) -> Unit,
    onRunSingleTask: (String, Map<String, OptionValue>) -> Unit = { _, _ -> },
) {
    subPage(
        route = Routes.SCHEDULE_EDIT,
        arguments = listOf(
            navArgument(Routes.SCHEDULE_EDIT_ARG) {
                type = NavType.StringType
                defaultValue = "new"
            },
        ),
    ) { entry ->
        ScheduleEditScreen(
            strategyId = entry.arguments?.getString(Routes.SCHEDULE_EDIT_ARG),
            onBack = { navController.popBackStack() },
            onSaved = { saved ->
                if (saved.enabled) {
                    scheduleViewModel.onIntent(ScheduleIntent.RequestSetupWizard)
                }
            },
        )
    }
    subPage(Routes.SCHEDULE_TRIGGER_LOG) {
        val context = LocalContext.current
        ScheduleTriggerLogScreen(
            onBack = { navController.popBackStack() },
            onFix = { action, entry ->
                when (action) {
                    ScheduleFixAction.WAKE_UNLOCK_SETTINGS -> openWakeUnlock()
                    ScheduleFixAction.BATTERY ->
                        if (SystemPermissionRequester.isGranted(context, SystemPermission.BatteryWhitelist)) {
                            // 白名单已经在了还被拦，多半是厂商自己的后台管控，开关在应用详情页里
                            openAppDetails(context)
                        } else {
                            viewModel.onIntent(
                                SessionIntent.RequestSystemPermission(SystemPermission.BatteryWhitelist),
                            )
                        }
                    ScheduleFixAction.EDIT_RULE ->
                        navController.navigate(Routes.scheduleEdit(entry.strategyId))
                    ScheduleFixAction.BACKEND -> viewModel.onIntent(SessionIntent.RequestRemoteAccess)
                    // 查不到厂商页（原生系统一类）就只剩电池白名单可给
                    ScheduleFixAction.AUTO_START -> scope.launch {
                        val target = withContext(MaaDispatchers.IO) { AutoStartHelper.resolveTarget(context) }
                        if (target != null) {
                            AutoStartHelper.open(context, target)
                        } else {
                            viewModel.onIntent(
                                SessionIntent.RequestSystemPermission(SystemPermission.BatteryWhitelist),
                            )
                        }
                    }
                }
            },
        )
    }
    subPage(Routes.RUN_LOG_ARCHIVE) {
        RunLogArchiveScreen(
            onBack = { navController.popBackStack() },
            onOpen = { navController.navigate(Routes.runLogDetail(it)) },
        )
    }
    subPage(Routes.APP_LOG) {
        AppLogScreen(
            onBack = { navController.popBackStack() },
            onOpen = { navController.navigate(Routes.appLogDetail(it)) },
        )
    }
    subPage(Routes.SCHEDULE_WAKE_UNLOCK) {
        ScheduleWakeUnlockScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.SCHEDULE_APP_BLACKLIST) {
        ScheduleAppBlacklistScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.NOTIFICATION_SETTINGS) {
        NotificationSettingsScreen(
            onBack = { navController.popBackStack() },
            onOpenLiveStyle = { navController.navigate(Routes.LIVE_STYLE) },
        )
    }
    subPage(Routes.LIVE_STYLE) {
        LiveStyleScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.WALLPAPER) {
        WallpaperScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.MCP_SETTINGS) {
        McpSettingsScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.AI_SETTINGS) {
        AiSettingsScreen(
            onBack = { navController.popBackStack() },
            onOpenAssistant = {
                navController.navigate(Routes.AI_ASSISTANT) { launchSingleTop = true }
            },
        )
    }
    subPage(Routes.AI_ASSISTANT) {
        AiAssistantScreen(
            onBack = { navController.popBackStack() },
            onOpenSettings = {
                if (!navController.popBackStack(Routes.AI_SETTINGS, inclusive = false)) {
                    navController.navigate(Routes.AI_SETTINGS) { launchSingleTop = true }
                }
            },
            onOpenBlueprintManager = onOpenBlueprintManager,
        )
    }
    subPage(Routes.FISHING_STATS) {
        FishingStatsScreen(
            onBack = { navController.popBackStack() },
            onOpenLocalGallery = {
                navController.navigate(Routes.LOCAL_GALLERY) { launchSingleTop = true }
            },
            onJumpTarget = { target ->
                dispatchChecklistJumpTarget(navController, target)
            },
            onScanNeighborPreferences = {
                onRunSingleTask(TASK_NEIGHBOR_PREF_SCAN, emptyMap())
            },
        )
    }
    subPage(Routes.FLOWER_WORKBENCH) {
        FlowerWorkbenchScreen(
            onBack = { navController.popBackStack() },
            onLaunchFlowerPlacement = { payloadJson ->
                onRunSingleTask(
                    TASK_FLOWER_PLACEMENT,
                    mapOf(
                        OPTION_FLOWER_PLACEMENT_MODE to OptionValue.SingleCase(FLOWER_PLACEMENT_MODE_PLACE),
                        OPTION_FLOWER_PLACEMENT_PLAN_JSON to OptionValue.Inputs(mapOf(FIELD_PLAN_JSON to payloadJson)),
                    ),
                )
            },
        )
    }
    subPage(Routes.RECIPE_WORKBENCH) {
        val context = LocalContext.current
        val app = context.applicationContext as? MaaFwApp
        val snackbarHostState = remember { SnackbarHostState() }
        val sessionUiState by viewModel.uiState.collectAsStateWithLifecycle()
        fun showWorkbenchMessage(message: String) {
            scope.launch {
                snackbarHostState.currentSnackbarData?.dismiss()
                snackbarHostState.showSnackbar(message)
            }
        }
        RecipeWorkbenchScreen(
            onBack = { navController.popBackStack() },
            backpackStore = app?.getOrCreateCookingBackpackStore(deferInitialLoad = true),
            collectionStore = app?.getOrCreateRecipeCollectionStore(deferInitialLoad = true),
            snackbarHostState = snackbarHostState,
            isTaskRunning = sessionUiState.runner.phase.isBusy,
            onStopTask = { viewModel.onIntent(SessionIntent.Stop) },
            onLaunchDishScan = {
                onRunSingleTask(
                    TASK_GLEN_SELL_DISHES,
                    mapOf(
                        OPTION_GLEN_SELL_DISHES_MODE to OptionValue.SingleCase(GLEN_SELL_DISHES_MODE_SCAN),
                    ),
                )
            },
            onLaunchDishPreselect = { planJson ->
                onRunSingleTask(
                    TASK_GLEN_SELL_DISHES,
                    mapOf(
                        OPTION_GLEN_SELL_DISHES_MODE to OptionValue.SingleCase(GLEN_SELL_DISHES_MODE_PRESELECT),
                        OPTION_GLEN_SELL_DISHES_PLAN_JSON to OptionValue.Inputs(mapOf(FIELD_PLAN_JSON to planJson)),
                    ),
                )
            },
            onLaunchCookingInventoryScan = {
                onRunSingleTask(TASK_COOKING_INVENTORY_SCAN, emptyMap())
            },
            onLaunchCookingRecipeScan = {
                onRunSingleTask(TASK_COOKING_RECIPE_SCAN, emptyMap())
            },
            onLaunchRecipeExplore = { planJson ->
                onRunSingleTask(
                    TASK_RECIPE_EXPLORE,
                    mapOf(
                        OPTION_RECIPE_EXPLORE_PLAN_JSON to OptionValue.Inputs(mapOf(FIELD_PLAN_JSON to planJson)),
                    ),
                )
            },
            onAddToCookingPlan = { recipe, rounds ->
                val uiState = viewModel.uiState.value
                if (uiState.configurationLocked) {
                    showWorkbenchMessage(context.getString(R.string.recipe_workbench_plan_locked_hint))
                    return@RecipeWorkbenchScreen
                }
                val target = findActiveAutoCookingTarget(uiState.activeConfiguration)
                if (target == null) {
                    showWorkbenchMessage(context.getString(R.string.recipe_workbench_plan_no_task_hint))
                    return@RecipeWorkbenchScreen
                }
                when (val result = addRecipeToCookingPlanDocument(target.rawPlan, recipe, rounds)) {
                    is CookingPlanMutationResult.LimitReached -> {
                        showWorkbenchMessage(
                            context.getString(R.string.recipe_workbench_plan_limit_fmt, result.maxEntries),
                        )
                    }
                    is CookingPlanMutationResult.Updated -> {
                        viewModel.onIntent(
                            SessionIntent.SetTaskOption(
                                configurationId = target.configurationId,
                                taskInstanceId = target.taskInstanceId,
                                optionName = COOKING_PLAN_OPTION,
                                value = OptionValue.Inputs(target.buildUpdatedInputs(result.serialized)),
                            ),
                        )
                        val isUnlimited = result.entry.unlimited || result.entry.rounds == COOKING_UNLIMITED_PORTIONS
                        val feedback = if (isUnlimited) {
                            context.getString(
                                R.string.recipe_workbench_plan_added_unlimited_fmt,
                                result.entry.recipeName,
                            )
                        } else {
                            context.getString(
                                R.string.recipe_workbench_plan_added_fmt,
                                result.entry.recipeName,
                                result.entry.rounds,
                            )
                        }
                        showWorkbenchMessage(feedback)
                    }
                }
            },
            onApplyCookingPlan = { generatedDoc ->
                val uiState = viewModel.uiState.value
                if (uiState.configurationLocked) {
                    showWorkbenchMessage(context.getString(R.string.recipe_workbench_plan_locked_hint))
                    return@RecipeWorkbenchScreen
                }
                val target = findActiveAutoCookingTarget(uiState.activeConfiguration)
                if (target == null) {
                    showWorkbenchMessage(context.getString(R.string.recipe_workbench_plan_no_task_hint))
                    return@RecipeWorkbenchScreen
                }
                if (generatedDoc.entries.isEmpty()) {
                    showWorkbenchMessage(context.getString(R.string.recipe_workbench_plan_no_craftable))
                    return@RecipeWorkbenchScreen
                }
                val serialized = mergeAppliedCookingPlanDocument(target.rawPlan, generatedDoc)
                viewModel.onIntent(
                    SessionIntent.SetTaskOption(
                        configurationId = target.configurationId,
                        taskInstanceId = target.taskInstanceId,
                        optionName = COOKING_PLAN_OPTION,
                        value = OptionValue.Inputs(target.buildUpdatedInputs(serialized)),
                    ),
                )
                val totalRounds = generatedDoc.entries.sumOf { entry ->
                    if (entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS) 1 else entry.rounds.coerceAtLeast(1)
                }
                showWorkbenchMessage(
                    context.getString(
                        R.string.recipe_workbench_plan_generated_fmt,
                        generatedDoc.entries.size,
                        totalRounds,
                    ),
                )
            },
        )
    }
    subPage(Routes.COMPOST_TIMER) {
        CompostTimerScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.CROP_WORKBENCH) {
        CropWorkbenchScreen(
            onBack = { navController.popBackStack() },
            onJumpToRecipe = { _ ->
                navController.navigate(Routes.RECIPE_WORKBENCH) { launchSingleTop = true }
            },
            onJumpToFlower = { _, _ ->
                navController.navigate(Routes.FLOWER_WORKBENCH) { launchSingleTop = true }
            },
        )
    }
    subPage(Routes.CREATURE_WORKBENCH) {
        CreatureWorkbenchScreen(
            onBack = { navController.popBackStack() },
            onJumpToStarsea = { isletId, _ ->
                navController.navigate(Routes.starseaWorkbench(isletId)) { launchSingleTop = true }
            },
        )
    }
    subPage(Routes.FOOTPRINTS_HANDBOOK) {
        FootprintsHandbookScreen(
            onBack = { navController.popBackStack() },
        )
    }
    subPage(Routes.MUSIC_WORKBENCH) {
        MusicWorkbenchScreen(
            onBack = { navController.popBackStack() },
            onLaunchMusicPlay = { planJson ->
                onRunSingleTask(
                    TASK_MUSIC_PLAY,
                    mapOf(
                        OPTION_MUSIC_PLAY_PLAN_JSON to OptionValue.Inputs(mapOf(FIELD_PLAN_JSON to planJson)),
                    ),
                )
            },
        )
    }
    subPage(Routes.GALACTIC_BAZAAR) {
        GalacticBazaarScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.AGGREGATOR) {
        val initialGamePackage = remember(viewModel) {
            val snapshot = viewModel.uiState.value
            GameServerPackageResolver.resolveConfiguredPackage(
                activeConfiguration = snapshot.activeConfiguration,
                globalOptions = snapshot.globalOptions,
            )
        }
        AggregatorScreen(
            onBack = { navController.popBackStack() },
            initialGamePackage = initialGamePackage,
            onVisitStarCode = { starCode ->
                onRunSingleTask(
                    TASK_VISIT_STAR_CODE,
                    mapOf(
                        OPTION_STAR_VISIT_CODE to OptionValue.Inputs(mapOf(FIELD_STAR_CODE to starCode)),
                    ),
                )
            },
            onLaunchShopItemScan = {
                onRunSingleTask(TASK_SHOP_ITEM_SCAN, emptyMap())
            },
            onOpenNotificationSettings = {
                navController.navigate(Routes.NOTIFICATION_SETTINGS) { launchSingleTop = true }
            },
        )
    }
    subPage(Routes.LOCAL_GALLERY) {
        LocalGalleryScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.LIVING_WORKBENCH) {
        LivingWorkbenchScreen(
            onBack = { navController.popBackStack() },
            onLaunchBackpackScan = {
                onRunSingleTask(TASK_BACKPACK_SCAN, emptyMap())
            },
            onLaunchCraftQueue = { queueJson ->
                onRunSingleTask(
                    TASK_CRAFT_QUEUE,
                    mapOf(
                        OPTION_CRAFT_QUEUE_PLAN_JSON to OptionValue.Inputs(mapOf(FIELD_PLAN_JSON to queueJson)),
                    ),
                )
            },
        )
    }
    subPage(
        route = Routes.STARSEA_WORKBENCH_ROUTE,
        arguments = listOf(
            navArgument(Routes.STARSEA_ISLET_ID_ARG) {
                type = NavType.StringType
                nullable = true
                defaultValue = null
            },
        ),
    ) { entry ->
        val initialIsletId = entry.arguments?.getString(Routes.STARSEA_ISLET_ID_ARG)?.takeIf(String::isNotBlank)
        StarseaWorkbenchScreen(
            onBack = { navController.popBackStack() },
            initialIsletId = initialIsletId,
            textMatcher = PinyinSearch::matches,
            onJumpToNeighbor = { neighborId ->
                navController.navigate(Routes.neighborHandbook(neighborId)) { launchSingleTop = true }
            },
        )
    }
    subPage(
        route = Routes.NEIGHBOR_HANDBOOK_ROUTE,
        arguments = listOf(
            navArgument(Routes.NEIGHBOR_ID_ARG) {
                type = NavType.StringType
                nullable = true
                defaultValue = null
            },
        ),
    ) { entry ->
        val initialNeighborId = entry.arguments?.getString(Routes.NEIGHBOR_ID_ARG)?.takeIf(String::isNotBlank)
        NeighborHandbookScreen(
            onBack = { navController.popBackStack() },
            initialNeighborId = initialNeighborId,
            textMatcher = PinyinSearch::matches,
            onJumpToStarsea = { isletId ->
                navController.navigate(Routes.starseaWorkbench(isletId)) { launchSingleTop = true }
            },
            onJumpToRecipe = { _ ->
                navController.navigate(Routes.RECIPE_WORKBENCH) { launchSingleTop = true }
            },
        )
    }
    subPage(Routes.DAILY_CHECKLIST) {
        DailyChecklistScreen(
            onBack = { navController.popBackStack() },
            onJumpTarget = { target ->
                dispatchChecklistJumpTarget(navController, target)
            },
        )
    }
    subPage(Routes.ONNX_BENCHMARK) {
        val context = LocalContext.current
        val defaultModelsDir = remember(context) {
            val piRoot = runCatching { File(AppPaths.ROOT, AppFiles.PI_DIR) }
                .getOrElse { File(context.getExternalFilesDir(null) ?: context.filesDir, AppFiles.PI_DIR) }
            OnnxBenchmarkBridge.resolveDefaultModelsDir(piRoot).absolutePath
        }
        OnnxBenchmarkScreen(
            onBack = { navController.popBackStack() },
            defaultModelsDir = defaultModelsDir,
        )
    }
    subPage(Routes.ANNOUNCEMENTS) {
        AnnouncementCenterScreen(onBack = { navController.popBackStack() })
    }
    subPage(Routes.ISLAND_MAP_EDITOR) {
        val context = LocalContext.current
        // 与 TasksQuickToolsTab 共享 Activity 级 IslandMapViewModel，但仅在真正进入地图页面时按需实例化
        val vmOwner = (context.findActivity() as? ViewModelStoreOwner)
            ?: checkNotNull(LocalViewModelStoreOwner.current)
        val islandMapViewModel: IslandMapViewModel = koinViewModel(viewModelStoreOwner = vmOwner)
        val isProjectReady = projectReady()
        val pendingIslandId = pendingExpandMapIslandId()
        LaunchedEffect(islandMapViewModel, isProjectReady, pendingIslandId) {
            if (!pendingIslandId.isNullOrBlank()) {
                islandMapViewModel.ensureLoaded(
                    projectReady = isProjectReady,
                    preferredIslandId = pendingIslandId,
                )
                onConsumePendingExpandMapIslandId()
            } else {
                islandMapViewModel.ensureLoaded(projectReady = isProjectReady)
            }
        }
        // 快照发起 SAF 导出时的目标 islandId，防选择器期间异步换岛或重建后写错岛
        var pendingExportIslandId by rememberSaveable { mutableStateOf<String?>(null) }
        val exportMapLauncher = rememberLauncherForActivityResult(
            contract = ActivityResultContracts.CreateDocument("application/zip"),
        ) { uri ->
            val targetIslandId = pendingExportIslandId
            pendingExportIslandId = null
            if (uri == null) return@rememberLauncherForActivityResult
            if (targetIslandId.isNullOrBlank()) {
                Toast.makeText(
                    context,
                    context.getString(R.string.map_msg_export_failed),
                    Toast.LENGTH_SHORT,
                ).show()
                return@rememberLauncherForActivityResult
            }
            val resolver = context.contentResolver
            islandMapViewModel.exportIslandZip(targetIslandId) {
                resolver.openOutputStream(uri, "wt")
                    ?: throw IOException("ContentResolver returned null OutputStream")
            }
        }
        val importMapLauncher = rememberLauncherForActivityResult(
            contract = ActivityResultContracts.OpenDocument(),
        ) { uri ->
            if (uri == null) return@rememberLauncherForActivityResult
            val resolver = context.contentResolver
            islandMapViewModel.importIslandZip {
                resolver.openInputStream(uri)
                    ?: throw IOException("ContentResolver returned null InputStream")
            }
        }
        IslandMapEditorScreen(
            viewModel = islandMapViewModel,
            backendMode = backendMode(),
            activeVirtualDisplayId = activeVirtualDisplayId(),
            isFloatingMinimapActive = isFloatingMinimapActive(),
            onToggleFloatingMinimap = { enable ->
                val latestMap = islandMapViewModel.uiState.value
                val targetId = latestMap.selectedIslandId ?: latestMap.islands.firstOrNull()?.islandId
                onToggleFloatingMinimap(enable, targetId)
            },
            onRunInitMap = { onRunMapTask(TASK_ISLAND_MAP_INIT) },
            onRunUpdateMap = { onRunMapTask(TASK_ISLAND_MAP_UPDATE) },
            onRequestExportZip = { islandId ->
                pendingExportIslandId = islandId
                try {
                    exportMapLauncher.launch("petitmeow_island_${islandId}.zip")
                } catch (_: ActivityNotFoundException) {
                    pendingExportIslandId = null
                    Toast.makeText(
                        context,
                        context.getString(R.string.config_picker_unavailable),
                        Toast.LENGTH_SHORT,
                    ).show()
                }
            },
            onRequestImportZip = {
                try {
                    importMapLauncher.launch(
                        arrayOf(
                            "application/zip",
                            "application/x-zip-compressed",
                            "application/octet-stream",
                        ),
                    )
                } catch (_: ActivityNotFoundException) {
                    Toast.makeText(
                        context,
                        context.getString(R.string.config_picker_unavailable),
                        Toast.LENGTH_SHORT,
                    ).show()
                }
            },
            onNavigateBack = { navController.popBackStack() },
            onOpenBlueprintManager = onOpenBlueprintManager,
        )
    }
    subPage(
        route = Routes.APP_LOG_DETAIL,
        arguments = listOf(
            navArgument(Routes.APP_LOG_DETAIL_ARG) { type = NavType.StringType },
        ),
    ) { entry ->
        AppLogDetailScreen(
            fileName = entry.arguments?.getString(Routes.APP_LOG_DETAIL_ARG).orEmpty(),
            onBack = { navController.popBackStack() },
        )
    }
    subPage(
        route = Routes.RUN_LOG_DETAIL,
        arguments = listOf(
            navArgument(Routes.RUN_LOG_DETAIL_ARG) { type = NavType.StringType },
        ),
    ) { entry ->
        RunLogDetailScreen(
            fileName = entry.arguments?.getString(Routes.RUN_LOG_DETAIL_ARG).orEmpty(),
            onBack = { navController.popBackStack() },
        )
    }
}

/** 当前激活配置中可写回 `Cooking_Plan` 的自动烹饪任务目标投影。 */
internal data class ActiveAutoCookingTarget(
    val configurationId: RunConfigurationId,
    val taskInstanceId: String,
    val fieldName: String,
    val rawPlan: String,
    val existingInputs: Map<String, String>,
) {
    fun buildUpdatedInputs(serializedPlan: String): Map<String, String> =
        if (existingInputs.isEmpty()) {
            mapOf(fieldName to serializedPlan)
        } else {
            existingInputs + (fieldName to serializedPlan)
        }
}

/** 定位当前激活方案中的 `PetitAutoCooking` 实例（优先已启用项）及其现有 `Cooking_Plan` 原文。 */
internal fun findActiveAutoCookingTarget(
    activeConfiguration: ResolvedRunConfiguration?,
): ActiveAutoCookingTarget? {
    val config = activeConfiguration ?: return null
    val task = config.tasks.firstOrNull {
        it.taskName == RunPlanBuilder.AUTO_COOKING_TASK_ENTRY && it.enabled && !it.missingDefinition
    } ?: config.tasks.firstOrNull {
        it.taskName == RunPlanBuilder.AUTO_COOKING_TASK_ENTRY && !it.missingDefinition
    } ?: return null

    val option = findOptionByNameRecursive(task.options, COOKING_PLAN_OPTION)
    val field = option?.inputs?.firstOrNull { it.name == COOKING_PLAN_FIELD_NAME }
        ?: option?.inputs?.firstOrNull()
    val fieldName = field?.name ?: COOKING_PLAN_FIELD_NAME
    val existingInputs = option?.inputs?.associate { it.name to it.value }.orEmpty()
    return ActiveAutoCookingTarget(
        configurationId = config.id,
        taskInstanceId = task.instanceId,
        fieldName = fieldName,
        rawPlan = field?.value.orEmpty(),
        existingInputs = existingInputs,
    )
}

private fun findOptionByNameRecursive(
    options: List<OptionEditorState>,
    optionName: String,
): OptionEditorState? {
    for (opt in options) {
        if (opt.name == optionName) return opt
        for (case in opt.activeCases) {
            findOptionByNameRecursive(case.children, optionName)?.let { return it }
        }
    }
    return null
}

/** 每日清单与统计页每日待办的快捷跳转目标统一分发到对应二级页面路由。 */
internal fun dispatchChecklistJumpTarget(
    navController: NavHostController,
    target: String,
) {
    val normalized = target.trim()
    if (normalized.isEmpty()) return
    if (normalized.startsWith("neighbor:")) {
        val neighborId = normalized.removePrefix("neighbor:").trim()
        navController.navigate(Routes.neighborHandbook(neighborId)) { launchSingleTop = true }
        return
    }
    val route = when (normalized) {
        "starsea" -> Routes.STARSEA_WORKBENCH
        "flower" -> Routes.FLOWER_WORKBENCH
        "compost" -> Routes.COMPOST_TIMER
        "crop", "crops" -> Routes.CROP_WORKBENCH
        "creature", "creatures" -> Routes.CREATURE_WORKBENCH
        "footprint", "footprints" -> Routes.FOOTPRINTS_HANDBOOK
        "cooking" -> Routes.RECIPE_WORKBENCH
        "living" -> Routes.LIVING_WORKBENCH
        "bazaar" -> Routes.GALACTIC_BAZAAR
        "aggregator" -> Routes.AGGREGATOR
        "stats" -> Routes.FISHING_STATS
        "neighbor" -> Routes.NEIGHBOR_HANDBOOK
        "music" -> Routes.MUSIC_WORKBENCH
        else -> null
    } ?: return
    if (navController.currentDestination?.route == route) return
    navController.navigate(route) { launchSingleTop = true }
}
