package com.aliothmoon.maafw.ui.tasks

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Architecture
import androidx.compose.material.icons.outlined.BarChart
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.EmojiEvents
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.LocalFlorist
import androidx.compose.material.icons.outlined.Map
import androidx.compose.material.icons.outlined.MusicNote
import androidx.compose.material.icons.outlined.Pets
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.Public
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Storefront
import androidx.compose.material.icons.outlined.Timer
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModelStoreOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.LocalViewModelStoreOwner
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.map.IslandMapCanvas
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.ui.findActivity
import kotlinx.coroutines.delay
import org.koin.androidx.compose.koinViewModel
import com.aliothmoon.maafw.map.IslandMapUiState
import com.aliothmoon.maafw.map.MapCameraMode
import com.aliothmoon.maafw.map.MapEditMode
import com.aliothmoon.maafw.map.rememberIslandMapViewportState
import com.aliothmoon.maafw.overlay.FloatingMinimapController
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.visibleLines
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitch
import com.aliothmoon.maafw.ui.components.PetitHelpCenterIconButton
import com.aliothmoon.maafw.ui.components.currentRunLogVisibility
import com.aliothmoon.maafw.ui.components.maaClickable

/** 任务页预览区下方的三个下划线二级页签。 */
internal enum class TasksSubTab { QUEUE, TOOLS, LOGS }

/**
 * 原型对齐的三项下划线 Sub-tab 切换条：任务队列 (N) / 快捷工具 / 日志 (N)。
 * 日志计数下沉到独立叶子节点 [TasksLogSubTabLabel] 订阅，避免高频日志刷新牵连整个任务页重组。
 */
@Composable
internal fun TasksSubTabBar(
    selectedTab: TasksSubTab,
    enabledTaskCount: Int,
    runLog: () -> RunLogSnapshot,
    onSelectTab: (TasksSubTab) -> Unit,
    onOpenHelpCenter: () -> Unit = {},
    modifier: Modifier = Modifier,
) {
    Column(modifier = modifier.fillMaxWidth()) {
        Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            TasksSubTab.entries.forEach { tab ->
                val isSelected = selectedTab == tab
                TasksSubTabItem(isSelected, onClick = { onSelectTab(tab) }, modifier = Modifier.weight(1f)) {
                    when (tab) {
                        TasksSubTab.QUEUE -> TasksSubTabText("${stringResource(R.string.tasks_subtab_queue)} ($enabledTaskCount)", isSelected)
                        TasksSubTab.TOOLS -> TasksSubTabText(stringResource(R.string.tasks_subtab_tools), isSelected)
                        TasksSubTab.LOGS -> TasksLogSubTabLabel(runLog = runLog, selected = isSelected)
                    }
                }
            }
            PetitHelpCenterIconButton(
                onClick = onOpenHelpCenter,
                tint = MaterialTheme.colorScheme.primary,
            )
        }
        HorizontalDivider(thickness = MaaDesignTokens.Separator.thickness, color = MaterialTheme.colorScheme.outlineVariant)
    }
}

@Composable
private fun TasksSubTabItem(
    selected: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    label: @Composable () -> Unit,
) {
    Column(
        modifier = modifier
            .semantics(mergeDescendants = true) { role = Role.Tab; this.selected = selected }
            .maaClickable(pressScale = false, onClick = onClick)
            .padding(top = MaaDesignTokens.Spacing.xs),
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Box(
            modifier = Modifier.padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.sm),
            contentAlignment = Alignment.Center,
        ) { label() }
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.lg)
                .height(2.dp)
                .clip(RoundedCornerShape(999.dp))
                .background(if (selected) MaterialTheme.colorScheme.primary else Color.Transparent),
        )
    }
}

