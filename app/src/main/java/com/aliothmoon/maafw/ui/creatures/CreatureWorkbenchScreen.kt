package com.aliothmoon.maafw.ui.creatures

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.automirrored.outlined.ViewList
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.GridView
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.MenuBook
import androidx.compose.material.icons.outlined.NightsStay
import androidx.compose.material.icons.outlined.PushPin
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.TrackChanges
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material.icons.outlined.WbSunny
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.PrimaryTabRow
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.creature.CreatureAreaFilter
import com.aliothmoon.maafw.creature.CreatureDisplayFormatter
import com.aliothmoon.maafw.creature.CreatureExcludeState
import com.aliothmoon.maafw.creature.CreatureMatchMode
import com.aliothmoon.maafw.creature.CreatureSeason
import com.aliothmoon.maafw.creature.CreatureSortMode
import com.aliothmoon.maafw.creature.CreatureStarseaScope
import com.aliothmoon.maafw.creature.CreatureTimeOfDay
import com.aliothmoon.maafw.creature.CreatureWeather
import com.aliothmoon.maafw.creature.GameClockOverride
import com.aliothmoon.maafw.creature.GameServerRegion
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.i18n.uiTextJoin
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChipsBar
import com.aliothmoon.maafw.ui.handbook.HandbookFilterOption
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.handbook.HandbookMultiFilterSelector
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressSheet
import java.util.Locale

/** 独立生物工作台路由常量（供协调者无冲突接入导航图）。 */
object CreatureRoutes {
    const val CREATURE_WORKBENCH: String = "creature_workbench"
}

