package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.SizeTransform
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import com.aliothmoon.maafw.MaaDispatchers
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.FishLocationFilterState
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSessionRecord
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.RadiantPolicy
import com.aliothmoon.maafw.stats.RadiantSplitFilter
import com.aliothmoon.maafw.stats.SoupProficiencyTier
import com.aliothmoon.maafw.stats.SoupScope
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.stats.charts.FishPriceDetailDialogHost
import com.aliothmoon.maafw.ui.stats.charts.FishingTrendCurvesCard
import com.aliothmoon.maafw.ui.stats.charts.PeriodComparisonCard
import com.aliothmoon.maafw.ui.stats.charts.RadiantSplitGroupMode
import com.aliothmoon.maafw.ui.stats.charts.RadiantSplitGroupedChartCard
import com.aliothmoon.maafw.ui.stats.charts.TrendCurveKind
import com.aliothmoon.maafw.ui.stats.charts.TrendRangeScope
import com.aliothmoon.maafw.ui.stats.charts.rememberFishingTrendChartState

/**
 * 鱼获统计与效率报表二级页面
 *
 * 实时订阅 [FishingStatsBus.state]，所有卡片与控件复用 [MaaCard] / [MaaTheme] / [MaterialTheme.colorScheme]
 * 以兼容全应用 5 套主题风格、浅/深色、OLED 纯黑及自定义壁纸玻璃态。
 */