@Composable
private fun TasksSubTabText(text: String, selected: Boolean) {
    Text(
        text = text,
        style = MaterialTheme.typography.labelLarge.copy(
            fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
            fontFeatureSettings = "tnum",
        ),
        color = if (selected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
        maxLines = 1,
        overflow = TextOverflow.Ellipsis,
    )
}

@Composable
private fun TasksLogSubTabLabel(runLog: () -> RunLogSnapshot, selected: Boolean) {
    val snapshot = runLog()
    val policy = currentRunLogVisibility()
    val count = remember(snapshot, policy) { snapshot.visibleLines(policy, progressOnly = true).size }
    TasksSubTabText(text = "${stringResource(R.string.tasks_subtab_logs)} ($count)", selected = selected)
}

/**
 * 「快捷工具」独立页签：
 * - 卡片 1：实时岛屿小地图（复用 [IslandMapCanvas] 实时预览 + 悬浮开关 + 交互式编辑器入口，避免与旧卡片按钮重复）
 * - 卡片 2：星布谷地专用工具响应式双列宫格（收获统计 / 杂交种花 / 菜谱工作台 / 在线兑换码 / 星球蓝图）
 */
@Composable
internal fun TasksQuickToolsTab(
    projectReady: Boolean,
    isLivePollingActive: Boolean,
    backendMode: String,
    activeVirtualDisplayId: Int,
    isFloatingMinimapActive: Boolean,
    isFloatingLiveStatsEnabled: Boolean = false,
    onOpenMapEditor: () -> Unit,
    onToggleFloatingMinimap: (Boolean, String?) -> Unit,
    onToggleFloatingLiveStats: (Boolean) -> Unit = {},
    onOpenFishingStats: () -> Unit,
    onOpenFlowerWorkbench: () -> Unit,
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
    onOpenRedeemCodes: () -> Unit,
    onOpenBlueprintManager: () -> Unit,
    modifier: Modifier = Modifier,
) {
    // 仅在用户实际切入「快捷工具」页签时按需实例化并共享 Activity 级 IslandMapViewModel，彻底避免冷启刷盘与顶层重组
    val context = LocalContext.current
    val vmOwner = (context.findActivity() as? ViewModelStoreOwner)
        ?: checkNotNull(LocalViewModelStoreOwner.current)
    val islandMapViewModel: IslandMapViewModel = koinViewModel(viewModelStoreOwner = vmOwner)
    val islandMapState by islandMapViewModel.uiState.collectAsStateWithLifecycle()

    LaunchedEffect(islandMapViewModel, projectReady) {
        islandMapViewModel.ensureLoaded(projectReady = projectReady)
    }
    LaunchedEffect(islandMapViewModel, isLivePollingActive) {
        if (isLivePollingActive) {
            // 等待编辑器退场转场完成后的 DisposableEffect.onDispose，防止刚开启就被停掉
            delay(400L)
            islandMapViewModel.startLivePolling()
        } else {
            islandMapViewModel.stopLivePolling()
        }
    }
    DisposableEffect(islandMapViewModel) {
        onDispose { islandMapViewModel.stopLivePolling() }
    }

    Column(
        modifier = modifier
            .fillMaxWidth()
            .verticalScroll(rememberScrollState())
            .padding(vertical = MaaDesignTokens.Spacing.xs),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        QuickToolsMinimapCard(
            state = islandMapState,
            backendMode = backendMode,
            activeVirtualDisplayId = activeVirtualDisplayId,
            isFloatingActive = isFloatingMinimapActive,
            isFloatingLiveStatsEnabled = isFloatingLiveStatsEnabled,
            onOpenEditor = onOpenMapEditor,
            onToggleFloating = { enable ->
                val targetId = islandMapState.selectedIslandId
                    ?: islandMapState.islands.firstOrNull()?.islandId
                onToggleFloatingMinimap(enable, targetId)
            },
            onToggleFloatingLiveStats = onToggleFloatingLiveStats,
        )
        QuickToolsSpecialGridCard(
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
        )
    }
}

@Composable
private fun QuickToolsMinimapCard(
    state: IslandMapUiState,
    backendMode: String,
    activeVirtualDisplayId: Int,
    isFloatingActive: Boolean,
    isFloatingLiveStatsEnabled: Boolean,
    onOpenEditor: () -> Unit,
    onToggleFloating: (Boolean) -> Unit,
    onToggleFloatingLiveStats: (Boolean) -> Unit,
) {
    val canFloat = FloatingMinimapController.canEnableFloatingMinimap(backendMode, activeVirtualDisplayId)
    val isAccessibility = backendMode.trim().equals("accessibility", ignoreCase = true)
    val scheme = MaterialTheme.colorScheme
    val canvasShape = RoundedCornerShape(MaaTheme.style.radii.inner)

    MaaCard(
        title = stringResource(R.string.tasks_tools_minimap_title),
        trailing = state.meta?.let {
            {
                Text(
                    text = stringResource(R.string.map_active_counter, state.evaluated.activeIds.size, state.evaluated.totalTrees),
                    style = MaterialTheme.typography.labelMedium.copy(fontWeight = FontWeight.SemiBold, fontFeatureSettings = "tnum"),
                    color = scheme.primary,
                    maxLines = 1,
                )
            }
        },
        contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
    ) {
        val meta = state.meta
        if (meta != null) {
            val previewCamera = if ((state.minimapState?.updatedAtMs ?: 0L) > 0L) MapCameraMode.FOLLOW_PLAYER else MapCameraMode.OVERVIEW
            val previewViewport = rememberIslandMapViewportState(if (previewCamera == MapCameraMode.FOLLOW_PLAYER) 1.6f else 1f)
            LaunchedEffect(previewCamera) {
                previewViewport.zoom = if (previewCamera == MapCameraMode.FOLLOW_PLAYER) 1.6f else 1f
                if (previewCamera == MapCameraMode.OVERVIEW) {
                    previewViewport.pan = Offset.Zero
                }
            }
            Box(
                modifier = Modifier
                    .fillMaxWidth().height(128.dp).clip(canvasShape)
                    .border(MaaDesignTokens.Separator.thickness, scheme.outlineVariant, canvasShape)
                    .maaClickable(shape = canvasShape, pressScale = false, onClick = onOpenEditor),
            ) {
                IslandMapCanvas(
                    meta = meta, mergedObjects = state.mergedObjects, overrides = state.overrides,
                    evaluated = state.evaluated, minimapState = state.minimapState, grid = state.grid,
                    panoramaBitmap = state.panoramaBitmap, layers = state.layers, editMode = MapEditMode.BROWSE,
                    cameraMode = previewCamera, viewport = previewViewport, interactive = false,
                    showZoneLabels = false, modifier = Modifier.matchParentSize(),
                )
            }
        } else {
            Surface(
                modifier = Modifier.fillMaxWidth().height(88.dp).maaClickable(shape = canvasShape, onClick = onOpenEditor),
                shape = canvasShape, color = scheme.surfaceContainerLow,
                border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = MaaDesignTokens.Spacing.md),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs, Alignment.CenterVertically),
                ) {
                    Icon(Icons.Outlined.Map, null, tint = scheme.onSurfaceVariant, modifier = Modifier.size(MaaDesignTokens.IconSize.md))
                    Text(stringResource(R.string.map_live_card_no_cache), style = MaterialTheme.typography.bodySmall, color = scheme.onSurfaceVariant, maxLines = 2, overflow = TextOverflow.Ellipsis)
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                Text(
                    text = stringResource(R.string.tasks_tools_minimap_floating_toggle),
                    style = MaterialTheme.typography.bodyMedium,
                    color = if (canFloat) scheme.onSurface else scheme.onSurfaceVariant,
                )
                if (!canFloat) {
                    Text(
                        text = stringResource(if (isAccessibility) R.string.map_floating_disabled_accessibility else R.string.map_floating_disabled_no_vd),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
            MaaSwitch(checked = isFloatingActive && canFloat, onCheckedChange = onToggleFloating, enabled = canFloat)
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                Text(
                    text = stringResource(R.string.tasks_tools_live_stats_floating_toggle),
                    style = MaterialTheme.typography.bodyMedium,
                    color = if (!isAccessibility) scheme.onSurface else scheme.onSurfaceVariant,
                )
                Text(
                    text = stringResource(
                        if (isAccessibility) {
                            R.string.map_floating_disabled_accessibility
                        } else {
                            R.string.tasks_tools_live_stats_floating_hint
                        },
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            MaaSwitch(
                checked = isFloatingLiveStatsEnabled && !isAccessibility,
                onCheckedChange = onToggleFloatingLiveStats,
                enabled = !isAccessibility,
            )
        }

        MaaOutlinedButton(onClick = onOpenEditor, modifier = Modifier.fillMaxWidth()) {
            Text(stringResource(R.string.tasks_tools_open_map_editor), maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

private data class QuickToolItem(
    val icon: ImageVector,
    @param:StringRes val titleRes: Int,
    @param:StringRes val descRes: Int,
    val onClick: () -> Unit,
)

@Composable
private fun QuickToolsSpecialGridCard(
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
    onOpenRedeemCodes: () -> Unit,
    onOpenBlueprintManager: () -> Unit,
) {
    val tools = listOf(
        QuickToolItem(Icons.Outlined.BarChart, R.string.tasks_tools_fishing_stats_title, R.string.tasks_tools_fishing_stats_desc, onOpenFishingStats),
        QuickToolItem(Icons.Outlined.CheckCircle, R.string.tasks_tools_checklist_title, R.string.tasks_tools_checklist_desc, onOpenDailyChecklist),
        QuickToolItem(Icons.Outlined.Pets, R.string.tasks_tools_creature_title, R.string.tasks_tools_creature_desc, onOpenCreatureWorkbench),
        QuickToolItem(Icons.Outlined.EmojiEvents, R.string.fp_quick_tool_title, R.string.fp_quick_tool_desc, onOpenFootprintsHandbook),
        QuickToolItem(Icons.Outlined.Eco, R.string.tasks_tools_crop_title, R.string.tasks_tools_crop_desc, onOpenCropWorkbench),
        QuickToolItem(Icons.Outlined.Build, R.string.tasks_tools_living_title, R.string.tasks_tools_living_desc, onOpenLivingWorkbench),
        QuickToolItem(Icons.Outlined.Explore, R.string.tasks_tools_starsea_title, R.string.tasks_tools_starsea_desc, onOpenStarseaWorkbench),
        QuickToolItem(Icons.Outlined.Groups, R.string.tasks_tools_neighbor_title, R.string.tasks_tools_neighbor_desc, onOpenNeighborHandbook),
        QuickToolItem(Icons.Outlined.LocalFlorist, R.string.tasks_tools_flower_title, R.string.tasks_tools_flower_desc, onOpenFlowerWorkbench),
        QuickToolItem(Icons.Outlined.RestaurantMenu, R.string.recipe_workbench_tile_title, R.string.recipe_workbench_tile_desc, onOpenRecipeWorkbench),
        QuickToolItem(Icons.Outlined.MusicNote, R.string.tasks_tools_music_title, R.string.tasks_tools_music_desc, onOpenMusicWorkbench),
        QuickToolItem(Icons.Outlined.Timer, R.string.compost_screen_title, R.string.tasks_tools_compost_desc, onOpenCompostTimer),
        QuickToolItem(Icons.Outlined.Storefront, R.string.bazaar_screen_title, R.string.tasks_tools_bazaar_desc, onOpenGalacticBazaar),
        QuickToolItem(Icons.Outlined.Public, R.string.tasks_tools_aggregator_title, R.string.tasks_tools_aggregator_desc, onOpenAggregator),
        QuickToolItem(Icons.Outlined.PhotoLibrary, R.string.gallery_screen_title, R.string.tasks_tools_gallery_desc, onOpenLocalGallery),
        QuickToolItem(Icons.Outlined.CardGiftcard, R.string.tasks_tools_redeem_title, R.string.tasks_tools_redeem_desc, onOpenRedeemCodes),
        QuickToolItem(Icons.Outlined.Architecture, R.string.tasks_tools_blueprint_title, R.string.tasks_tools_blueprint_desc, onOpenBlueprintManager),
    )
    MaaCard(title = stringResource(R.string.tasks_tools_special_title), contentPadding = PaddingValues(MaaDesignTokens.Spacing.md)) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
            tools.chunked(2).forEach { pair ->
                Row(modifier = Modifier.fillMaxWidth().height(IntrinsicSize.Max), horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                    pair.forEach { item -> QuickToolTile(item = item, modifier = Modifier.weight(1f).fillMaxHeight()) }
                    if (pair.size == 1) {
                        Spacer(Modifier.weight(1f))
                    }
                }
            }
        }
    }
}

@Composable
private fun QuickToolTile(item: QuickToolItem, modifier: Modifier = Modifier) {
    val scheme = MaterialTheme.colorScheme
    val tileShape = RoundedCornerShape(MaaTheme.style.radii.button)
    Surface(
        modifier = modifier.maaClickable(shape = tileShape, onClick = item.onClick),
        shape = tileShape,
        color = scheme.surfaceContainerLow,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Icon(item.icon, contentDescription = null, tint = scheme.primary, modifier = Modifier.size(MaaDesignTokens.IconSize.md))
            Text(stringResource(item.titleRes), style = MaterialTheme.typography.labelLarge.copy(fontWeight = FontWeight.Medium), color = scheme.onSurface, maxLines = 1, overflow = TextOverflow.Ellipsis)
            Text(stringResource(item.descRes), style = MaterialTheme.typography.labelSmall, color = scheme.onSurfaceVariant, maxLines = 2, overflow = TextOverflow.Ellipsis)
        }
    }
}