/**
 * 独立生物百科与捕捉计划器工作台页面（Material 3 / Jetpack Compose）：
 * - 双 Tab：「图鉴浏览」与「捕捉计划器」；
 * - 页头进度胶囊支持弹出「按大类 / 按套组」双视角进度明细，全选/清空/原位撤销且跨重叠分组自动失效旧撤销（#1903）；
 * - 接入 [AlbumProgressBus] 只读状态流与公开写入接口，卡片与图鉴槽位均支持点图标直切收集态（#1902）；
 * - 游戏内实时钟条（自动推算季节与区服时段，支持模拟时间/季节/天气与一键「当前可抓」）；
 * - 通用四图鉴多选/反选/已选条件 chips 逐项 × 与清空原位撤销（#1897），明确区分「白天可遇」与「白天限定」；
 * - 支持多位友邻送礼「任一 / 同时」组合与反选反查、多维排除条件、以及星海星屿直达回调 [onJumpToStarsea]。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun CreatureWorkbenchScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    initialTab: CreatureWorkbenchTab = CreatureWorkbenchTab.BROWSE,
    initialCreatureId: String? = null,
    onJumpToStarsea: ((isletId: String, highlightCreatureId: String?) -> Unit)? = null,
    viewModel: CreatureWorkbenchViewModel? = null,
) {
    val context = LocalContext.current
    val languageTag = rememberCreatureLanguageTag()
    val registryState by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val albumState by AlbumProgressBus.state.collectAsStateWithLifecycle()
    val activeAccountId = registryState.activeAccountKey.ifBlank { "default" }

    val resolvedVm: CreatureWorkbenchViewModel = viewModel ?: viewModel(
        factory = remember(initialTab, initialCreatureId) {
            CreatureWorkbenchViewModel.factory(
                initialTab = initialTab,
                initialCreatureId = initialCreatureId,
            )
        },
    )
    val state by resolvedVm.uiState.collectAsStateWithLifecycle()

    LaunchedEffect(context, resolvedVm) {
        resolvedVm.loadCatalogsFromContext(
            context = context,
            accountId = activeAccountId,
            languageTag = languageTag,
            collectedIds = albumState.collectedIds,
            radiantIds = albumState.radiantSpeciesIds,
        )
    }

    LaunchedEffect(
        activeAccountId,
        languageTag,
        albumState.collectedIds,
        albumState.radiantSpeciesIds,
        state.isLoading,
    ) {
        if (!state.isLoading) {
            resolvedVm.syncContext(
                accountId = activeAccountId,
                languageTag = languageTag,
                collectedIds = albumState.collectedIds,
                radiantIds = albumState.radiantSpeciesIds,
            )
        }
    }

    var progressSheetOpen by remember { mutableStateOf(false) }
    var clockSheetOpen by remember { mutableStateOf(false) }
    var browseExcludeSheetOpen by remember { mutableStateOf(false) }
    var neighborGiftSheetOpen by remember { mutableStateOf(false) }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.creature_wb_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        if (!state.isLoading) {
                            HandbookProgressPill(
                                label = stringResource(R.string.creature_wb_progress_pill_label),
                                collected = if (state.progressLoaded) state.collectedCount else null,
                                total = state.totalSpeciesCount,
                                onClick = { progressSheetOpen = true },
                            )
                        }
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.creature_wb_back),
                        )
                    }
                },
                actions = {
                    if (!state.isLoading && state.activeTab == CreatureWorkbenchTab.BROWSE && state.filters.hasActiveFilters) {
                        IconButton(onClick = resolvedVm::clearAllFilters) {
                            Icon(
                                imageVector = Icons.Outlined.RestartAlt,
                                contentDescription = stringResource(R.string.creature_wb_filter_clear_all),
                            )
                        }
                    }
                    PetitHelpButton(workbenchId = "creatures")
                },
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            PrimaryTabRow(selectedTabIndex = state.activeTab.ordinal) {
                Tab(
                    selected = state.activeTab == CreatureWorkbenchTab.BROWSE,
                    onClick = { resolvedVm.selectTab(CreatureWorkbenchTab.BROWSE) },
                    text = {
                        Text(
                            text = stringResource(R.string.creature_wb_tab_browse),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    },
                )
                Tab(
                    selected = state.activeTab == CreatureWorkbenchTab.PLANNER,
                    onClick = { resolvedVm.selectTab(CreatureWorkbenchTab.PLANNER) },
                    text = {
                        val badge = state.plannerBadgeCount
                        Text(
                            text = if (badge > 0) {
                                stringResource(R.string.creature_wb_tab_planner_count_fmt, badge)
                            } else {
                                stringResource(R.string.creature_wb_tab_planner)
                            },
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    },
                )
            }

            if (state.isLoading) {
                Box(
                    modifier = Modifier.fillMaxSize(),
                    contentAlignment = Alignment.Center,
                ) {
                    CircularProgressIndicator()
                }
            } else {
                when (state.activeTab) {
                    CreatureWorkbenchTab.BROWSE -> CreatureBrowseTabContent(
                        state = state,
                        vm = resolvedVm,
                        onOpenClockSimulator = { clockSheetOpen = true },
                        onOpenExcludeSheet = { browseExcludeSheetOpen = true },
                        onOpenNeighborGiftSheet = { neighborGiftSheetOpen = true },
                    )
                    CreatureWorkbenchTab.PLANNER -> CreaturePlannerPanel(
                        state = state,
                        onQueryChange = resolvedVm::updatePlannerQuery,
                        onAreaChange = resolvedVm::selectPlannerArea,
                        onSeasonChange = resolvedVm::selectPlannerSeason,
                        onTimeChange = resolvedVm::selectPlannerTime,
                        onWeatherChange = resolvedVm::selectPlannerWeather,
                        onToggleExcludeSeason = resolvedVm::togglePlannerExcludeSeason,
                        onToggleExcludeTime = resolvedVm::togglePlannerExcludeTime,
                        onToggleExcludeWeather = resolvedVm::togglePlannerExcludeWeather,
                        onClearExclusions = resolvedVm::clearPlannerExclusions,
                        onToggleTarget = resolvedVm::toggleTarget,
                        onAddTargets = resolvedVm::addTargets,
                        onRemoveTargets = resolvedVm::removeTargets,
                        onClearTargets = resolvedVm::clearTargets,
                        onCompanionScopeChange = resolvedVm::selectCompanionScope,
                        onPlanSortChange = resolvedVm::selectPlanSortMode,
                        onToggleOnlyMissingCompanions = resolvedVm::toggleOnlyMissingCompanions,
                        onTogglePinPlan = resolvedVm::togglePinPlan,
                        onClearPinnedPlans = resolvedVm::clearPinnedPlans,
                        onToggleOwned = resolvedVm::toggleCollected,
                        onOpenCreature = resolvedVm::inspectCreature,
                        onJumpToStarsea = onJumpToStarsea,
                    )
                }
            }
        }
    }

    // 页头进度明细弹窗 (#1903)：同时提供「按生物大类」与「按图鉴套组」重叠视角
    if (progressSheetOpen && !state.isLoading) {
        val allIds = remember(state.catalog) { state.catalog.species.map { it.id } }
        val kindGroups = listOf(HarvestKind.FISH, HarvestKind.INSECT, HarvestKind.SHORE).map { kind ->
            HandbookProgressGroup(
                id = kind.wire,
                sectionKey = "kind",
                title = stringResource(CreatureDisplayFormatter.kindLabelRes(kind)),
                itemIds = state.catalog.speciesByKind(kind).map { it.id },
            )
        }
        val setGroups = state.catalog.sets.mapNotNull { setSpec ->
            val ids = state.catalog.species.filter { it.set == setSpec.id }.map { it.id }
            if (ids.isEmpty()) return@mapNotNull null
            HandbookProgressGroup(
                id = setSpec.id,
                sectionKey = "set",
                title = CreatureDisplayFormatter.formatSetName(setSpec, state.languageTag),
                itemIds = ids,
            )
        }
        val sections = listOf(
            HandbookProgressSection(
                key = "kind",
                title = stringResource(R.string.creature_wb_progress_by_kind),
                groups = kindGroups,
            ),
            HandbookProgressSection(
                key = "set",
                title = stringResource(R.string.creature_wb_progress_by_set),
                groups = setGroups,
            ),
        )
        HandbookProgressSheet(
            title = stringResource(R.string.creature_wb_progress_sheet_title),
            allItemIds = allIds,
            collectedIds = state.collectedIds,
            sections = sections,
            undoState = state.progressUndoState,
            onApplyBatch = resolvedVm::applyProgressBatch,
            onUndoBatch = resolvedVm::undoProgressBatch,
            onDismiss = { progressSheetOpen = false },
        )
    }

    // 游戏时钟模拟弹窗
    if (clockSheetOpen) {
        GameClockSimulatorSheet(
            state = state,
            onSelectServer = resolvedVm::selectServerRegion,
            onUpdateOverride = resolvedVm::updateClockOverride,
            onResetSimulation = resolvedVm::resetClockSimulation,
            onDismiss = { clockSheetOpen = false },
        )
    }

    // 图鉴浏览排除筛选弹窗
    if (browseExcludeSheetOpen) {
        CreatureExcludeFilterSheet(
            exclusions = state.filters.exclusions,
            dimensions = CreatureExcludeState.ALL_DIMENSIONS,
            isPlanner = false,
            onToggleSeason = resolvedVm::toggleBrowseExcludeSeason,
            onToggleTime = resolvedVm::toggleBrowseExcludeTime,
            onToggleWeather = resolvedVm::toggleBrowseExcludeWeather,
            onClear = resolvedVm::clearBrowseExclusions,
            onDismiss = { browseExcludeSheetOpen = false },
        )
    }

    // 多位友邻送礼组合筛选弹窗 (#1897)
    if (neighborGiftSheetOpen) {
        NeighborGiftFilterSheet(
            state = state,
            onCombinatorChange = resolvedVm::setNeighborGiftCombinator,
            onToggleReaction = resolvedVm::toggleNeighborGiftReaction,
            onClear = resolvedVm::clearNeighborGiftFilter,
            onDismiss = { neighborGiftSheetOpen = false },
        )
    }

    // 生物详情弹窗
    val inspected = state.inspectedCreature
    if (inspected != null) {
        CreatureDetailSheet(
            spec = inspected,
            state = state,
            onToggleCollected = { resolvedVm.toggleCollected(inspected.id) },
            onToggleTarget = { resolvedVm.toggleTarget(inspected.id) },
            onPlanForCreature = { resolvedVm.openPlannerForCreature(inspected.id) },
            onOpenCreature = { resolvedVm.inspectCreature(it) },
            onJumpToStarsea = onJumpToStarsea,
            onDismiss = { resolvedVm.inspectCreature(null) },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CreatureBrowseTabContent(
    state: CreatureWorkbenchUiState,
    vm: CreatureWorkbenchViewModel,
    onOpenClockSimulator: () -> Unit,
    onOpenExcludeSheet: () -> Unit,
    onOpenNeighborGiftSheet: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    var moreFiltersOpen by remember { mutableStateOf(false) }
    var sortMenuOpen by remember { mutableStateOf(false) }
    var isletMenuOpen by remember { mutableStateOf(false) }

    val filters = state.filters

    val kindOptions = listOf(HarvestKind.FISH, HarvestKind.INSECT, HarvestKind.SHORE).map { kind ->
        HandbookFilterOption(
            value = kind,
            label = stringResource(CreatureDisplayFormatter.kindLabelRes(kind)),
            count = state.catalog.countByKind(kind),
        )
    }
    val habitatOptions = state.habitatOptions.map { hab ->
        HandbookFilterOption(
            value = hab,
            label = CreatureDisplayFormatter.formatHabitat(hab).asString(),
        )
    }
    val rarityOptions = listOf(FishRarity.GOLD, FishRarity.PURPLE, FishRarity.NORMAL).map { rarity ->
        HandbookFilterOption(
            value = rarity,
            label = stringResource(CreatureDisplayFormatter.rarityLabelRes(rarity)),
        )
    }

    val activeChips = buildActiveFilterChips(state)
    val moreFilterCount = (if (filters.time != null) 1 else 0) +
        (if (filters.weather != null) 1 else 0) +
        (if (filters.season != null) 1 else 0) +
        (if (filters.ranks.isNotEmpty()) 1 else 0) +
        (if (filters.neighborGiftFilter.isActive) 1 else 0) +
        (if (!filters.exclusions.isEmpty) 1 else 0)

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            horizontal = MaaDesignTokens.Spacing.md,
            vertical = MaaDesignTokens.Spacing.md,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // 1. 游戏内实时钟条
        item(key = "clock_banner") {
            GameClockBannerCard(
                state = state,
                onToggleAvailableNow = vm::toggleAvailableNowOnly,
                onOpenSimulator = onOpenClockSimulator,
                onResetSimulation = vm::resetClockSimulation,
            )
        }

        // 2. 主筛选与搜索卡
        item(key = "filter_card") {
            MaaCard {
                OutlinedTextField(
                    value = filters.query,
                    onValueChange = vm::updateSearchQuery,
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                    placeholder = { Text(stringResource(R.string.creature_wb_search_placeholder)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = if (filters.query.isNotEmpty()) {
                        {
                            IconButton(onClick = { vm.updateSearchQuery("") }) {
                                Icon(
                                    imageVector = Icons.Outlined.Clear,
                                    contentDescription = stringResource(R.string.creature_wb_clear_search_cd),
                                )
                            }
                        }
                    } else {
                        null
                    },
                )

                // 区域切换条（带实时计数）
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    CreatureAreaFilter.entries.forEach { area ->
                        val count = state.areaCounts[area] ?: 0
                        MaaChoiceChip(
                            label = "${stringResource(CreatureDisplayFormatter.areaFilterLabelRes(area))} ($count)",
                            selected = filters.area == area,
                            onClick = { vm.selectArea(area) },
                        )
                    }
                }

                // 选中星海时展示星海子区与具体星屿筛选
                if (filters.area == CreatureAreaFilter.STARSEA) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        CreatureStarseaScope.entries.forEach { scope ->
                            MaaChoiceChip(
                                label = stringResource(CreatureDisplayFormatter.starseaScopeLabelRes(scope)),
                                selected = filters.starseaScope == scope && filters.starseaIsletId.isNullOrBlank(),
                                onClick = { vm.selectStarseaScope(scope) },
                            )
                        }
                        val islets = state.starseaCatalog?.islets.orEmpty()
                        if (islets.isNotEmpty()) {
                            Box {
                                val selectedIsletName = filters.starseaIsletId?.let { id ->
                                    state.starseaCatalog?.isletById?.get(id)?.displayName(state.languageTag)
                                }
                                MaaChoiceChip(
                                    label = selectedIsletName ?: stringResource(R.string.creature_wb_starsea_all_islets),
                                    selected = !filters.starseaIsletId.isNullOrBlank(),
                                    onClick = { isletMenuOpen = true },
                                )
                                DropdownMenu(
                                    expanded = isletMenuOpen,
                                    onDismissRequest = { isletMenuOpen = false },
                                ) {
                                    DropdownMenuItem(
                                        text = { Text(stringResource(R.string.creature_wb_starsea_all_islets)) },
                                        onClick = {
                                            isletMenuOpen = false
                                            vm.selectStarseaIslet(null)
                                        },
                                    )
                                    islets.forEach { islet ->
                                        DropdownMenuItem(
                                            text = { Text(islet.displayName(state.languageTag)) },
                                            onClick = {
                                                isletMenuOpen = false
                                                vm.selectStarseaIslet(islet.id)
                                            },
                                        )
                                    }
                                }
                            }
                        }
                    }
                }

                // 收集态行 + 当季范围开关
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    AlbumCollectionFilter.entries.forEach { cf ->
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.collectionFilterLabelRes(cf)),
                            selected = filters.collectionFilter == cf,
                            onClick = { vm.selectCollectionFilter(cf) },
                        )
                    }
                    MaaChoiceChip(
                        label = stringResource(
                            if (filters.currentSeasonScope) R.string.creature_wb_scope_current_season
                            else R.string.creature_wb_scope_all_seasons,
                        ),
                        selected = filters.currentSeasonScope,
                        onClick = vm::toggleCurrentSeasonScope,
                    )
                }

                // 通用四图鉴多选/反选下拉行（品质首位，大类与栖息地并排）+ 排序 + 更多筛选
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.creature_wb_filter_rarity),
                        options = rarityOptions,
                        selection = HandbookMultiSelection(filters.rarities, filters.excludedRarities),
                        onSelectionChange = vm::updateRaritySelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.creature_wb_filter_kind),
                        options = kindOptions,
                        selection = HandbookMultiSelection(filters.kinds, filters.excludedKinds),
                        onSelectionChange = vm::updateKindSelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.creature_wb_filter_habitat),
                        options = habitatOptions,
                        selection = HandbookMultiSelection(filters.habitats, filters.excludedHabitats),
                        onSelectionChange = vm::updateHabitatSelection,
                    )

                    // 排序下拉
                    Box {
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.sortModeLabelRes(filters.sortBy)),
                            selected = filters.sortBy != CreatureSortMode.DEFAULT,
                            onClick = { sortMenuOpen = true },
                        )
                        DropdownMenu(
                            expanded = sortMenuOpen,
                            onDismissRequest = { sortMenuOpen = false },
                        ) {
                            CreatureSortMode.entries.forEach { mode ->
                                DropdownMenuItem(
                                    text = { Text(stringResource(CreatureDisplayFormatter.sortModeLabelRes(mode))) },
                                    trailingIcon = if (filters.sortBy == mode) {
                                        { Icon(Icons.Outlined.Check, contentDescription = null, modifier = Modifier.size(16.dp)) }
                                    } else {
                                        null
                                    },
                                    onClick = {
                                        sortMenuOpen = false
                                        vm.selectSortMode(mode)
                                    },
                                )
                            }
                        }
                    }

                    // 更多筛选折叠触发器
                    MaaChoiceChip(
                        label = if (moreFilterCount > 0) {
                            stringResource(R.string.creature_wb_more_filters_count_fmt, moreFilterCount)
                        } else {
                            stringResource(R.string.creature_wb_more_filters)
                        },
                        selected = moreFiltersOpen || moreFilterCount > 0,
                        leading = {
                            Icon(
                                imageVector = Icons.Outlined.Tune,
                                contentDescription = null,
                                modifier = Modifier.size(15.dp),
                            )
                        },
                        onClick = { moreFiltersOpen = !moreFiltersOpen },
                    )
                }

                // 展开的高级筛选区（区分白天可遇/白天限定、天气可遇/限定、季节、星级、多位友邻送礼、排除筛选）
                if (moreFiltersOpen) {
                    HorizontalDivider()
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(
                            text = stringResource(R.string.creature_wb_dim_time),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onSurfaceVariant,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_any),
                                selected = filters.time == null && !filters.availableNowOnly,
                                onClick = { vm.selectTimeFilter(null) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_day_pool),
                                selected = filters.time == CreatureTimeOfDay.DAY &&
                                    filters.effectiveTimeMatchMode == CreatureMatchMode.POOL,
                                onClick = { vm.selectTimeFilter(CreatureTimeOfDay.DAY, CreatureMatchMode.POOL) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_day_exclusive),
                                selected = filters.time == CreatureTimeOfDay.DAY &&
                                    filters.effectiveTimeMatchMode == CreatureMatchMode.EXCLUSIVE,
                                onClick = { vm.selectTimeFilter(CreatureTimeOfDay.DAY, CreatureMatchMode.EXCLUSIVE) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_night_pool),
                                selected = filters.time == CreatureTimeOfDay.NIGHT &&
                                    filters.effectiveTimeMatchMode == CreatureMatchMode.POOL,
                                onClick = { vm.selectTimeFilter(CreatureTimeOfDay.NIGHT, CreatureMatchMode.POOL) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_time_night_exclusive),
                                selected = filters.time == CreatureTimeOfDay.NIGHT &&
                                    filters.effectiveTimeMatchMode == CreatureMatchMode.EXCLUSIVE,
                                onClick = { vm.selectTimeFilter(CreatureTimeOfDay.NIGHT, CreatureMatchMode.EXCLUSIVE) },
                            )
                        }

                        Text(
                            text = stringResource(R.string.creature_wb_dim_weather),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onSurfaceVariant,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_any),
                                selected = filters.weather == null,
                                onClick = { vm.selectWeatherFilter(null) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_clear),
                                selected = filters.weather == CreatureWeather.CLEAR,
                                onClick = { vm.selectWeatherFilter(CreatureWeather.CLEAR, CreatureMatchMode.POOL) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_rain_pool),
                                selected = filters.weather == CreatureWeather.RAIN &&
                                    filters.effectiveWeatherMatchMode == CreatureMatchMode.POOL,
                                onClick = { vm.selectWeatherFilter(CreatureWeather.RAIN, CreatureMatchMode.POOL) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_rain_exclusive),
                                selected = filters.weather == CreatureWeather.RAIN &&
                                    filters.effectiveWeatherMatchMode == CreatureMatchMode.EXCLUSIVE,
                                onClick = { vm.selectWeatherFilter(CreatureWeather.RAIN, CreatureMatchMode.EXCLUSIVE) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_snow_pool),
                                selected = filters.weather == CreatureWeather.SNOW &&
                                    filters.effectiveWeatherMatchMode == CreatureMatchMode.POOL,
                                onClick = { vm.selectWeatherFilter(CreatureWeather.SNOW, CreatureMatchMode.POOL) },
                            )
                            MaaChoiceChip(
                                label = stringResource(R.string.creature_wb_weather_snow_exclusive),
                                selected = filters.weather == CreatureWeather.SNOW &&
                                    filters.effectiveWeatherMatchMode == CreatureMatchMode.EXCLUSIVE,
                                onClick = { vm.selectWeatherFilter(CreatureWeather.SNOW, CreatureMatchMode.EXCLUSIVE) },
                            )
                        }

                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            listOf(1, 2, 3).forEach { rank ->
                                MaaChoiceChip(
                                    label = CreatureDisplayFormatter.formatRankStars(rank),
                                    selected = rank in filters.ranks,
                                    onClick = { vm.toggleRankFilter(rank) },
                                )
                            }
                            MaaChoiceChip(
                                label = if (filters.neighborGiftFilter.isActive) {
                                    stringResource(
                                        R.string.creature_wb_neighbor_gift_count_fmt,
                                        filters.neighborGiftFilter.activeCriteria.size,
                                    )
                                } else {
                                    stringResource(R.string.creature_wb_neighbor_gift_trigger)
                                },
                                selected = filters.neighborGiftFilter.isActive,
                                leading = {
                                    Icon(Icons.Outlined.Groups, contentDescription = null, modifier = Modifier.size(15.dp))
                                },
                                onClick = onOpenNeighborGiftSheet,
                            )
                            CreatureExcludeTriggerChip(
                                count = filters.exclusions.totalCount,
                                onClick = onOpenExcludeSheet,
                            )
                        }
                    }
                }

                // 生效条件 chips 逐项 × 与清空原位撤销 (#1897)
                HandbookActiveFilterChipsBar(
                    chips = activeChips,
                    canUndoClear = state.canUndoClearFilters,
                    onRemoveChip = { chip -> removeActiveFilterChip(chip, vm, state) },
                    onClearAll = vm::clearAllFilters,
                    onUndoClear = vm::undoClearFilters,
                )

                // 摘要统计 + 视图切换 + 当前情景钉选对比
                HorizontalDivider()
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            text = stringResource(
                                R.string.creature_wb_pool_summary_fmt,
                                state.poolSummary.totalCount,
                                state.poolSummary.missingCount,
                                state.poolSummary.rareCount,
                                state.poolSummary.avgPrice,
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.creature_wb_tap_icon_hint),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        if (state.currentScenarioPlan != null) {
                            IconButton(
                                enabled = state.currentScenarioPinned || state.canPinMorePlans,
                                onClick = vm::togglePinCurrentScenario,
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.PushPin,
                                    contentDescription = stringResource(
                                        if (state.currentScenarioPinned) R.string.creature_wb_pinned_to_compare
                                        else R.string.creature_wb_pin_to_compare,
                                    ),
                                    tint = if (state.currentScenarioPinned) scheme.primary else scheme.onSurfaceVariant,
                                    modifier = Modifier.size(20.dp),
                                )
                            }
                        }
                        ViewModeIconToggle(
                            selected = state.viewMode == CreatureViewMode.GRID,
                            icon = Icons.Outlined.GridView,
                            contentDescription = stringResource(R.string.creature_wb_view_grid),
                            onClick = { vm.selectViewMode(CreatureViewMode.GRID) },
                        )
                        ViewModeIconToggle(
                            selected = state.viewMode == CreatureViewMode.LIST,
                            icon = Icons.AutoMirrored.Outlined.ViewList,
                            contentDescription = stringResource(R.string.creature_wb_view_list),
                            onClick = { vm.selectViewMode(CreatureViewMode.LIST) },
                        )
                        ViewModeIconToggle(
                            selected = state.viewMode == CreatureViewMode.ALBUM,
                            icon = Icons.Outlined.MenuBook,
                            contentDescription = stringResource(R.string.creature_wb_view_album),
                            onClick = { vm.selectViewMode(CreatureViewMode.ALBUM) },
                        )
                    }
                }
            }
        }

        // 3. 生物列表正文
        if (state.visibleCreatures.isEmpty()) {
            item(key = "browse_empty") {
                MaaEmptyState(
                    icon = Icons.Outlined.Search,
                    title = stringResource(R.string.creature_wb_empty_title),
                    hint = stringResource(R.string.creature_wb_empty_hint),
                    action = if (filters.hasActiveFilters) {
                        {
                            MaaOutlinedButton(onClick = vm::clearAllFilters) {
                                Text(stringResource(R.string.creature_wb_filter_clear_all))
                            }
                        }
                    } else {
                        null
                    },
                )
            }
        } else {
            when (state.viewMode) {
                CreatureViewMode.GRID -> {
                    val rows = state.visibleCreatures.chunked(2)
                    items(
                        items = rows,
                        key = { row -> row.joinToString("_") { it.id } },
                    ) { rowSpecs ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            rowSpecs.forEach { spec ->
                                CreatureGridCard(
                                    spec = spec,
                                    collected = spec.id in state.collectedIds,
                                    targeted = spec.id in state.targetIds,
                                    languageTag = state.languageTag,
                                    onToggleCollected = { vm.toggleCollected(spec.id) },
                                    onOpenDetail = { vm.inspectCreature(spec.id) },
                                    modifier = Modifier.weight(1f),
                                )
                            }
                            if (rowSpecs.size == 1) {
                                Spacer(Modifier.weight(1f))
                            }
                        }
                    }
                }
                CreatureViewMode.LIST -> {
                    items(
                        items = state.visibleCreatures,
                        key = { it.id },
                    ) { spec ->
                        CreatureListRowCard(
                            spec = spec,
                            collected = spec.id in state.collectedIds,
                            targeted = spec.id in state.targetIds,
                            languageTag = state.languageTag,
                            onToggleCollected = { vm.toggleCollected(spec.id) },
                            onOpenDetail = { vm.inspectCreature(spec.id) },
                        )
                    }
                }
                CreatureViewMode.ALBUM -> {
                    items(
                        items = state.albumGroups,
                        key = { "album_${it.set.id}" },
                    ) { group ->
                        CreatureAlbumGroupCard(
                            group = group,
                            languageTag = state.languageTag,
                            onToggleCollected = vm::toggleCollected,
                            onOpenDetail = vm::inspectCreature,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun GameClockBannerCard(
    state: CreatureWorkbenchUiState,
    onToggleAvailableNow: () -> Unit,
    onOpenSimulator: () -> Unit,
    onResetSimulation: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val clock = state.clock
    val seasonLabel = stringResource(CreatureDisplayFormatter.seasonLabelRes(clock.effectiveSeason))
    val timeLabel = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(clock.effectiveTimeOfDay))
    val weatherLabel = clock.effectiveWeather?.let {
        stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(it))
    } ?: stringResource(R.string.creature_wb_weather_any)
    val serverLabel = stringResource(CreatureDisplayFormatter.serverRegionLabelRes(clock.server))
    val clockTimeStr = CreatureDisplayFormatter.formatClockTime(clock.serverHour, clock.serverMinute)

    val nextPhaseText = if (clock.minutesUntilNextPhase > 0) {
        val hours = clock.minutesUntilNextPhase / 60
        val mins = clock.minutesUntilNextPhase % 60
        val nextLabel = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(clock.nextTimeOfDay))
        stringResource(R.string.creature_wb_clock_next_phase_fmt, nextLabel, hours, mins)
    } else {
        null
    }

    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(38.dp)
                    .clip(RoundedCornerShape(10.dp))
                    .background(
                        if (clock.effectiveTimeOfDay == CreatureTimeOfDay.DAY) {
                            palette.warning.container
                        } else {
                            palette.info.container
                        },
                    ),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = if (clock.effectiveTimeOfDay == CreatureTimeOfDay.DAY) {
                        Icons.Outlined.WbSunny
                    } else {
                        Icons.Outlined.NightsStay
                    },
                    contentDescription = null,
                    tint = if (clock.effectiveTimeOfDay == CreatureTimeOfDay.DAY) {
                        palette.warning.content
                    } else {
                        palette.info.content
                    },
                    modifier = Modifier.size(20.dp),
                )
            }

            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = "$seasonLabel · $timeLabel · $clockTimeStr",
                        style = MaterialTheme.typography.titleSmall.copy(
                            fontWeight = FontWeight.Bold,
                            fontFeatureSettings = "tnum",
                        ),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    if (clock.isSimulating) {
                        MaaToneBadge(
                            text = stringResource(R.string.creature_wb_clock_simulating),
                            tone = palette.warning,
                        )
                    }
                }
                Text(
                    text = buildString {
                        append(serverLabel)
                        append(" · ")
                        append(weatherLabel)
                        if (nextPhaseText != null) {
                            append(" · ")
                            append(nextPhaseText)
                        }
                    },
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }

        if (clock.weatherImpossibleInSeason) {
            Text(
                text = stringResource(R.string.creature_wb_clock_winter_rain_warning),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.error,
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.creature_wb_catchable_now),
                selected = state.filters.availableNowOnly,
                onClick = onToggleAvailableNow,
            )
            MaaOutlinedButton(
                onClick = onOpenSimulator,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp),
            ) {
                Icon(Icons.Outlined.Schedule, contentDescription = null, modifier = Modifier.size(15.dp))
                Spacer(Modifier.size(4.dp))
                Text(
                    text = stringResource(R.string.creature_wb_clock_simulate_btn),
                    style = MaterialTheme.typography.labelMedium,
                )
            }
            if (clock.isSimulating) {
                TextButton(onClick = onResetSimulation) {
                    Text(
                        text = stringResource(R.string.creature_wb_clock_restore_live),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }
    }
}

@Composable
private fun CreatureGridCard(
    spec: HarvestSpeciesSpec,
    collected: Boolean,
    targeted: Boolean,
    languageTag: String,
    onToggleCollected: () -> Unit,
    onOpenDetail: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val rarity = remember(spec.rarity) { FishRarity.fromWire(spec.rarity) }
    val tone = creatureRarityTone(rarity, palette)
    val name = remember(spec.id, languageTag) { CreatureDisplayFormatter.formatSpeciesName(spec, languageTag) }
    val whereText = remember(spec.where) { CreatureDisplayFormatter.formatWhere(spec.where) }.asString()
    val habitatText = remember(spec.habitat) { CreatureDisplayFormatter.formatHabitat(spec.habitat) }.asString()
    val timeText = remember(spec.time) { CreatureDisplayFormatter.formatTime(spec.time) }.asString()
    val weatherText = remember(spec.weather) { CreatureDisplayFormatter.formatWeather(spec.weather) }.asString()

    val cardShape = RoundedCornerShape(12.dp)
    Surface(
        modifier = modifier.maaClickable(shape = cardShape, onClick = onOpenDetail),
        shape = cardShape,
        color = scheme.surfaceContainerLowest,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (collected) tone.content.copy(alpha = 0.45f) else scheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                // 点图标直接切换收集态 (#1902)
                CreatureCollectibleIconButton(
                    itemName = spec.name,
                    displayName = name,
                    collected = collected,
                    tone = tone,
                    size = 46.dp,
                    onToggle = onToggleCollected,
                )
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = name,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "$whereText · $habitatText",
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(
                            text = CreatureDisplayFormatter.formatRankStars(spec.rank),
                            style = MaterialTheme.typography.labelSmall,
                            color = palette.warning.content,
                        )
                        if (spec.price != null) {
                            Text(
                                text = stringResource(R.string.creature_wb_coins_fmt, spec.price),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = "$timeText · $weatherText",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                if (targeted) {
                    Icon(
                        imageVector = Icons.Outlined.TrackChanges,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(14.dp),
                    )
                }
            }
        }
    }
}

@Composable
private fun CreatureListRowCard(
    spec: HarvestSpeciesSpec,
    collected: Boolean,
    targeted: Boolean,
    languageTag: String,
    onToggleCollected: () -> Unit,
    onOpenDetail: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val rarity = remember(spec.rarity) { FishRarity.fromWire(spec.rarity) }
    val tone = creatureRarityTone(rarity, palette)
    val name = remember(spec.id, languageTag) { CreatureDisplayFormatter.formatSpeciesName(spec, languageTag) }
    val whereText = remember(spec.where) { CreatureDisplayFormatter.formatWhere(spec.where) }.asString()
    val habitatText = remember(spec.habitat) { CreatureDisplayFormatter.formatHabitat(spec.habitat) }.asString()
    val seasonText = remember(spec.seasons) { CreatureDisplayFormatter.formatSeasons(spec.seasons) }.asString()
    val timeText = remember(spec.time) { CreatureDisplayFormatter.formatTime(spec.time) }.asString()
    val weatherText = remember(spec.weather) { CreatureDisplayFormatter.formatWeather(spec.weather) }.asString()

    val shape = RoundedCornerShape(10.dp)
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onOpenDetail),
        shape = shape,
        color = scheme.surfaceContainerLowest,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (collected) tone.content.copy(alpha = 0.4f) else scheme.outlineVariant,
        ),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            CreatureCollectibleIconButton(
                itemName = spec.name,
                displayName = name,
                collected = collected,
                tone = tone,
                size = 44.dp,
                onToggle = onToggleCollected,
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = name,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = CreatureDisplayFormatter.formatRankStars(spec.rank),
                        style = MaterialTheme.typography.labelSmall,
                        color = palette.warning.content,
                    )
                    if (targeted) {
                        Icon(
                            imageVector = Icons.Outlined.TrackChanges,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(14.dp),
                        )
                    }
                }
                Text(
                    text = "$whereText · $habitatText",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = "$seasonText · $timeText · $weatherText",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            if (spec.price != null) {
                Text(
                    text = stringResource(R.string.creature_wb_coins_fmt, spec.price),
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontWeight = FontWeight.SemiBold,
                        fontFeatureSettings = "tnum",
                    ),
                    color = scheme.onSurface,
                )
            }
        }
    }
}

@Composable
private fun CreatureAlbumGroupCard(
    group: AlbumHandbookGroup,
    languageTag: String,
    onToggleCollected: (String) -> Unit,
    onOpenDetail: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val complete = group.totalInSet > 0 && group.collectedInSet >= group.totalInSet
    val ratio = if (group.totalInSet > 0) {
        (group.collectedInSet.toFloat() / group.totalInSet.toFloat()).coerceIn(0f, 1f)
    } else {
        0f
    }

    MaaCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            MaaToneBadge(
                text = stringResource(CreatureDisplayFormatter.albumKindLabelRes(group.kind)),
                tone = palette.info,
            )
            Text(
                text = CreatureDisplayFormatter.formatSetName(group.set, languageTag),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.weight(1f),
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = "${group.collectedInSet}/${group.totalInSet}",
                style = MaterialTheme.typography.labelMedium.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = if (complete) palette.success.content else scheme.primary,
            )
        }
        LinearProgressIndicator(
            progress = { ratio },
            modifier = Modifier.fillMaxWidth(),
            color = if (complete) palette.success.content else scheme.primary,
        )
        BoxWithConstraints(modifier = Modifier.fillMaxWidth()) {
            val columns = if (maxWidth >= 560.dp) 6 else 3
            val rows = group.visibleSlots.chunked(columns)
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                rows.forEach { rowSlots ->
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        rowSlots.forEach { slot ->
                            CreatureAlbumSlotCell(
                                slot = slot,
                                languageTag = languageTag,
                                onToggleCollected = { onToggleCollected(slot.species.id) },
                                onOpenDetail = { onOpenDetail(slot.species.id) },
                                modifier = Modifier.weight(1f),
                            )
                        }
                        repeat(columns - rowSlots.size) {
                            Spacer(Modifier.weight(1f))
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun CreatureAlbumSlotCell(
    slot: AlbumHandbookSlot,
    languageTag: String,
    onToggleCollected: () -> Unit,
    onOpenDetail: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val rarity = remember(slot.species.rarity) { FishRarity.fromWire(slot.species.rarity) }
    val tone = creatureRarityTone(rarity, palette)
    val name = remember(slot.species.id, languageTag) {
        CreatureDisplayFormatter.formatSpeciesName(slot.species, languageTag)
    }
    val shape = RoundedCornerShape(8.dp)

    Surface(
        modifier = modifier.maaClickable(shape = shape, onClick = onOpenDetail),
        shape = shape,
        color = if (slot.collected) tone.container.copy(alpha = 0.28f) else scheme.surfaceVariant.copy(alpha = 0.35f),
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (slot.collected) tone.content.copy(alpha = 0.5f) else scheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(6.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "#${slot.slotNumber}",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                if (slot.collected) {
                    Icon(
                        imageVector = Icons.Outlined.CheckCircle,
                        contentDescription = null,
                        tint = palette.success.content,
                        modifier = Modifier.size(13.dp),
                    )
                }
            }
            CreatureCollectibleIconButton(
                itemName = slot.species.name,
                displayName = name,
                collected = slot.collected,
                tone = tone,
                size = 42.dp,
                onToggle = onToggleCollected,
            )
            Text(
                text = name,
                style = MaterialTheme.typography.labelSmall,
                fontWeight = if (slot.collected) FontWeight.SemiBold else FontWeight.Normal,
                color = if (slot.collected) scheme.onSurface else scheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.fillMaxWidth(),
            )
        }
    }
}

/** 支持点击图标直切收集态的统一生物头像按钮 (#1902)。 */
@Composable
private fun CreatureCollectibleIconButton(
    itemName: String,
    displayName: String,
    collected: Boolean,
    tone: MaaTone,
    size: Dp,
    onToggle: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val boxShape = RoundedCornerShape(10.dp)
    Box(
        modifier = Modifier
            .size(size + 6.dp)
            .clip(boxShape)
            .background(if (collected) tone.container.copy(alpha = 0.48f) else scheme.surfaceVariant.copy(alpha = 0.5f))
            .border(
                width = MaaDesignTokens.Separator.thickness,
                color = if (collected) tone.content.copy(alpha = 0.5f) else scheme.outlineVariant,
                shape = boxShape,
            )
            .maaClickable(shape = boxShape, onClick = onToggle),
        contentAlignment = Alignment.Center,
    ) {
        HandbookItemIcon(
            itemName = itemName,
            size = size,
            locked = !collected,
            contentDescription = stringResource(R.string.creature_wb_toggle_collected_cd, displayName),
            fallback = {
                Text(
                    text = displayName.take(1),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Bold,
                    color = if (collected) tone.content else scheme.onSurfaceVariant,
                )
            },
        )
        if (collected) {
            Box(
                modifier = Modifier
                    .align(Alignment.BottomEnd)
                    .padding(2.dp)
                    .size(14.dp)
                    .clip(CircleShape)
                    .background(palette.success.content),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    tint = scheme.surface,
                    modifier = Modifier.size(10.dp),
                )
            }
        }
    }
}