@Composable
fun FishingStatsScreen(
    onBack: () -> Unit,
    onOpenLocalGallery: (() -> Unit)? = null,
    onJumpTarget: ((String) -> Unit)? = null,
    onScanNeighborPreferences: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    val rawSnapshot by FishingStatsBus.state.collectAsStateWithLifecycle()
    val harvestSnapshot by HarvestStatsBus.state.collectAsStateWithLifecycle()
    val accountRegistry by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val albumSnapshot by AlbumProgressBus.state.collectAsStateWithLifecycle()
    val pickupSnapshot by com.aliothmoon.maafw.stats.PickupStatsBus.state.collectAsStateWithLifecycle()
    val todoSnapshot by com.aliothmoon.maafw.stats.DailyTodoBus.state.collectAsStateWithLifecycle()
    val neighborsSnapshot by com.aliothmoon.maafw.stats.NeighborHandbookBus.state.collectAsStateWithLifecycle()
    val neighborReportSnapshot by com.aliothmoon.maafw.stats.NeighborReportBus.state.collectAsStateWithLifecycle()
    val todayKey = remember(rawSnapshot.updatedAtMs) { serverGameDayKey(System.currentTimeMillis()) }
    val currentYm = remember(todayKey) { parseYearMonthSafe(todayKey.take(7)) }

    var activeTabName by rememberSaveable { mutableStateOf(StatsSectionTab.FISHING.name) }
    var pickupDailyOnly by rememberSaveable { mutableStateOf(true) }
    var pickupSourceFilterName by rememberSaveable { mutableStateOf<String?>(null) }
    var pickupSortModeName by rememberSaveable { mutableStateOf(com.aliothmoon.maafw.stats.PickupSortMode.COUNT_DESC.name) }
    var neighborFilterName by rememberSaveable { mutableStateOf(com.aliothmoon.maafw.stats.NeighborFilter.ALL.name) }
    var todoDraftTitle by rememberSaveable { mutableStateOf("") }
    var showClearPickupDialog by remember { mutableStateOf(false) }
    var todoNowMs by remember { mutableLongStateOf(System.currentTimeMillis()) }
    var harvestScopeName by rememberSaveable { mutableStateOf(HarvestViewScope.TODAY.name) }
    var shoreScopeName by rememberSaveable { mutableStateOf(HarvestViewScope.ALL.name) }
    var selectedShoreSessionId by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedShoreNavMode by rememberSaveable { mutableStateOf<String?>(null) }
    var shoreSpeciesTabName by rememberSaveable { mutableStateOf(ShoreSpeciesFilterTab.ALL.name) }
    var shoreSpeciesExpanded by rememberSaveable { mutableStateOf(false) }
    var shoreSessionsExpanded by rememberSaveable { mutableStateOf(false) }
    var pendingDeleteShoreSession by remember { mutableStateOf<HarvestSessionRecord?>(null) }
    var harvestRadiantFilterName by rememberSaveable { mutableStateOf(RadiantSplitFilter.ALL.name) }
    var radiantSplitGroupModeName by rememberSaveable { mutableStateOf(RadiantSplitGroupMode.BY_DAY.name) }
    var albumKindFilterName by rememberSaveable { mutableStateOf<String?>(null) }
    var albumCollectionFilterName by rememberSaveable { mutableStateOf(AlbumCollectionFilter.ALL.name) }
    var albumQuery by rememberSaveable { mutableStateOf("") }
    var inspectingAlbumSlot by remember { mutableStateOf<AlbumHandbookSlot?>(null) }
    val activeTab = remember(activeTabName) {
        runCatching { StatsSectionTab.valueOf(activeTabName) }.getOrDefault(StatsSectionTab.FISHING)
    }
    val harvestScope = remember(harvestScopeName) {
        runCatching { HarvestViewScope.valueOf(harvestScopeName) }.getOrDefault(HarvestViewScope.TODAY)
    }
    val shoreScope = remember(shoreScopeName) {
        runCatching { HarvestViewScope.valueOf(shoreScopeName) }.getOrDefault(HarvestViewScope.ALL)
    }
    val shoreSpeciesTab = remember(shoreSpeciesTabName) {
        runCatching { ShoreSpeciesFilterTab.valueOf(shoreSpeciesTabName) }.getOrDefault(ShoreSpeciesFilterTab.ALL)
    }
    val harvestRadiantFilter = remember(harvestRadiantFilterName) {
        runCatching { RadiantSplitFilter.valueOf(harvestRadiantFilterName) }.getOrDefault(RadiantSplitFilter.ALL)
    }
    val radiantSplitGroupMode = remember(radiantSplitGroupModeName) {
        runCatching { RadiantSplitGroupMode.valueOf(radiantSplitGroupModeName) }.getOrDefault(RadiantSplitGroupMode.BY_DAY)
    }
    val albumKindFilter = remember(albumKindFilterName) {
        albumKindFilterName?.let { runCatching { HarvestKind.valueOf(it) }.getOrNull() }
    }
    val albumCollectionFilter = remember(albumCollectionFilterName) {
        runCatching { AlbumCollectionFilter.valueOf(albumCollectionFilterName) }.getOrDefault(AlbumCollectionFilter.ALL)
    }
    val albumGroups = remember(
        albumSnapshot.collectedIds,
        albumSnapshot.radiantSpeciesIds,
        albumKindFilter,
        albumCollectionFilter,
        albumQuery,
    ) {
        AlbumProgressStore.buildHandbookGroups(
            catalog = AlbumProgressBus.catalog(),
            collectedIds = albumSnapshot.collectedIds,
            kindFilter = albumKindFilter,
            collectionFilter = albumCollectionFilter,
            query = albumQuery,
            radiantIds = albumSnapshot.radiantSpeciesIds,
        )
    }

    var rangeName by rememberSaveable { mutableStateOf(StatsRange.ALL.name) }
    var selectedMonthStr by rememberSaveable { mutableStateOf(currentYm.toString()) }
    var selectedDayKey by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedSessionId by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedModeName by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedSpecies by rememberSaveable { mutableStateOf<String?>(null) }
    var fishLocationFilter by remember { mutableStateOf(FishLocationFilterState.DEFAULT) }
    var inspectedFishName by remember { mutableStateOf<String?>(null) }
    var inspectedHarvestSpeciesName by remember { mutableStateOf<String?>(null) }
    var trendMetricName by rememberSaveable { mutableStateOf(TrendMetric.CATCHES.name) }
    var curveKindName by rememberSaveable { mutableStateOf(TrendCurveKind.CATCHES.name) }
    var speciesTabName by rememberSaveable { mutableStateOf(SpeciesFilterTab.ALL.name) }
    var speciesExpanded by rememberSaveable { mutableStateOf(false) }
    var sessionsExpanded by rememberSaveable { mutableStateOf(false) }
    var profitWeightPresetName by rememberSaveable { mutableStateOf(StarWeightPreset.DEFAULT.name) }
    var profitSoupTierName by rememberSaveable { mutableStateOf(SoupProficiencyTier.PROFICIENT.name) }
    var profitSoupScopeName by rememberSaveable { mutableStateOf(SoupScope.NORMAL_ONLY.name) }
    var profitRadiantPolicyName by rememberSaveable { mutableStateOf(RadiantPolicy.KEEP.name) }
    var profitOptionsExpanded by rememberSaveable { mutableStateOf(false) }

    // 资产 JSON 解析迁至 IO 协程，杜绝 Compose 主线程同步阻塞；已命中进程级缓存时首帧直出零闪烁
    val profitEstimator by produceState(
        initialValue = FishProfitEstimator.cachedOrEmpty(),
        key1 = context,
    ) {
        if (value.catalogSize == 0) {
            value = withContext(MaaDispatchers.IO) { FishProfitEstimator.fromAssets(context) }
        }
    }
    val profitWeightPreset = remember(profitWeightPresetName) {
        runCatching { StarWeightPreset.valueOf(profitWeightPresetName) }.getOrDefault(StarWeightPreset.DEFAULT)
    }
    val profitSoupTier = remember(profitSoupTierName) {
        runCatching { SoupProficiencyTier.valueOf(profitSoupTierName) }.getOrDefault(SoupProficiencyTier.PROFICIENT)
    }
    val profitSoupScope = remember(profitSoupScopeName) {
        runCatching { SoupScope.valueOf(profitSoupScopeName) }.getOrDefault(SoupScope.NORMAL_ONLY)
    }
    val profitRadiantPolicy = remember(profitRadiantPolicyName) {
        runCatching { RadiantPolicy.valueOf(profitRadiantPolicyName) }.getOrDefault(RadiantPolicy.KEEP)
    }
    val profitOptions = remember(profitWeightPreset, profitSoupTier, profitSoupScope, profitRadiantPolicy) {
        FishProfitOptions(
            starWeights = profitWeightPreset.weights,
            soupTier = profitSoupTier,
            soupScope = profitSoupScope,
            radiantPolicy = profitRadiantPolicy,
        )
    }

    var showClearAllDialog by remember { mutableStateOf(false) }
    var pendingDeleteDay by remember { mutableStateOf<String?>(null) }
    var pendingDeleteSession by remember { mutableStateOf<FishingSessionRecord?>(null) }

    val range = remember(rangeName) { runCatching { StatsRange.valueOf(rangeName) }.getOrDefault(StatsRange.ALL) }
    val selectedYm = remember(selectedMonthStr) { parseYearMonthSafe(selectedMonthStr) }
    val selectedMode = remember(selectedModeName) {
        selectedModeName?.let { runCatching { FishingMode.valueOf(it) }.getOrNull() }
    }
    val trendMetric = remember(trendMetricName) {
        runCatching { TrendMetric.valueOf(trendMetricName) }.getOrDefault(TrendMetric.CATCHES)
    }
    val curveKind = remember(curveKindName) {
        runCatching { TrendCurveKind.valueOf(curveKindName) }.getOrDefault(TrendCurveKind.CATCHES)
    }
    val speciesTab = remember(speciesTabName) {
        runCatching { SpeciesFilterTab.valueOf(speciesTabName) }.getOrDefault(SpeciesFilterTab.ALL)
    }

    val effectiveDayKey = remember(range, selectedDayKey, todayKey) {
        when (range) {
            StatsRange.TODAY -> todayKey
            StatsRange.DAY -> selectedDayKey ?: todayKey
            else -> selectedDayKey
        }
    }

    val latestDataYm = remember(rawSnapshot.days) {
        rawSnapshot.days.keys.maxOrNull()?.take(7)?.let(::parseYearMonthSafe) ?: currentYm
    }
    val maxNavYm = remember(currentYm, latestDataYm) { maxOf(currentYm, latestDataYm) }

    // 分次视图可选场次序列（按时间倒序，响应模式筛选）及当前聚焦场次
    val sessionCandidates = remember(rawSnapshot.allSessions, selectedMode) {
        if (selectedMode == null) {
            rawSnapshot.allSessions
        } else {
            rawSnapshot.allSessions.filter { it.fishingMode == selectedMode }
        }
    }
    val selectedSessionIndex = remember(sessionCandidates, selectedSessionId) {
        if (sessionCandidates.isEmpty()) {
            -1
        } else {
            val idx = selectedSessionId?.let { targetId ->
                sessionCandidates.indexOfFirst { it.sessionId == targetId }
            } ?: -1
            if (idx >= 0) idx else 0
        }
    }
    val selectedSession = remember(sessionCandidates, selectedSessionIndex) {
        sessionCandidates.getOrNull(selectedSessionIndex)
    }

    // 按当前日期/分次范围取基础场次集合，分别供全量过滤、模式对比与鱼种榜单重算
    val rangeBaseSessions = remember(rawSnapshot, range, selectedMonthStr, effectiveDayKey, todayKey, selectedSession) {
        when (range) {
            StatsRange.ALL -> rawSnapshot.allSessions
            StatsRange.MONTH -> rawSnapshot.sessionsInMonth(selectedMonthStr)
            StatsRange.TODAY -> rawSnapshot.days[todayKey]?.sessions.orEmpty()
            StatsRange.DAY -> rawSnapshot.days[effectiveDayKey ?: todayKey]?.sessions.orEmpty()
            StatsRange.SESSION -> listOfNotNull(selectedSession)
        }
    }

    val activeSnapshot = remember(rangeBaseSessions, range, selectedMode, selectedSpecies) {
        FishingStatsAggregator.aggregateSessions(
            sessions = rangeBaseSessions,
            speciesFilter = selectedSpecies,
            modeFilter = if (range == StatsRange.SESSION) null else selectedMode,
        )
    }
    val profitEstimate = remember(activeSnapshot, profitEstimator, profitOptions) {
        profitEstimator.estimateSnapshot(activeSnapshot, profitOptions)
    }
    val trendScope = when (range) {
        StatsRange.SESSION -> TrendRangeScope.SESSION
        StatsRange.TODAY, StatsRange.DAY -> TrendRangeScope.DAY
        StatsRange.MONTH -> TrendRangeScope.MONTH
        StatsRange.ALL -> TrendRangeScope.ALL
    }
    val (periodComparison, curvePoints) = rememberFishingTrendChartState(
        rawSnapshot = rawSnapshot,
        activeSnapshot = activeSnapshot,
        scope = trendScope,
        selectedMode = selectedMode,
        selectedSpecies = selectedSpecies,
        selectedSession = selectedSession,
        selectedSessionIndex = selectedSessionIndex,
        sessionCandidates = sessionCandidates,
        effectiveDayKey = effectiveDayKey,
        todayKey = todayKey,
        curveKind = curveKind,
        profitEstimator = profitEstimator,
        profitOptions = profitOptions,
    )
    val modeCompareSnapshot = remember(rangeBaseSessions, selectedSpecies) {
        FishingStatsAggregator.aggregateSessions(
            sessions = rangeBaseSessions,
            speciesFilter = selectedSpecies,
            modeFilter = null,
        )
    }
    val speciesRankSnapshot = remember(rangeBaseSessions, range, selectedMode) {
        FishingStatsAggregator.aggregateSessions(
            sessions = rangeBaseSessions,
            speciesFilter = null,
            modeFilter = if (range == StatsRange.SESSION) null else selectedMode,
        )
    }
    val monthSnapshot = remember(rawSnapshot, selectedMonthStr, selectedMode, selectedSpecies) {
        FishingStatsAggregator.aggregateSessions(
            sessions = rawSnapshot.sessionsInMonth(selectedMonthStr),
            speciesFilter = selectedSpecies,
            modeFilter = selectedMode,
        )
    }

    val selectDay: (String) -> Unit = { dayKey ->
        selectedDayKey = dayKey
        selectedMonthStr = dayKey.take(7)
        rangeName = StatsRange.DAY.name
    }
    val selectSession: (FishingSessionRecord) -> Unit = { session ->
        selectedSessionId = session.sessionId
        selectedDayKey = session.dayKey
        selectedMonthStr = session.dayKey.take(7)
        rangeName = StatsRange.SESSION.name
    }
    val toggleSpecies: (String) -> Unit = { name ->
        selectedSpecies = if (selectedSpecies == name) null else name
    }
    val resetFilters: () -> Unit = {
        rangeName = StatsRange.ALL.name
        selectedSessionId = null
        selectedModeName = null
        selectedSpecies = null
        fishLocationFilter = FishLocationFilterState.DEFAULT
        speciesTabName = SpeciesFilterTab.ALL.name
    }

    FishPriceDetailDialogHost(
        inspectedFishName = inspectedFishName,
        rawSnapshot = rawSnapshot,
        selectedSession = selectedSession,
        todayKey = todayKey,
        profitEstimator = profitEstimator,
        profitOptions = profitOptions,
        selectedSpecies = selectedSpecies,
        onToggleFilter = toggleSpecies,
        onDismiss = { inspectedFishName = null },
    )

    HarvestSpeciesDetailDialogHost(
        inspectedSpeciesName = inspectedHarvestSpeciesName,
        onDismiss = { inspectedHarvestSpeciesName = null },
    )

    LaunchedEffect(activeTab) {
        if (activeTab == StatsSectionTab.DAILY_TODO) {
            while (true) {
                todoNowMs = System.currentTimeMillis()
                com.aliothmoon.maafw.stats.DailyTodoBus.refreshClock()
                delay(30_000L)
            }
        }
    }

    FishingStatsConfirmDialogs(
        showClearPickupDialog = showClearPickupDialog,
        onDismissClearPickup = { showClearPickupDialog = false },
        onConfirmClearPickup = {
            showClearPickupDialog = false
            com.aliothmoon.maafw.stats.PickupStatsBus.clearAll()
        },
        showClearAllDialog = showClearAllDialog,
        onDismissClearAll = { showClearAllDialog = false },
        onConfirmClearAll = {
            showClearAllDialog = false
            if (FishingStatsBus.clearAll()) {
                resetFilters()
                selectedDayKey = null
                Toast.makeText(context, R.string.fishing_stats_cleared_all, Toast.LENGTH_SHORT).show()
            } else {
                Toast.makeText(context, R.string.fishing_stats_save_failed, Toast.LENGTH_SHORT).show()
            }
        },
        pendingDeleteDay = pendingDeleteDay,
        onDismissDeleteDay = { pendingDeleteDay = null },
        onConfirmDeleteDay = { targetDay ->
            pendingDeleteDay = null
            if (FishingStatsBus.deleteDay(targetDay)) {
                Toast.makeText(
                    context,
                    context.getString(R.string.fishing_stats_cleared_day, targetDay),
                    Toast.LENGTH_SHORT,
                ).show()
            } else {
                Toast.makeText(context, R.string.fishing_stats_save_failed, Toast.LENGTH_SHORT).show()
            }
        },
        pendingDeleteSession = pendingDeleteSession,
        onDismissDeleteSession = { pendingDeleteSession = null },
        onConfirmDeleteSession = { targetSession ->
            pendingDeleteSession = null
            if (FishingStatsBus.deleteSession(targetSession.sessionId)) {
                if (selectedSessionId == targetSession.sessionId) {
                    selectedSessionId = null
                }
                Toast.makeText(context, R.string.fishing_stats_cleared_session, Toast.LENGTH_SHORT).show()
            } else {
                Toast.makeText(context, R.string.fishing_stats_save_failed, Toast.LENGTH_SHORT).show()
            }
        },
    )

    ShoreDeleteSessionDialog(
        session = pendingDeleteShoreSession,
        onDismiss = { pendingDeleteShoreSession = null },
        onConfirm = { targetShore ->
            pendingDeleteShoreSession = null
            if (HarvestStatsBus.deleteSession(targetShore.sessionId)) {
                if (selectedShoreSessionId == targetShore.sessionId) {
                    selectedShoreSessionId = null
                }
                Toast.makeText(context, R.string.shore_stats_cleared_session, Toast.LENGTH_SHORT).show()
            } else {
                Toast.makeText(context, R.string.fishing_stats_save_failed, Toast.LENGTH_SHORT).show()
            }
        },
    )

    Scaffold(
        modifier = Modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            FishingStatsTopAppBar(
                hasActiveSession = rawSnapshot.activeSessionId != null,
                hasSessions = rawSnapshot.totalSessions > 0,
                onBack = onBack,
                onRefresh = {
                    FishingStatsBus.reload()
                    HarvestStatsBus.reload()
                    com.aliothmoon.maafw.stats.NeighborReportBus.reload()
                    Toast.makeText(context, R.string.fishing_stats_refreshed, Toast.LENGTH_SHORT).show()
                },
                onRequestClearAll = { showClearAllDialog = true },
                onOpenLocalGallery = onOpenLocalGallery,
            )
        },
    ) { padding ->
        val hasFilters = range != StatsRange.ALL || selectedMode != null || selectedSpecies != null
        val clearableDayKey = when {
            range == StatsRange.TODAY && todayKey in rawSnapshot.days -> todayKey
            range == StatsRange.DAY && effectiveDayKey != null && effectiveDayKey in rawSnapshot.days -> effectiveDayKey
            else -> null
        }

        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
        ) {
            // 0. 多账号切换栏（关闭多账号时自动隐藏）与一级统计视图 Tab（钓鱼 / 赶海 / 捕虫 / 图鉴）
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(
                        start = MaaTheme.style.layout.pageHorizontalPadding,
                        end = MaaTheme.style.layout.pageHorizontalPadding,
                        top = MaaDesignTokens.Spacing.xs,
                        bottom = MaaDesignTokens.Spacing.xs,
                    ),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                AccountSwitcherBar()
                AnimatedStatsSectionTabBar(
                    activeTab = activeTab,
                    onSelectTab = { activeTabName = it.name },
                )
            }

            AnimatedContent(
                targetState = activeTab,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                transitionSpec = {
                    val forward = targetState.ordinal > initialState.ordinal
                    val offsetFraction = 0.08f
                    val enter = slideInHorizontally(
                        animationSpec = tween(durationMillis = 220, easing = FastOutSlowInEasing),
                        initialOffsetX = { width ->
                            val shift = (width * offsetFraction).toInt()
                            if (forward) shift else -shift
                        },
                    ) + fadeIn(animationSpec = tween(durationMillis = 190, easing = FastOutSlowInEasing))
                    val exit = slideOutHorizontally(
                        animationSpec = tween(durationMillis = 180, easing = FastOutSlowInEasing),
                        targetOffsetX = { width ->
                            val shift = (width * offsetFraction).toInt()
                            if (forward) -shift else shift
                        },
                    ) + fadeOut(animationSpec = tween(durationMillis = 140, easing = FastOutSlowInEasing))
                    enter togetherWith exit using SizeTransform(clip = false)
                },
                label = "stats_section_tab_content",
            ) { currentTab ->
                LazyColumn(
                    modifier = Modifier.fillMaxSize(),
                    contentPadding = PaddingValues(
                        start = MaaTheme.style.layout.pageHorizontalPadding,
                        end = MaaTheme.style.layout.pageHorizontalPadding,
                        top = MaaDesignTokens.Spacing.xs,
                        bottom = MaaDesignTokens.Spacing.xxl,
                    ),
                    verticalArrangement = Arrangement.spacedBy(MaaTheme.style.sectionSpacing),
                ) {
                    if (currentTab == StatsSectionTab.SHORE) {
                        val shoreCandidates = harvestSnapshot.sessions.filter { rec ->
                            rec.harvestKind == HarvestKind.SHORE &&
                                (selectedShoreNavMode == null || rec.navMode.equals(selectedShoreNavMode, ignoreCase = true))
                        }
                        val shoreCurIdx = if (selectedShoreSessionId != null) {
                            shoreCandidates.indexOfFirst { it.sessionId == selectedShoreSessionId }.takeIf { it >= 0 } ?: 0
                        } else {
                            0
                        }
                        shoreStatsSection(
                            scope = shoreScope,
                            todayKey = todayKey,
                            snapshot = harvestSnapshot,
                            selectedSessionId = selectedShoreSessionId,
                            selectedNavMode = selectedShoreNavMode,
                            speciesTab = shoreSpeciesTab,
                            speciesExpanded = shoreSpeciesExpanded,
                            sessionsExpanded = shoreSessionsExpanded,
                            onSelectScope = { target ->
                                shoreScopeName = target.name
                                if (target == HarvestViewScope.SESSION && selectedShoreSessionId == null) {
                                    selectedShoreSessionId = shoreCandidates.firstOrNull()?.sessionId
                                }
                            },
                            onSelectNavMode = { mode ->
                                selectedShoreNavMode = mode
                                selectedShoreSessionId = null
                            },
                            onSelectSession = { rec ->
                                selectedShoreSessionId = rec.sessionId
                                shoreScopeName = HarvestViewScope.SESSION.name
                            },
                            onShiftSession = { delta ->
                                if (shoreCandidates.isNotEmpty()) {
                                    val nextIdx = (shoreCurIdx - delta).coerceIn(0, shoreCandidates.lastIndex)
                                    selectedShoreSessionId = shoreCandidates.getOrNull(nextIdx)?.sessionId
                                }
                            },
                            onRequestDeleteSession = { pendingDeleteShoreSession = it },
                            onSelectSpeciesTab = { shoreSpeciesTabName = it.name },
                            onToggleSpeciesExpanded = { shoreSpeciesExpanded = !shoreSpeciesExpanded },
                            onToggleSessionsExpanded = { shoreSessionsExpanded = !shoreSessionsExpanded },
                            onInspectSpecies = { inspectedHarvestSpeciesName = it },
                        )
                        return@LazyColumn
                    }
                    if (currentTab == StatsSectionTab.INSECT) {
                        harvestStatsSection(
                            kind = HarvestKind.INSECT,
                            scope = harvestScope,
                            todayKey = todayKey,
                            snapshot = harvestSnapshot,
                            onSelectScope = { harvestScopeName = it.name },
                            onInspectSpecies = { inspectedHarvestSpeciesName = it },
                            radiantFilter = harvestRadiantFilter,
                            onSelectRadiantFilter = { harvestRadiantFilterName = it.name },
                        )
                        return@LazyColumn
                    }
                    if (currentTab == StatsSectionTab.PICKUP) {
                        val srcFilter = pickupSourceFilterName?.let {
                            runCatching { com.aliothmoon.maafw.stats.PickupSource.valueOf(it) }.getOrNull()
                        }
                        val sortMode = runCatching {
                            com.aliothmoon.maafw.stats.PickupSortMode.valueOf(pickupSortModeName)
                        }.getOrDefault(com.aliothmoon.maafw.stats.PickupSortMode.COUNT_DESC)
                        pickupStatsSection(
                            snapshot = pickupSnapshot,
                            dailyOnly = pickupDailyOnly,
                            sourceFilter = srcFilter,
                            sortMode = sortMode,
                            onDailyOnlyChange = { pickupDailyOnly = it },
                            onSourceFilterChange = { pickupSourceFilterName = it?.name },
                            onSortModeChange = { pickupSortModeName = it.name },
                            onRequestClearAll = { showClearPickupDialog = true },
                        )
                        return@LazyColumn
                    }
                    if (currentTab == StatsSectionTab.DAILY_TODO) {
                        val nbFilter = runCatching {
                            com.aliothmoon.maafw.stats.NeighborFilter.valueOf(neighborFilterName)
                        }.getOrDefault(com.aliothmoon.maafw.stats.NeighborFilter.ALL)
                        dailyTodoSection(
                            todoSnapshot = todoSnapshot,
                            neighborsSnapshot = neighborsSnapshot,
                            neighborFilter = nbFilter,
                            draftTitle = todoDraftTitle,
                            nowMs = todoNowMs,
                            onNeighborFilterChange = { neighborFilterName = it.name },
                            onDraftTitleChange = { todoDraftTitle = it },
                            onJumpTarget = onJumpTarget,
                        )
                        return@LazyColumn
                    }
                    if (currentTab == StatsSectionTab.NEIGHBOR_REPORT) {
                        neighborReportSection(
                            snapshot = neighborReportSnapshot,
                            todayKey = todayKey,
                            onScanPreferences = onScanNeighborPreferences,
                        )
                        return@LazyColumn
                    }
                    if (currentTab == StatsSectionTab.ALBUM) {
                        albumHandbookSection(
                            snapshot = albumSnapshot,
                            groups = albumGroups,
                            kindFilter = albumKindFilter,
                            collectionFilter = albumCollectionFilter,
                            query = albumQuery,
                            onKindFilterChange = { albumKindFilterName = it?.name },
                            onCollectionFilterChange = { albumCollectionFilterName = it.name },
                            onQueryChange = { albumQuery = it },
                            onInspectSlot = { inspectingAlbumSlot = it },
                        )
                        return@LazyColumn
                    }

            // 0.5 24 小时出鱼时段分布与最近钓获卡片
            item(key = "fishing_hourly_last_catch") {
                FishingHourlyAndLastCatchCard(
                    onInspectSpecies = { inspectedFishName = it },
                )
            }

            // 1. 范围切换 + 月份/分次导航 + 鱼种筛选胶囊
            item(key = "scope_controls") {
                ScopeControlsSection(
                    range = range,
                    selectedYm = selectedYm,
                    canGoNextMonth = selectedYm < maxNavYm,
                    selectedDayKey = effectiveDayKey,
                    selectedMode = selectedMode,
                    availableModes = remember(rawSnapshot.allSessions) {
                        FishingMode.entries.filter { m -> rawSnapshot.allSessions.any { it.fishingMode == m } }
                    },
                    selectedSession = selectedSession,
                    selectedSessionIndex = selectedSessionIndex,
                    totalSessionCandidates = sessionCandidates.size,
                    selectedSessionProfitText = selectedSession?.let { sess ->
                        val est = profitEstimator.estimateSession(sess, profitOptions)
                        if (est.hasPricedData) FishProfitEstimator.formatCoins(est.estimatedCoins) else null
                    },
                    selectedSpecies = selectedSpecies,
                    onSelectRange = { target ->
                        rangeName = target.name
                        when (target) {
                            StatsRange.TODAY -> {
                                selectedDayKey = todayKey
                                selectedMonthStr = todayKey.take(7)
                            }
                            StatsRange.DAY -> {
                                val fallback = selectedDayKey
                                    ?: monthSnapshot.days.keys.maxOrNull()
                                    ?: rawSnapshot.days.keys.maxOrNull()
                                    ?: todayKey
                                selectedDayKey = fallback
                                selectedMonthStr = fallback.take(7)
                            }
                            StatsRange.SESSION -> {
                                val current = selectedSession ?: sessionCandidates.firstOrNull()
                                if (current != null) {
                                    selectedSessionId = current.sessionId
                                    selectedDayKey = current.dayKey
                                    selectedMonthStr = current.dayKey.take(7)
                                }
                            }
                            else -> Unit
                        }
                    },
                    onShiftMonth = { delta ->
                        val nextYm = selectedYm.plusMonths(delta.toLong())
                        if (nextYm <= maxNavYm) {
                            selectedMonthStr = nextYm.toString()
                            if (range == StatsRange.ALL || range == StatsRange.TODAY) {
                                rangeName = StatsRange.MONTH.name
                            } else if (range == StatsRange.DAY) {
                                val monthDays = rawSnapshot.days.keys
                                    .filter { it.startsWith(nextYm.toString()) }
                                    .maxOrNull()
                                selectedDayKey = monthDays ?: nextYm.atDay(1).toString()
                            }
                        }
                    },
                    onShiftSession = { delta ->
                        // 与月份导航保持方向一致：左箭头 delta=-1 查看更早一场（index+1），右箭头 delta=+1 查看更新一场（index-1）
                        if (sessionCandidates.isNotEmpty() && selectedSessionIndex >= 0) {
                            val nextIdx = (selectedSessionIndex - delta).coerceIn(0, sessionCandidates.lastIndex)
                            sessionCandidates.getOrNull(nextIdx)?.let(selectSession)
                        }
                    },
                    onSelectMode = { mode ->
                        selectedModeName = if (selectedMode == mode) null else mode?.name
                    },
                    onRequestDeleteSession = { pendingDeleteSession = it },
                    onClearSpecies = { selectedSpecies = null },
                )
            }

            // 2. 核心指标 2×2 KPI 网格（锚定设置搜索目标，无论有无数据均渲染）
            item(key = "kpi_grid") {
                SettingSearchTarget(SettingAnchors.FISHING_STATS) {
                    KpiMetricsGrid(
                        snapshot = activeSnapshot,
                        onInspectTopSpecies = { inspectedFishName = it },
                    )
                }
            }

            // 2.5 脱敏 JSON 报告导出、按哈希账号安全清理与水域/区域栖息地筛选工具卡
            item(key = "stats_export_and_habitat_toolbar") {
                StatsExportAndHabitatToolbarCard(
                    locationFilter = fishLocationFilter,
                    onLocationFilterChange = { fishLocationFilter = it },
                    speciesItems = speciesRankSnapshot.speciesBreakdown,
                    onJumpToHandbook = { target ->
                        activeTabName = StatsSectionTab.ALBUM.name
                        albumKindFilterName = target.kind.name
                        albumQuery = target.canonicalName
                    },
                    // 导出口径传入全量账号快照 rawSnapshot，与 harvestSnapshot 保持一致，避免局部筛选口径混装
                    fishingSnapshot = rawSnapshot,
                    harvestSnapshot = harvestSnapshot,
                    registry = accountRegistry,
                    showFilteredPreviewList = fishLocationFilter.isFiltered,
                    onAccountCleared = { result ->
                        if (result.ok) {
                            resetFilters()
                            selectedDayKey = null
                            FishingStatsBus.reload()
                            HarvestStatsBus.reload()
                        }
                    },
                )
            }

            if (rawSnapshot.totalSessions == 0) {
                item(key = "empty_ledger") {
                    MaaCard {
                        MaaEmptyState(
                            icon = MaaIcons.Telemetry,
                            title = stringResource(R.string.fishing_stats_empty_title),
                            hint = stringResource(R.string.fishing_stats_empty_hint),
                            modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                        )
                    }
                }
            } else {
                // 3. 品质分布可视化比例条
                item(key = "rarity_distribution") {
                    RarityDistributionCard(snapshot = activeSnapshot)
                }

                // 3a. G-19 焕彩 / 普通拆分概览与分组柱状图（按日 / 按模式 / 按场次）
                item(key = "radiant_split_grouped") {
                    RadiantSplitGroupedChartCard(
                        snapshot = activeSnapshot,
                        groupMode = radiantSplitGroupMode,
                        onSelectGroupMode = { radiantSplitGroupModeName = it.name },
                    )
                }

                // 3b. 合规渔获收益估算（仅纯数值加权参考，显式区分无价/未识别与保留焕彩）
                item(key = "profit_estimate") {
                    ProfitEstimateCard(
                        estimate = profitEstimate,
                        weightPreset = profitWeightPreset,
                        soupTier = profitSoupTier,
                        soupScope = profitSoupScope,
                        radiantPolicy = profitRadiantPolicy,
                        optionsExpanded = profitOptionsExpanded,
                        onToggleOptions = { profitOptionsExpanded = !profitOptionsExpanded },
                        onSelectWeightPreset = { profitWeightPresetName = it.name },
                        onSelectSoupTier = { profitSoupTierName = it.name },
                        onSelectSoupScope = { profitSoupScopeName = it.name },
                        onSelectRadiantPolicy = { profitRadiantPolicyName = it.name },
                    )
                }

                // 3c. 环比增减徽章卡片（支持较上一场 / 较昨天）
                periodComparison?.let { comp ->
                    item(key = "period_comparison") {
                        PeriodComparisonCard(comparison = comp)
                    }
                }

                // 3d. 纯 Compose 4 曲线趋势图（分次与按日双视图）
                item(key = "trend_curves") {
                    FishingTrendCurvesCard(
                        points = curvePoints,
                        isSessionView = range == StatsRange.SESSION,
                        activeKind = curveKind,
                        onSelectKind = { curveKindName = it.name },
                    )
                }

                // 4a/4b/5. 跨日日历、每日趋势与多模式对比在「分次」单场聚焦时隐藏，保持单次报表紧凑聚焦
                if (range != StatsRange.SESSION) {
                    // 4a. 月度渔获日历热力图
                    item(key = "calendar_heatmap") {
                        MonthlyCalendarCard(
                            yearMonth = selectedYm,
                            monthSnapshot = monthSnapshot,
                            todayKey = todayKey,
                            selectedDayKey = effectiveDayKey,
                            onSelectDay = selectDay,
                        )
                    }

                    // 4b. 每日趋势柱状图
                    item(key = "daily_trend") {
                        DailyTrendCard(
                            yearMonth = selectedYm,
                            monthSnapshot = monthSnapshot,
                            metric = trendMetric,
                            selectedDayKey = effectiveDayKey,
                            onSelectMetric = { trendMetricName = it.name },
                            onSelectDay = selectDay,
                        )
                    }

                    // 5. 垂钓模式分类与对比
                    item(key = "mode_breakdown") {
                        FishingModesCard(
                            modeCompareSnapshot = modeCompareSnapshot,
                            selectedMode = selectedMode,
                            onSelectMode = { mode ->
                                selectedModeName = if (selectedMode == mode) null else mode?.name
                            },
                        )
                    }
                }

                // 6. 鱼种全量分类榜单（联动水域/区域栖息地筛选）
                item(key = "species_leaderboard") {
                    SpeciesLeaderboardCard(
                        snapshot = speciesRankSnapshot,
                        activeTab = speciesTab,
                        selectedSpecies = selectedSpecies,
                        expanded = speciesExpanded,
                        onSelectTab = { speciesTabName = it.name },
                        onInspectSpecies = { inspectedFishName = it },
                        onToggleExpand = { speciesExpanded = !speciesExpanded },
                        locationFilter = fishLocationFilter,
                    )
                }

                // 7. 选中日 / 分次切换 / 近期场次流水
                item(key = "sessions_feed") {
                    val feedSessions = if (range == StatsRange.SESSION) {
                        sessionCandidates
                    } else {
                        activeSnapshot.allSessions
                    }
                    SessionsFeedCard(
                        sessions = feedSessions,
                        dayHeaderKey = if (range == StatsRange.DAY || range == StatsRange.TODAY) effectiveDayKey else null,
                        isSessionRange = range == StatsRange.SESSION,
                        selectedSessionId = if (range == StatsRange.SESSION) selectedSession?.sessionId else null,
                        clearableDayKey = clearableDayKey,
                        hasFilters = hasFilters,
                        expanded = sessionsExpanded,
                        profitEstimator = profitEstimator,
                        profitOptions = profitOptions,
                        onToggleExpand = { sessionsExpanded = !sessionsExpanded },
                        onRequestDeleteDay = { pendingDeleteDay = it },
                        onSelectSession = selectSession,
                        onInspectSpecies = { inspectedFishName = it },
                        onResetFilters = resetFilters,
                    )
                }
            }
                }
            }
        }
    }

    inspectingAlbumSlot?.let { slot ->
        AlbumSpeciesDetailDialog(
            slot = slot,
            onToggleCollected = { sp ->
                AlbumProgressBus.toggleCollected(sp.id)
                inspectingAlbumSlot = null
            },
            onDismiss = { inspectingAlbumSlot = null },
        )
    }
}