@Composable
private fun ViewModeIconToggle(
    selected: Boolean,
    icon: androidx.compose.ui.graphics.vector.ImageVector,
    contentDescription: String,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val shape = RoundedCornerShape(8.dp)
    Surface(
        modifier = Modifier.maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = if (selected) scheme.primaryContainer else scheme.surfaceContainerLowest,
    ) {
        Icon(
            imageVector = icon,
            contentDescription = contentDescription,
            tint = if (selected) scheme.onPrimaryContainer else scheme.onSurfaceVariant,
            modifier = Modifier
                .padding(6.dp)
                .size(18.dp),
        )
    }
}

/** 游戏实时钟模拟设置弹窗：支持切区服、模拟季节/时段/天气与一键恢复实时。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun GameClockSimulatorSheet(
    state: CreatureWorkbenchUiState,
    onSelectServer: (GameServerRegion) -> Unit,
    onUpdateOverride: (GameClockOverride) -> Unit,
    onResetSimulation: () -> Unit,
    onDismiss: () -> Unit,
) {
    val override = state.clockOverride
    val scheme = MaterialTheme.colorScheme

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.creature_wb_clock_sheet_title),
                onClose = onDismiss,
            )

            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.creature_wb_clock_server_label),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    GameServerRegion.entries.forEach { region ->
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.serverRegionLabelRes(region)),
                            selected = state.serverRegion == region,
                            onClick = { onSelectServer(region) },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.creature_wb_dim_season),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.creature_wb_clock_follow_live),
                        selected = override.simulatedSeason == null,
                        onClick = { onUpdateOverride(override.copy(simulatedSeason = null)) },
                    )
                    CreatureSeason.entries.forEach { season ->
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
                            selected = override.simulatedSeason == season,
                            onClick = { onUpdateOverride(override.copy(simulatedSeason = season)) },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.creature_wb_dim_time),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.creature_wb_clock_follow_live),
                        selected = override.simulatedTimeOfDay == null && override.simulatedMinuteOfDay == null,
                        onClick = {
                            onUpdateOverride(override.copy(simulatedTimeOfDay = null, simulatedMinuteOfDay = null))
                        },
                    )
                    CreatureTimeOfDay.entries.forEach { tod ->
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(tod)),
                            selected = override.simulatedTimeOfDay == tod,
                            onClick = {
                                onUpdateOverride(override.copy(simulatedTimeOfDay = tod, simulatedMinuteOfDay = null))
                            },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.creature_wb_dim_weather),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.creature_wb_weather_any),
                        selected = override.simulatedWeather == null,
                        onClick = { onUpdateOverride(override.copy(simulatedWeather = null)) },
                    )
                    CreatureWeather.entries.forEach { weather ->
                        MaaChoiceChip(
                            label = stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(weather)),
                            selected = override.simulatedWeather == weather,
                            onClick = { onUpdateOverride(override.copy(simulatedWeather = weather)) },
                        )
                    }
                }

                if (state.clock.weatherImpossibleInSeason) {
                    Text(
                        text = stringResource(R.string.creature_wb_clock_winter_rain_warning),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.error,
                    )
                }
            }

            HorizontalDivider()
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(bottom = MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(
                    onClick = onResetSimulation,
                    enabled = override.isSimulating,
                ) {
                    Text(stringResource(R.string.creature_wb_clock_restore_live))
                }
                Spacer(Modifier.weight(1f))
                MaaButton(
                    onClick = onDismiss,
                    contentPadding = PaddingValues(horizontal = 20.dp, vertical = 8.dp),
                ) {
                    Text(stringResource(R.string.creature_wb_done))
                }
            }
        }
    }
}

/** 多位友邻送礼反查弹窗：支持「任一 / 同时」、同一人正选多反应命中一种即可、反选始终生效 (#1897)。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborGiftFilterSheet(
    state: CreatureWorkbenchUiState,
    onCombinatorChange: (MultiNeighborCombinator) -> Unit,
    onToggleReaction: (neighborId: String, reaction: GiftReaction, exclude: Boolean) -> Unit,
    onClear: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val giftFilter = state.filters.neighborGiftFilter
    val neighbors = remember(state.neighborCatalog, state.index) {
        state.neighborCatalog?.neighbors.orEmpty().sortedByDescending { n ->
            state.index.creatureGiftMatchCountsByNeighbor[n.id] ?: 0
        }
    }
    val usesWikiBeetles = remember(giftFilter, state.index) {
        giftFilter.activeCriteria.any { it.neighborId in state.index.wikiBeetleNeighbors }
    }

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.creature_wb_neighbor_sheet_title),
                onClose = onDismiss,
            )
            Text(
                text = stringResource(R.string.creature_wb_neighbor_sheet_hint),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.creature_wb_neighbor_combinator_any),
                    selected = giftFilter.combinator == MultiNeighborCombinator.ANY,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ANY) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.creature_wb_neighbor_combinator_all),
                    selected = giftFilter.combinator == MultiNeighborCombinator.ALL,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ALL) },
                )
            }
            if (usesWikiBeetles) {
                Text(
                    text = stringResource(R.string.creature_wb_neighbor_beetles_note),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            HorizontalDivider()

            LazyColumn(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                items(
                    items = neighbors,
                    key = { it.id },
                ) { neighbor ->
                    val criterion = giftFilter.criterionOf(neighbor.id)
                    val matchCount = state.index.creatureGiftMatchCountsByNeighbor[neighbor.id] ?: 0
                    val neighborName = neighbor.names.resolve(state.languageTag)
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(10.dp),
                        color = scheme.surfaceContainerLowest,
                        border = BorderStroke(
                            MaaDesignTokens.Separator.thickness,
                            if (criterion?.isActive == true) scheme.primary.copy(alpha = 0.55f) else scheme.outlineVariant,
                        ),
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(10.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = neighborName,
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                Text(
                                    text = stringResource(R.string.creature_wb_option_count_fmt, matchCount),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                GiftReaction.entries.forEach { reaction ->
                                    val inc = criterion?.includeReactions?.contains(reaction) == true
                                    val exc = criterion?.excludeReactions?.contains(reaction) == true
                                    val reactionLabel = stringResource(CreatureDisplayFormatter.giftReactionLabelRes(reaction))
                                    MaaChoiceChip(
                                        label = reactionLabel,
                                        selected = inc,
                                        onClick = { onToggleReaction(neighbor.id, reaction, false) },
                                    )
                                    Surface(
                                        modifier = Modifier.maaClickable(shape = RoundedCornerShape(999.dp)) {
                                            onToggleReaction(neighbor.id, reaction, true)
                                        },
                                        shape = RoundedCornerShape(999.dp),
                                        color = if (exc) scheme.errorContainer else scheme.surfaceVariant.copy(alpha = 0.5f),
                                        border = BorderStroke(
                                            MaaDesignTokens.Separator.thickness,
                                            if (exc) scheme.error else scheme.outlineVariant,
                                        ),
                                    ) {
                                        Row(
                                            modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp),
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(3.dp),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Outlined.Block,
                                                contentDescription = null,
                                                tint = if (exc) scheme.error else scheme.onSurfaceVariant,
                                                modifier = Modifier.size(12.dp),
                                            )
                                            Text(
                                                text = stringResource(
                                                    R.string.creature_wb_exclude_prefix_fmt,
                                                    reactionLabel,
                                                ),
                                                style = MaterialTheme.typography.labelSmall,
                                                color = if (exc) scheme.onErrorContainer else scheme.onSurfaceVariant,
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            HorizontalDivider()
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(bottom = MaaDesignTokens.Spacing.sm),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(
                    onClick = onClear,
                    enabled = giftFilter.isActive,
                ) {
                    Text(stringResource(R.string.creature_wb_multi_clear_group))
                }
                Spacer(Modifier.weight(1f))
                MaaButton(
                    onClick = onDismiss,
                    contentPadding = PaddingValues(horizontal = 20.dp, vertical = 8.dp),
                ) {
                    Text(stringResource(R.string.creature_wb_done))
                }
            }
        }
    }
}

/** 生物详情底栏弹窗：全中文/本地化出没条件、特别提示、所属套组进度、友邻送礼反应与星屿直达。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CreatureDetailSheet(
    spec: HarvestSpeciesSpec,
    state: CreatureWorkbenchUiState,
    onToggleCollected: () -> Unit,
    onToggleTarget: () -> Unit,
    onPlanForCreature: () -> Unit,
    onOpenCreature: (String) -> Unit,
    onJumpToStarsea: ((isletId: String, highlightCreatureId: String?) -> Unit)?,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val collected = spec.id in state.collectedIds
    val targeted = spec.id in state.targetIds
    val rarity = remember(spec.rarity) { FishRarity.fromWire(spec.rarity) }
    val tone = creatureRarityTone(rarity, palette)
    val displayName = CreatureDisplayFormatter.formatSpeciesName(spec, state.languageTag)
    val sizeText = CreatureDisplayFormatter.formatSizeRange(spec.sizeMinCm, spec.sizeMaxCm)
    val description = remember(spec.id, state.languageTag) { spec.localizedDescription(state.languageTag) }
    val setSpec = state.catalog.setsById[spec.set]
    val setMembers = remember(spec.set, state.catalog) {
        if (spec.set.isBlank()) emptyList()
        else state.catalog.species.filter { it.set == spec.set }.sortedBy { it.slotIndex }
    }
    val islets = state.index.isletsFor(spec.id)
    val neighborReactions = state.index.giftReactionsByCreatureAndNeighbor[spec.id].orEmpty()

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(title = displayName, onClose = onDismiss)

            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    CreatureCollectibleIconButton(
                        itemName = spec.name,
                        displayName = displayName,
                        collected = collected,
                        tone = tone,
                        size = 64.dp,
                        onToggle = onToggleCollected,
                    )
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            MaaToneBadge(
                                text = stringResource(CreatureDisplayFormatter.kindLabelRes(spec.harvestKind)),
                                tone = palette.info,
                            )
                            MaaToneBadge(
                                text = stringResource(CreatureDisplayFormatter.rarityLabelRes(rarity)),
                                tone = tone,
                            )
                            Text(
                                text = CreatureDisplayFormatter.formatRankStars(spec.rank),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.Bold,
                                color = palette.warning.content,
                                modifier = Modifier.align(Alignment.CenterVertically),
                            )
                        }
                        val metaLine = buildList {
                            if (sizeText != null) add(sizeText)
                            if (spec.price != null) {
                                add(stringResource(R.string.creature_wb_coins_fmt, spec.price))
                            }
                        }.joinToString(" · ")
                        if (metaLine.isNotEmpty()) {
                            Text(
                                text = metaLine,
                                style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }

                if (description.isNotBlank()) {
                    Text(
                        text = description,
                        style = MaterialTheme.typography.bodyMedium,
                        color = scheme.onSurfaceVariant,
                    )
                }

                if (spec.highlights.isNotEmpty()) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        val errorTone = MaaTone(scheme.error, scheme.errorContainer)
                        spec.highlights.forEach { raw ->
                            MaaToneBadge(
                                text = CreatureDisplayFormatter.formatHighlight(raw).asString(),
                                tone = errorTone,
                            )
                        }
                    }
                }

                // 操作行
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = onToggleCollected,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(
                            text = stringResource(
                                if (collected) R.string.creature_wb_action_uncollect
                                else R.string.creature_wb_action_collect,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                    MaaOutlinedButton(
                        onClick = onToggleTarget,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Outlined.TrackChanges, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.size(4.dp))
                        Text(
                            text = stringResource(
                                if (targeted) R.string.creature_wb_remove_target else R.string.creature_wb_add_target,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                    MaaButton(
                        onClick = onPlanForCreature,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.creature_wb_plan_for_creature),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }

                // 全中文/本地化出没条件卡片（彻底消除英文硬编码）
                MaaCard(title = stringResource(R.string.creature_wb_detail_conditions_title)) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        ConditionMetricTile(
                            label = stringResource(R.string.creature_wb_detail_area),
                            value = CreatureDisplayFormatter.formatWhere(spec.where).asString(),
                            limited = false,
                        )
                        ConditionMetricTile(
                            label = stringResource(R.string.creature_wb_filter_habitat),
                            value = CreatureDisplayFormatter.formatHabitat(spec.habitat).asString(),
                            limited = false,
                        )
                        ConditionMetricTile(
                            label = stringResource(R.string.creature_wb_dim_season),
                            value = CreatureDisplayFormatter.formatSeasons(spec.seasons).asString(),
                            limited = spec.seasons.isNotEmpty(),
                        )
                        ConditionMetricTile(
                            label = stringResource(R.string.creature_wb_dim_time),
                            value = CreatureDisplayFormatter.formatTime(spec.time).asString(),
                            limited = spec.time.trim().lowercase(Locale.ROOT) != "all",
                        )
                        ConditionMetricTile(
                            label = stringResource(R.string.creature_wb_dim_weather),
                            value = CreatureDisplayFormatter.formatWeather(spec.weather).asString(),
                            limited = spec.weather.trim().lowercase(Locale.ROOT) != "all",
                        )
                    }
                    if (spec.sources.isNotEmpty()) {
                        val sourcesText = remember(spec.sources) {
                            uiTextJoin(
                                *spec.sources.map(CreatureDisplayFormatter::formatSource).toTypedArray(),
                                separator = " · ",
                            )
                        }.asString()
                        Text(
                            text = stringResource(R.string.creature_wb_detail_sources_fmt, sourcesText),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }

                // 所属套组与同套成员跳转
                if (setSpec != null && setMembers.isNotEmpty()) {
                    val collectedInSet = setMembers.count { it.id in state.collectedIds }
                    val setName = CreatureDisplayFormatter.formatSetName(setSpec, state.languageTag)
                    MaaCard(
                        title = "${stringResource(R.string.creature_wb_detail_set_title)} · $setName ($collectedInSet/${setMembers.size})",
                    ) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            setMembers.forEach { member ->
                                val memberName = CreatureDisplayFormatter.formatSpeciesName(member, state.languageTag)
                                val memberCollected = member.id in state.collectedIds
                                MaaChoiceChip(
                                    label = if (memberCollected) "$memberName ✓" else memberName,
                                    selected = member.id == spec.id,
                                    onClick = { onOpenCreature(member.id) },
                                )
                            }
                        }
                    }
                }

                // 关联星屿跳转
                if (islets.isNotEmpty()) {
                    MaaCard(title = stringResource(R.string.creature_wb_detail_starsea_title)) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            islets.forEach { islet ->
                                MaaOutlinedButton(
                                    onClick = {
                                        onDismiss()
                                        onJumpToStarsea?.invoke(islet.id, spec.id)
                                    },
                                    enabled = onJumpToStarsea != null,
                                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 5.dp),
                                ) {
                                    Icon(Icons.Outlined.Explore, contentDescription = null, modifier = Modifier.size(14.dp))
                                    Spacer(Modifier.size(4.dp))
                                    Text(
                                        text = islet.displayName(state.languageTag),
                                        style = MaterialTheme.typography.labelMedium,
                                    )
                                }
                            }
                        }
                    }
                }

                // 友邻送礼反应
                if (neighborReactions.isNotEmpty()) {
                    MaaCard(title = stringResource(R.string.creature_wb_detail_neighbor_gifts_title)) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            neighborReactions.forEach { (neighborId, reactions) ->
                                val neighborName = state.neighborCatalog?.neighbor(neighborId)
                                    ?.names?.resolve(state.languageTag)
                                    ?: neighborId
                                reactions.forEach { reaction ->
                                    val reactionText = stringResource(CreatureDisplayFormatter.giftReactionLabelRes(reaction))
                                    val badgeTone = when (reaction) {
                                        GiftReaction.LOVE -> palette.success
                                        GiftReaction.LIKE -> palette.info
                                        GiftReaction.DISLIKE -> MaaTone(scheme.error, scheme.errorContainer)
                                    }
                                    MaaToneBadge(text = "$neighborName · $reactionText", tone = badgeTone)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun ConditionMetricTile(
    label: String,
    value: String,
    limited: Boolean,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = if (limited) scheme.primaryContainer.copy(alpha = 0.55f) else scheme.surfaceContainerLowest,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            if (limited) scheme.primary.copy(alpha = 0.5f) else scheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = value,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.SemiBold,
                color = if (limited) scheme.onPrimaryContainer else scheme.onSurface,
            )
        }
    }
}

@Composable
private fun buildActiveFilterChips(state: CreatureWorkbenchUiState): List<HandbookActiveFilterChip> {
    val context = LocalContext.current
    val filters = state.filters
    val chips = ArrayList<HandbookActiveFilterChip>()

    if (filters.query.isNotBlank()) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "query",
                itemKey = filters.query,
                label = stringResource(R.string.creature_wb_chip_query_fmt, filters.query.trim()),
            ),
        )
    }
    if (filters.area != CreatureAreaFilter.ALL) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "area",
                itemKey = filters.area.wire,
                label = stringResource(CreatureDisplayFormatter.areaFilterLabelRes(filters.area)),
            ),
        )
    }
    if (filters.starseaScope != CreatureStarseaScope.ANY) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "starseaScope",
                itemKey = filters.starseaScope.wire,
                label = stringResource(CreatureDisplayFormatter.starseaScopeLabelRes(filters.starseaScope)),
            ),
        )
    }
    if (!filters.starseaIsletId.isNullOrBlank()) {
        val isletName = state.starseaCatalog?.isletById?.get(filters.starseaIsletId)?.displayName(state.languageTag)
            ?: filters.starseaIsletId
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "starseaIslet",
                itemKey = filters.starseaIsletId,
                label = isletName,
            ),
        )
    }
    if (filters.collectionFilter != AlbumCollectionFilter.ALL) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "collection",
                itemKey = filters.collectionFilter.name,
                label = stringResource(CreatureDisplayFormatter.collectionFilterLabelRes(filters.collectionFilter)),
            ),
        )
    }
    if (!filters.currentSeasonScope) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "seasonScope",
                itemKey = "all",
                label = stringResource(R.string.creature_wb_scope_all_seasons),
            ),
        )
    }
    if (filters.availableNowOnly) {
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "availableNow",
                itemKey = "now",
                label = stringResource(R.string.creature_wb_catchable_now),
            ),
        )
    }
    filters.kinds.forEach { kind ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "kindInc",
                itemKey = kind.wire,
                label = stringResource(CreatureDisplayFormatter.kindLabelRes(kind)),
            ),
        )
    }
    filters.excludedKinds.forEach { kind ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "kindExc",
                itemKey = kind.wire,
                label = stringResource(CreatureDisplayFormatter.kindLabelRes(kind)),
                excluded = true,
            ),
        )
    }
    filters.habitats.forEach { hab ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "habInc",
                itemKey = hab,
                label = CreatureDisplayFormatter.formatHabitat(hab).asString(),
            ),
        )
    }
    filters.excludedHabitats.forEach { hab ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "habExc",
                itemKey = hab,
                label = CreatureDisplayFormatter.formatHabitat(hab).asString(),
                excluded = true,
            ),
        )
    }
    filters.rarities.forEach { rarity ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "rarInc",
                itemKey = rarity.wire,
                label = stringResource(CreatureDisplayFormatter.rarityLabelRes(rarity)),
            ),
        )
    }
    filters.excludedRarities.forEach { rarity ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "rarExc",
                itemKey = rarity.wire,
                label = stringResource(CreatureDisplayFormatter.rarityLabelRes(rarity)),
                excluded = true,
            ),
        )
    }
    filters.ranks.sorted().forEach { rank ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "rank",
                itemKey = rank.toString(),
                label = CreatureDisplayFormatter.formatRankStars(rank),
            ),
        )
    }
    filters.season?.let { season ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "season",
                itemKey = season.wire,
                label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
            ),
        )
    }
    filters.time?.let { time ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "time",
                itemKey = time.wire,
                label = stringResource(
                    CreatureDisplayFormatter.timeWithModeLabelRes(time, filters.effectiveTimeMatchMode),
                ),
            ),
        )
    }
    filters.weather?.let { weather ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "weather",
                itemKey = weather.wire,
                label = stringResource(
                    CreatureDisplayFormatter.weatherWithModeLabelRes(weather, filters.effectiveWeatherMatchMode),
                ),
            ),
        )
    }
    filters.exclusions.seasons.forEach { season ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "exclSeason",
                itemKey = season.wire,
                label = stringResource(CreatureDisplayFormatter.seasonLabelRes(season)),
                excluded = true,
            ),
        )
    }
    filters.exclusions.times.forEach { time ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "exclTime",
                itemKey = time.wire,
                label = stringResource(CreatureDisplayFormatter.timeOfDayLabelRes(time)),
                excluded = true,
            ),
        )
    }
    filters.exclusions.weathers.forEach { weather ->
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "exclWeather",
                itemKey = weather.wire,
                label = stringResource(CreatureDisplayFormatter.weatherEnumLabelRes(weather)),
                excluded = true,
            ),
        )
    }
    filters.neighborGiftFilter.activeCriteria.forEach { criterion ->
        val neighborName = state.neighborCatalog?.neighbor(criterion.neighborId)
            ?.names?.resolve(state.languageTag)
            ?: criterion.neighborId
        val hasExcludeOnly = criterion.includeReactions.isEmpty() && criterion.excludeReactions.isNotEmpty()
        val parts = buildList {
            criterion.includeReactions.forEach { r ->
                add(context.getString(CreatureDisplayFormatter.giftReactionLabelRes(r)))
            }
            criterion.excludeReactions.forEach { r ->
                add(
                    context.getString(
                        R.string.creature_wb_exclude_prefix_fmt,
                        context.getString(CreatureDisplayFormatter.giftReactionLabelRes(r)),
                    ),
                )
            }
        }.joinToString("/")
        chips.add(
            HandbookActiveFilterChip(
                groupKey = "neighborGift",
                itemKey = criterion.neighborId,
                label = "$neighborName: $parts",
                excluded = hasExcludeOnly,
            ),
        )
    }
    return chips
}

private fun removeActiveFilterChip(
    chip: HandbookActiveFilterChip,
    vm: CreatureWorkbenchViewModel,
    state: CreatureWorkbenchUiState,
) {
    val f = state.filters
    when (chip.groupKey) {
        "query" -> vm.updateSearchQuery("")
        "area" -> vm.selectArea(CreatureAreaFilter.ALL)
        "starseaScope" -> vm.selectStarseaScope(CreatureStarseaScope.ANY)
        "starseaIslet" -> vm.selectStarseaIslet(null)
        "collection" -> vm.selectCollectionFilter(AlbumCollectionFilter.ALL)
        "seasonScope" -> vm.toggleCurrentSeasonScope()
        "availableNow" -> vm.toggleAvailableNowOnly()
        "kindInc" -> HarvestKind.fromWire(chip.itemKey)?.let { kind ->
            vm.updateKindSelection(HandbookMultiSelection(f.kinds - kind, f.excludedKinds))
        }
        "kindExc" -> HarvestKind.fromWire(chip.itemKey)?.let { kind ->
            vm.updateKindSelection(HandbookMultiSelection(f.kinds, f.excludedKinds - kind))
        }
        "habInc" -> vm.updateHabitatSelection(HandbookMultiSelection(f.habitats - chip.itemKey, f.excludedHabitats))
        "habExc" -> vm.updateHabitatSelection(HandbookMultiSelection(f.habitats, f.excludedHabitats - chip.itemKey))
        "rarInc" -> {
            val rarity = FishRarity.fromWire(chip.itemKey)
            vm.updateRaritySelection(HandbookMultiSelection(f.rarities - rarity, f.excludedRarities))
        }
        "rarExc" -> {
            val rarity = FishRarity.fromWire(chip.itemKey)
            vm.updateRaritySelection(HandbookMultiSelection(f.rarities, f.excludedRarities - rarity))
        }
        "rank" -> chip.itemKey.toIntOrNull()?.let(vm::toggleRankFilter)
        "season" -> vm.selectSeasonFilter(null)
        "time" -> vm.selectTimeFilter(null)
        "weather" -> vm.selectWeatherFilter(null)
        "exclSeason" -> CreatureSeason.fromWire(chip.itemKey)?.let(vm::toggleBrowseExcludeSeason)
        "exclTime" -> CreatureTimeOfDay.fromWire(chip.itemKey)?.let(vm::toggleBrowseExcludeTime)
        "exclWeather" -> CreatureWeather.fromWire(chip.itemKey)?.let(vm::toggleBrowseExcludeWeather)
        "neighborGift" -> vm.removeNeighborGiftFilter(chip.itemKey)
    }
}

private fun creatureRarityTone(rarity: FishRarity, palette: com.aliothmoon.maafw.theme.MaaPalette): MaaTone = when (rarity) {
    FishRarity.GOLD -> palette.warning
    FishRarity.PURPLE -> palette.violet
    FishRarity.NORMAL -> palette.info
    FishRarity.UNKNOWN -> palette.neutral
}

@Composable
private fun rememberCreatureLanguageTag(): String {
    val locales = LocalConfiguration.current.locales
    val locale = if (!locales.isEmpty) locales[0] ?: Locale.getDefault() else Locale.getDefault()
    return remember(locale) {
        when {
            locale.language.equals("en", ignoreCase = true) -> "en"
            locale.country.equals("TW", ignoreCase = true) ||
                locale.country.equals("HK", ignoreCase = true) ||
                locale.script.equals("Hant", ignoreCase = true) -> "zh-TW"
            else -> "zh-CN"
        }
    }
}
