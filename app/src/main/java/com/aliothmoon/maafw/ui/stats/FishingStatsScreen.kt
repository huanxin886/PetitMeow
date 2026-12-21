package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.SizeTransform
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import kotlinx.coroutines.delay
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookSlot
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.FishProfitEstimate
import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishRarityCatalog
import com.aliothmoon.maafw.stats.FishingDaySummary
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingModeStats
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.RadiantPolicy
import com.aliothmoon.maafw.stats.SoupProficiencyTier
import com.aliothmoon.maafw.stats.SoupScope
import com.aliothmoon.maafw.stats.SpeciesStatItem
import com.aliothmoon.maafw.stats.StarWeights
import com.aliothmoon.maafw.stats.calcSharePct
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.isPureBlackSurface
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaFlatLedgerSection
import com.aliothmoon.maafw.ui.components.MaaIconButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.stats.charts.EatDiagnosticsAdviceBanner
import com.aliothmoon.maafw.ui.stats.charts.FishPriceDetailDialogHost
import com.aliothmoon.maafw.ui.stats.charts.FishPriceInfoButton
import com.aliothmoon.maafw.ui.stats.charts.FishingTrendCurvesCard
import com.aliothmoon.maafw.ui.stats.charts.PeriodComparisonCard
import com.aliothmoon.maafw.ui.stats.charts.RadiantNormalSplitBar
import com.aliothmoon.maafw.ui.stats.charts.TrendCurveKind
import com.aliothmoon.maafw.ui.stats.charts.TrendRangeScope
import com.aliothmoon.maafw.ui.stats.charts.rememberFishingTrendChartState
import java.time.Instant
import java.time.LocalDate
import java.time.YearMonth
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

private enum class StatsSectionTab(@param:StringRes val labelRes: Int) {
    FISHING(R.string.harvest_tab_fishing),
    SHORE(R.string.harvest_tab_shore),
    INSECT(R.string.harvest_tab_insect),
    PICKUP(R.string.pickup_tab_title),
    DAILY_TODO(R.string.daily_todo_tab_title),
    ALBUM(R.string.album_tab_title),
}

private enum class StatsRange(@param:StringRes val labelRes: Int) {
    ALL(R.string.fishing_stats_range_all),
    MONTH(R.string.fishing_stats_range_month),
    TODAY(R.string.fishing_stats_range_today),
    DAY(R.string.fishing_stats_range_day),
    SESSION(R.string.fishing_stats_range_session),
}

private enum class TrendMetric(@param:StringRes val labelRes: Int) {
    CATCHES(R.string.fishing_stats_trend_catches),
    RARE(R.string.fishing_stats_trend_rare),
    RATE(R.string.fishing_stats_trend_rate),
    DURATION(R.string.fishing_stats_trend_duration),
}

private enum class SpeciesFilterTab(@param:StringRes val labelRes: Int) {
    ALL(R.string.fishing_stats_species_tab_all),
    GOLD(R.string.fishing_stats_species_tab_gold),
    PURPLE(R.string.fishing_stats_species_tab_purple),
    NORMAL(R.string.fishing_stats_species_tab_normal),
    RADIANT(R.string.fishing_stats_species_tab_radiant),
}

private enum class StarWeightPreset(
    @param:StringRes val labelRes: Int,
    val weights: StarWeights,
) {
    DEFAULT(R.string.fishing_stats_profit_weight_default, StarWeights.DEFAULT),
    EQUAL(R.string.fishing_stats_profit_weight_equal, StarWeights.EQUAL),
    CONSERVATIVE(R.string.fishing_stats_profit_weight_conservative, StarWeights.CONSERVATIVE),
    HIGH_STAR(R.string.fishing_stats_profit_weight_high, StarWeights.HIGH_STAR),
}

private const val STABLE_SAMPLE_SECS = 180L
private const val INITIAL_SPECIES_LIMIT = 15
private const val INITIAL_SESSIONS_LIMIT = 12

private val TIME_ONLY_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")
private val DATE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")

/**
 * 鱼获统计与效率报表二级页面
 *
 * 实时订阅 [FishingStatsBus.state]，所有卡片与控件复用 [MaaCard] / [MaaTheme] / [MaterialTheme.colorScheme]
 * 以兼容全应用 5 套主题风格、浅/深色、OLED 纯黑及自定义壁纸玻璃态。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun FishingStatsScreen(
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val rawSnapshot by FishingStatsBus.state.collectAsStateWithLifecycle()
    val harvestSnapshot by HarvestStatsBus.state.collectAsStateWithLifecycle()
    val albumSnapshot by AlbumProgressBus.state.collectAsStateWithLifecycle()
    val pickupSnapshot by com.aliothmoon.maafw.stats.PickupStatsBus.state.collectAsStateWithLifecycle()
    val todoSnapshot by com.aliothmoon.maafw.stats.DailyTodoBus.state.collectAsStateWithLifecycle()
    val neighborsSnapshot by com.aliothmoon.maafw.stats.NeighborHandbookBus.state.collectAsStateWithLifecycle()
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
    val albumKindFilter = remember(albumKindFilterName) {
        albumKindFilterName?.let { runCatching { HarvestKind.valueOf(it) }.getOrNull() }
    }
    val albumCollectionFilter = remember(albumCollectionFilterName) {
        runCatching { AlbumCollectionFilter.valueOf(albumCollectionFilterName) }.getOrDefault(AlbumCollectionFilter.ALL)
    }
    val albumGroups = remember(albumSnapshot.collectedIds, albumKindFilter, albumCollectionFilter, albumQuery) {
        AlbumProgressStore.buildHandbookGroups(
            catalog = AlbumProgressBus.catalog(),
            collectedIds = albumSnapshot.collectedIds,
            kindFilter = albumKindFilter,
            collectionFilter = albumCollectionFilter,
            query = albumQuery,
        )
    }

    var rangeName by rememberSaveable { mutableStateOf(StatsRange.ALL.name) }
    var selectedMonthStr by rememberSaveable { mutableStateOf(currentYm.toString()) }
    var selectedDayKey by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedSessionId by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedModeName by rememberSaveable { mutableStateOf<String?>(null) }
    var selectedSpecies by rememberSaveable { mutableStateOf<String?>(null) }
    var inspectedFishName by remember { mutableStateOf<String?>(null) }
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

    val profitEstimator = remember(context) { FishProfitEstimator.fromAssets(context) }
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
        speciesTabName = SpeciesFilterTab.ALL.name
    }

    FishPriceDetailDialogHost(
        inspectedFishName = inspectedFishName,
        rawSnapshot = rawSnapshot,
        selectedSession = selectedSession,
        todayKey = todayKey,
        profitEstimator = profitEstimator,
        profitOptions = profitOptions,
        onDismiss = { inspectedFishName = null },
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

    if (showClearPickupDialog) {
        MaaPromptDialog(
            title = stringResource(R.string.pickup_clear_all_confirm_title),
            message = stringResource(R.string.pickup_clear_all_confirm_message),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = {
                showClearPickupDialog = false
                com.aliothmoon.maafw.stats.PickupStatsBus.clearAll()
            },
            onDismissRequest = { showClearPickupDialog = false },
        )
    }

    if (showClearAllDialog) {
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_all_title),
            message = stringResource(R.string.fishing_stats_clear_all_message),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = {
                showClearAllDialog = false
                if (FishingStatsBus.clearAll()) {
                    resetFilters()
                    selectedDayKey = null
                    Toast.makeText(context, R.string.fishing_stats_cleared_all, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(context, R.string.fishing_stats_save_failed, Toast.LENGTH_SHORT).show()
                }
            },
            onDismissRequest = { showClearAllDialog = false },
        )
    }

    pendingDeleteDay?.let { targetDay ->
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_day_title),
            message = stringResource(R.string.fishing_stats_clear_day_message, targetDay),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = {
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
            onDismissRequest = { pendingDeleteDay = null },
        )
    }

    pendingDeleteSession?.let { targetSession ->
        val modeLabel = stringResource(modeLabelRes(targetSession.fishingMode))
        val timeLabel = formatSessionTime(
            startedAtMs = targetSession.startedAtMs,
            endedAtMs = targetSession.endedAtMs,
            rolloverSplit = targetSession.rolloverSplit,
            singleDay = false,
        )
        MaaPromptDialog(
            title = stringResource(R.string.fishing_stats_clear_session_title),
            message = stringResource(R.string.fishing_stats_clear_session_message, modeLabel, timeLabel),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.common_delete),
            dismissText = stringResource(R.string.dialog_cancel),
            dismissOnOutsideClick = true,
            onConfirm = {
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
            onDismissRequest = { pendingDeleteSession = null },
        )
    }

    Scaffold(
        modifier = Modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        if (rawSnapshot.activeSessionId != null) {
                            LiveSessionBadge()
                        }
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    MaaIconButton(
                        onClick = {
                            FishingStatsBus.reload()
                            Toast.makeText(context, R.string.fishing_stats_refreshed, Toast.LENGTH_SHORT).show()
                        },
                    ) {
                        Icon(
                            imageVector = MaaIcons.Refresh,
                            contentDescription = stringResource(R.string.fishing_stats_refresh),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    MaaIconButton(
                        enabled = rawSnapshot.totalSessions > 0,
                        onClick = { showClearAllDialog = true },
                    ) {
                        Icon(
                            imageVector = MaaIcons.Delete,
                            contentDescription = stringResource(R.string.fishing_stats_clear_all),
                            tint = if (rawSnapshot.totalSessions > 0) {
                                MaterialTheme.colorScheme.error
                            } else {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            },
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                },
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
                        harvestStatsSection(
                            kind = HarvestKind.SHORE,
                            scope = harvestScope,
                            todayKey = todayKey,
                            snapshot = harvestSnapshot,
                            onSelectScope = { harvestScopeName = it.name },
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
                FishingHourlyAndLastCatchCard()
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
                        onSelectTopSpecies = toggleSpecies,
                    )
                }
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

                // 6. 鱼种全量分类榜单
                item(key = "species_leaderboard") {
                    SpeciesLeaderboardCard(
                        snapshot = speciesRankSnapshot,
                        activeTab = speciesTab,
                        selectedSpecies = selectedSpecies,
                        expanded = speciesExpanded,
                        onSelectTab = { speciesTabName = it.name },
                        onToggleSpecies = toggleSpecies,
                        onInspectSpecies = { inspectedFishName = it },
                        onToggleExpand = { speciesExpanded = !speciesExpanded },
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
                        onSelectSpecies = toggleSpecies,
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

@Composable
private fun AnimatedStatsSectionTabBar(
    activeTab: StatsSectionTab,
    onSelectTab: (StatsSectionTab) -> Unit,
) {
    val tabs = StatsSectionTab.entries
    val selectedIndex = activeTab.ordinal.coerceIn(0, tabs.lastIndex)
    val density = LocalDensity.current
    val animatedIndex by animateFloatAsState(
        targetValue = selectedIndex.toFloat(),
        animationSpec = spring(
            dampingRatio = 0.85f,
            stiffness = Spring.StiffnessMediumLow,
        ),
        label = "stats_tab_indicator_index",
    )

    var trackWidthPx by remember { mutableIntStateOf(0) }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHigh,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outline.copy(alpha = 0.45f),
        ),
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(4.dp)
                .onSizeChanged { trackWidthPx = it.width }
                .horizontalScroll(rememberScrollState()),
        ) {
            val slotGap = 4.dp
            val slotCount = tabs.size.coerceAtLeast(1)
            val gapPx = with(density) { slotGap.toPx() }
            val minSlotPx = with(density) { 80.dp.toPx() }
            val fitSlotPx = ((trackWidthPx - gapPx * (slotCount - 1)) / slotCount).coerceAtLeast(0f)
            val slotWidthPx = maxOf(fitSlotPx, minSlotPx)
            val slotWidthDp = with(density) { slotWidthPx.toDp() }
            val stepPx = slotWidthPx + gapPx

            Box(modifier = Modifier.height(IntrinsicSize.Min)) {
                // GPU 平移滑块指示器，避免布局重排导致的掉帧
                if (slotWidthPx > 0f) {
                    Box(
                        modifier = Modifier
                            .width(slotWidthDp)
                            .fillMaxHeight()
                            .graphicsLayer {
                                translationX = animatedIndex * stepPx
                            }
                            .clip(RoundedCornerShape(9.dp))
                            .background(MaterialTheme.colorScheme.primary),
                    )
                }

                Row(
                    horizontalArrangement = Arrangement.spacedBy(slotGap),
                ) {
                    tabs.forEach { tab ->
                        val selected = activeTab == tab
                        val textColor by animateColorAsState(
                            targetValue = if (selected) {
                                MaterialTheme.colorScheme.onPrimary
                            } else {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            },
                            animationSpec = tween(durationMillis = 180, easing = FastOutSlowInEasing),
                            label = "stats_tab_text_color",
                        )
                        Box(
                            modifier = Modifier
                                .width(slotWidthDp)
                                .clip(RoundedCornerShape(9.dp))
                                .clickable { onSelectTab(tab) }
                                .padding(vertical = 8.dp, horizontal = 4.dp),
                            contentAlignment = Alignment.Center,
                        ) {
                            Text(
                                text = stringResource(tab.labelRes),
                                style = MaterialTheme.typography.labelLarge,
                                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                                color = textColor,
                                maxLines = 1,
                                softWrap = false,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun LiveSessionBadge() {
    val tone = MaaTheme.palette.success
    Row(
        modifier = Modifier
            .clip(CircleShape)
            .background(tone.container)
            .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xxsLg),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Box(
            modifier = Modifier
                .size(MaaDesignTokens.IconSize.dotSm)
                .clip(CircleShape)
                .background(tone.content),
        )
        Text(
            text = stringResource(R.string.fishing_stats_live_badge),
            style = MaterialTheme.typography.labelSmall,
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
        )
    }
}

@Composable
private fun ScopeControlsSection(
    range: StatsRange,
    selectedYm: YearMonth,
    canGoNextMonth: Boolean,
    selectedDayKey: String?,
    selectedMode: FishingMode?,
    availableModes: List<FishingMode>,
    selectedSession: FishingSessionRecord?,
    selectedSessionIndex: Int,
    totalSessionCandidates: Int,
    selectedSessionProfitText: String?,
    selectedSpecies: String?,
    onSelectRange: (StatsRange) -> Unit,
    onShiftMonth: (Int) -> Unit,
    onShiftSession: (Int) -> Unit,
    onSelectMode: (FishingMode?) -> Unit,
    onRequestDeleteSession: (FishingSessionRecord) -> Unit,
    onClearSpecies: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            StatsRange.entries.forEach { item ->
                val label = if (item == StatsRange.DAY && range == StatsRange.DAY && selectedDayKey != null) {
                    selectedDayKey.substring(5)
                } else {
                    stringResource(item.labelRes)
                }
                MaaChoiceChip(
                    label = label,
                    selected = range == item,
                    onClick = { onSelectRange(item) },
                )
            }
        }

        if (range == StatsRange.SESSION) {
            // 分次模式下内嵌模式筛选胶囊，方便按「巡逻海钓 / 鱼塘 / 定点」等直接翻看各次统计
            if (availableModes.size >= 2) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_mode_all),
                        selected = selectedMode == null,
                        onClick = { onSelectMode(null) },
                    )
                    availableModes.forEach { mode ->
                        MaaChoiceChip(
                            label = stringResource(modeLabelRes(mode)),
                            selected = selectedMode == mode,
                            onClick = { onSelectMode(mode) },
                        )
                    }
                }
            }

            // 分次切换导航条：左箭头切更早一场，右箭头切更新一场，中间显示当次序号、时间与收益摘要
            val canGoOlder = selectedSessionIndex >= 0 && selectedSessionIndex < totalSessionCandidates - 1
            val canGoNewer = selectedSessionIndex > 0
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(style.radii.inner),
                color = innerTileContainerColor(),
                border = innerTileBorder(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MaaIconButton(
                        enabled = canGoOlder,
                        onClick = { onShiftSession(-1) },
                    ) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowLeft,
                            contentDescription = stringResource(R.string.fishing_stats_prev_session),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    if (selectedSession == null) {
                        Text(
                            text = stringResource(R.string.fishing_stats_session_nav_empty),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                            textAlign = TextAlign.Center,
                            modifier = Modifier.weight(1f),
                        )
                    } else {
                        val timeText = formatSessionTime(
                            startedAtMs = selectedSession.startedAtMs,
                            endedAtMs = selectedSession.endedAtMs,
                            rolloverSplit = selectedSession.rolloverSplit,
                            singleDay = false,
                        )
                        val durationText = formatDuration(selectedSession.durationSecs)
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .padding(horizontal = MaaDesignTokens.Spacing.xs),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(2.dp),
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            ) {
                                Text(
                                    text = stringResource(
                                        R.string.fishing_stats_session_nav_index,
                                        selectedSessionIndex + 1,
                                        totalSessionCandidates,
                                    ),
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.SemiBold,
                                    color = scheme.primary,
                                )
                                Text(
                                    text = stringResource(modeLabelRes(selectedSession.fishingMode)),
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                    color = scheme.onSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            Text(
                                text = buildString {
                                    append(
                                        stringResource(
                                            R.string.fishing_stats_session_nav_summary,
                                            timeText,
                                            selectedSession.catches,
                                            durationText,
                                        ),
                                    )
                                    if (selectedSessionProfitText != null) {
                                        append(" · ")
                                        append(
                                            stringResource(
                                                R.string.fishing_stats_session_profit_inline,
                                                selectedSessionProfitText,
                                            ),
                                        )
                                    }
                                },
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        if (selectedSession != null) {
                            MaaIconButton(onClick = { onRequestDeleteSession(selectedSession) }) {
                                Icon(
                                    imageVector = MaaIcons.Delete,
                                    contentDescription = stringResource(R.string.fishing_stats_clear_session),
                                    tint = scheme.error,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                                )
                            }
                        }
                        MaaIconButton(
                            enabled = canGoNewer,
                            onClick = { onShiftSession(1) },
                        ) {
                            Icon(
                                imageVector = MaaIcons.KeyboardArrowRight,
                                contentDescription = stringResource(R.string.fishing_stats_next_session),
                                modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                            )
                        }
                    }
                }
            }
        } else {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(style.radii.inner),
                color = innerTileContainerColor(),
                border = innerTileBorder(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xxs),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MaaIconButton(onClick = { onShiftMonth(-1) }) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowLeft,
                            contentDescription = stringResource(R.string.fishing_stats_prev_month),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_month_label,
                            selectedYm.year,
                            selectedYm.monthValue,
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                    )
                    MaaIconButton(
                        enabled = canGoNextMonth,
                        onClick = { onShiftMonth(1) },
                    ) {
                        Icon(
                            imageVector = MaaIcons.KeyboardArrowRight,
                            contentDescription = stringResource(R.string.fishing_stats_next_month),
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                    }
                }
            }
        }

        AnimatedVisibility(visible = selectedSpecies != null) {
            selectedSpecies?.let { fishName ->
                val rarity = remember(fishName) { FishRarityCatalog.resolveRarity(fishName) }
                val tone = rarityTone(rarity)
                Surface(
                    shape = RoundedCornerShape(style.radii.button),
                    color = scheme.primaryContainer,
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.primary.copy(alpha = 0.5f)),
                    modifier = Modifier.maaClickable(
                        shape = RoundedCornerShape(style.radii.button),
                        onClick = onClearSpecies,
                    ),
                ) {
                    Row(
                        modifier = Modifier.padding(
                            horizontal = MaaDesignTokens.Spacing.md,
                            vertical = MaaDesignTokens.Spacing.xs,
                        ),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        RarityMiniPill(rarity = rarity, tone = tone)
                        Text(
                            text = stringResource(R.string.fishing_stats_filter_species_banner, fishName),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onPrimaryContainer,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        Icon(
                            imageVector = MaaIcons.Close,
                            contentDescription = stringResource(R.string.fishing_stats_filter_clear),
                            tint = scheme.onPrimaryContainer,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun KpiMetricsGrid(
    snapshot: FishingLedgerSnapshot,
    onSelectTopSpecies: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val radiantTone = radiantTone()

    if (style.isArcFlatLedger) {
        ArcKpiMetricsGrid(
            snapshot = snapshot,
            onSelectTopSpecies = onSelectTopSpecies,
        )
        return
    }

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        // 第一行：钓获总数与品质拆解 + 实时效率估算（重点突出）
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_catches_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    verticalAlignment = Alignment.Bottom,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = snapshot.totalCatches.toString(),
                        style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.fishing_stats_unit_fish),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        modifier = Modifier.padding(bottom = 4.dp),
                    )
                }
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_gold_short),
                        count = snapshot.goldRarityCatches,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_purple_short),
                        count = snapshot.purpleRarityCatches,
                        tone = palette.violet,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_normal_short),
                        count = snapshot.normalRarityCatches,
                        tone = palette.info,
                    )
                    if (snapshot.radiantCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_radiant_label),
                            count = snapshot.radiantCatches,
                            tone = radiantTone,
                        )
                    }
                    if (snapshot.newCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_new_label),
                            count = snapshot.newCatches,
                            tone = palette.success,
                        )
                    }
                }
            }

            // 效率卡使用柔和主色高亮底与边框，视觉聚焦实时产出速率
            val efficiencyShape = RoundedCornerShape(style.radii.card)
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = efficiencyShape,
                color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.42f else 0.52f),
                border = BorderStroke(
                    width = style.cardBorderWidth.coerceAtLeast(MaaDesignTokens.Border.selected),
                    color = scheme.primary.copy(alpha = 0.45f),
                ),
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_kpi_rate_title),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        val (sampleLabelRes, sampleTone) = when {
                            snapshot.totalCatches == 0 || snapshot.totalDurationSecs == 0L ->
                                R.string.fishing_stats_sample_empty to palette.neutral
                            snapshot.totalDurationSecs < STABLE_SAMPLE_SECS ->
                                R.string.fishing_stats_sample_short to palette.warning
                            else ->
                                R.string.fishing_stats_sample_stable to palette.success
                        }
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(style.radii.inner))
                                .background(sampleTone.container)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(sampleLabelRes),
                                style = MaterialTheme.typography.labelSmall,
                                fontSize = 10.sp,
                                fontWeight = FontWeight.Medium,
                                color = sampleTone.content,
                                maxLines = 1,
                            )
                        }
                    }
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = formatRate2(snapshot.catchesPerMinute),
                            style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_rate_per_min_unit),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 4.dp),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_est_per_hour,
                            formatRate1(snapshot.estimatedCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_peak_per_hour,
                            formatRate1(snapshot.bestCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }

        // 第二行：抛竿与收竿率 + 累计时长与高频鱼种
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_casts_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = "${formatRate1(snapshot.catchRatePct)}%",
                    style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.fishing_stats_casts_total, snapshot.totalCasts),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurface,
                    maxLines = 1,
                )
                Text(
                    text = stringResource(
                        R.string.fishing_stats_casts_detail,
                        snapshot.totalEscaped,
                        snapshot.totalTimeouts,
                        snapshot.totalEats,
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }

            MaaCard(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                contentPadding = PaddingValues(MaaDesignTokens.Spacing.md),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_kpi_duration_title),
                    style = MaterialTheme.typography.labelMedium,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = formatDuration(snapshot.totalDurationSecs),
                    style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.fishing_stats_active_days_sessions,
                        snapshot.activeDays,
                        snapshot.totalSessions,
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                )
                val topFish = snapshot.speciesBreakdown.firstOrNull()
                if (topFish != null) {
                    val tone = rarityTone(topFish.rarity)
                    Row(
                        modifier = Modifier
                            .clip(RoundedCornerShape(style.radii.inner))
                            .background(tone.container.copy(alpha = 0.7f))
                            .maaClickable(
                                shape = RoundedCornerShape(style.radii.inner),
                                onClick = { onSelectTopSpecies(topFish.name) },
                            )
                            .padding(horizontal = 6.dp, vertical = 3.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        RarityMiniPill(rarity = topFish.rarity, tone = tone)
                        Text(
                            text = topFish.name,
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        Text(
                            text = "×${topFish.count}",
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            color = tone.content,
                        )
                    }
                } else {
                    Text(
                        text = stringResource(R.string.fishing_stats_top_species_empty),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

/** Arc 账本模式 2×2 主 KPI 网格：平铺无边框微差底色块 + Light tnum 主角数字 + 消除 10sp 微缩彩丸 */
@Composable
private fun ArcKpiMetricsGrid(
    snapshot: FishingLedgerSnapshot,
    onSelectTopSpecies: (String) -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val tileShape = RoundedCornerShape(style.radii.inner)
    val tileBg = innerTileContainerColor()
    val tileBorder = innerTileBorder()
    val accentText = scheme.onPrimaryContainer

    val raritySummary = buildList {
        add("${stringResource(R.string.fishing_stats_rarity_gold_short)} ${snapshot.goldRarityCatches}")
        add("${stringResource(R.string.fishing_stats_rarity_purple_short)} ${snapshot.purpleRarityCatches}")
        add("${stringResource(R.string.fishing_stats_rarity_normal_short)} ${snapshot.normalRarityCatches}")
        if (snapshot.radiantCatches > 0) {
            add("${stringResource(R.string.fishing_stats_radiant_label)} ${snapshot.radiantCatches}")
        }
    }.joinToString(" · ")

    Column(verticalArrangement = Arrangement.spacedBy(style.layout.itemSpacing)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(style.layout.itemSpacing),
        ) {
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_catches_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = snapshot.totalCatches.toString(),
                            style = MaterialTheme.typography.headlineLarge,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_unit_fish),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 3.dp),
                        )
                    }
                    Text(
                        text = raritySummary,
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.42f else 0.55f),
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_kpi_rate_title),
                            style = MaterialTheme.typography.labelMedium,
                            color = accentText,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        val (sampleLabelRes, sampleTone) = when {
                            snapshot.totalCatches == 0 || snapshot.totalDurationSecs == 0L ->
                                R.string.fishing_stats_sample_empty to palette.neutral
                            snapshot.totalDurationSecs < STABLE_SAMPLE_SECS ->
                                R.string.fishing_stats_sample_short to palette.warning
                            else ->
                                R.string.fishing_stats_sample_stable to palette.success
                        }
                        Text(
                            text = stringResource(sampleLabelRes),
                            style = MaterialTheme.typography.labelSmall,
                            color = sampleTone.content,
                            maxLines = 1,
                        )
                    }
                    Row(
                        verticalAlignment = Alignment.Bottom,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Text(
                            text = formatRate2(snapshot.catchesPerMinute),
                            style = MaterialTheme.typography.headlineLarge,
                            color = scheme.onSurface,
                        )
                        Text(
                            text = stringResource(R.string.fishing_stats_rate_per_min_unit),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            modifier = Modifier.padding(bottom = 3.dp),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_est_per_hour,
                            formatRate1(snapshot.estimatedCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = accentText,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_peak_per_hour,
                            formatRate1(snapshot.bestCatchesPerHour),
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
        }

        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(IntrinsicSize.Max),
            horizontalArrangement = Arrangement.spacedBy(style.layout.itemSpacing),
        ) {
            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_casts_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "${formatRate1(snapshot.catchRatePct)}%",
                        style = MaterialTheme.typography.headlineMedium.copy(
                            fontWeight = FontWeight.Light,
                            fontFeatureSettings = "tnum",
                        ),
                        color = scheme.onSurface,
                    )
                    Text(
                        text = stringResource(R.string.fishing_stats_casts_total, snapshot.totalCasts),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_casts_detail,
                            snapshot.totalEscaped,
                            snapshot.totalTimeouts,
                            snapshot.totalEats,
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            Surface(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight(),
                shape = tileShape,
                color = tileBg,
                border = tileBorder,
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_kpi_duration_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = formatDuration(snapshot.totalDurationSecs),
                        style = MaterialTheme.typography.headlineMedium.copy(
                            fontWeight = FontWeight.Light,
                            fontFeatureSettings = "tnum",
                        ),
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.fishing_stats_active_days_sessions,
                            snapshot.activeDays,
                            snapshot.totalSessions,
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    val topFish = snapshot.speciesBreakdown.firstOrNull()
                    if (topFish != null) {
                        val tone = rarityTone(topFish.rarity)
                        Row(
                            modifier = Modifier
                                .clip(RoundedCornerShape(style.radii.segment))
                                .maaClickable(
                                    shape = RoundedCornerShape(style.radii.segment),
                                    onClick = { onSelectTopSpecies(topFish.name) },
                                )
                                .padding(vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(MaaDesignTokens.IconSize.dotSm)
                                    .clip(CircleShape)
                                    .background(tone.content),
                            )
                            Text(
                                text = topFish.name,
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f, fill = false),
                            )
                            Text(
                                text = "×${topFish.count}",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = accentText,
                            )
                        }
                    } else {
                        Text(
                            text = stringResource(R.string.fishing_stats_top_species_empty),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun RarityDistributionCard(snapshot: FishingLedgerSnapshot) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val isArc = MaaTheme.style.isArcFlatLedger
    val total = snapshot.totalCatches
    val segments = listOf(
        Triple(R.string.fishing_stats_rarity_gold, snapshot.goldRarityCatches, palette.warning),
        Triple(R.string.fishing_stats_rarity_purple, snapshot.purpleRarityCatches, palette.violet),
        Triple(R.string.fishing_stats_rarity_normal, snapshot.normalRarityCatches, palette.info),
        Triple(R.string.fishing_stats_rarity_unknown, snapshot.unknownRarityCatches, palette.neutral),
    )
    val content: @Composable androidx.compose.foundation.layout.ColumnScope.() -> Unit = {
        // 横向比例堆叠条
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .height(if (isArc) 6.dp else 12.dp)
                .clip(CircleShape)
                .background(scheme.surfaceVariant),
            horizontalArrangement = Arrangement.spacedBy(1.5.dp),
        ) {
            if (total > 0) {
                segments.forEach { (_, count, tone) ->
                    if (count > 0) {
                        Box(
                            modifier = Modifier
                                .weight(count.toFloat())
                                .fillMaxHeight()
                                .background(tone.content),
                        )
                    }
                }
            }
        }

        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            segments.chunked(2).forEach { pair ->
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    pair.forEach { (labelRes, count, tone) ->
                        val pct = calcSharePct(count, total)
                        Row(
                            modifier = Modifier.weight(1f),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(if (isArc) MaaDesignTokens.IconSize.dotSm else MaaDesignTokens.IconSize.dotMd)
                                    .clip(CircleShape)
                                    .background(tone.content),
                            )
                            Text(
                                text = stringResource(labelRes),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f),
                            )
                            Text(
                                text = "$count (${formatRate1(pct)}%)",
                                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                fontWeight = if (isArc) FontWeight.Medium else FontWeight.SemiBold,
                                color = scheme.onSurface,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }
        }

        if (snapshot.radiantCatches > 0 || snapshot.newCatches > 0) {
            Text(
                text = stringResource(
                    R.string.fishing_stats_rarity_extra_summary,
                    snapshot.radiantCatches,
                    snapshot.newCatches,
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }
    }

    if (isArc) {
        MaaFlatLedgerSection(
            title = stringResource(R.string.fishing_stats_rarity_title),
            showTopDivider = true,
            showBottomDivider = true,
            content = content,
        )
    } else {
        MaaCard(title = stringResource(R.string.fishing_stats_rarity_title), content = content)
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ProfitEstimateCard(
    estimate: FishProfitEstimate,
    weightPreset: StarWeightPreset,
    soupTier: SoupProficiencyTier,
    soupScope: SoupScope,
    radiantPolicy: RadiantPolicy,
    optionsExpanded: Boolean,
    onToggleOptions: () -> Unit,
    onSelectWeightPreset: (StarWeightPreset) -> Unit,
    onSelectSoupTier: (SoupProficiencyTier) -> Unit,
    onSelectSoupScope: (SoupScope) -> Unit,
    onSelectRadiantPolicy: (RadiantPolicy) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val radiantTone = radiantTone()
    val tileShape = RoundedCornerShape(style.radii.inner)

    MaaCard(
        title = stringResource(R.string.fishing_stats_profit_title),
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Box(
                    modifier = Modifier
                        .clip(RoundedCornerShape(4.dp))
                        .background(palette.info.container)
                        .padding(horizontal = 6.dp, vertical = 2.dp),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_profit_badge_estimate),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontSize = if (style.isArcFlatLedger) 12.sp else 10.sp,
                        ),
                        fontWeight = FontWeight.SemiBold,
                        color = palette.info.content,
                        maxLines = 1,
                    )
                }
                TextButton(
                    onClick = onToggleOptions,
                    contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.xs, vertical = 0.dp),
                ) {
                    Text(
                        text = stringResource(
                            if (optionsExpanded) {
                                R.string.fishing_stats_profit_options_toggle_hide
                            } else {
                                R.string.fishing_stats_profit_options_toggle_show
                            },
                        ),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        },
    ) {
        if (!estimate.hasPricedData) {
            Text(
                text = stringResource(R.string.fishing_stats_profit_empty_priced),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(IntrinsicSize.Max),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxHeight(),
                    shape = tileShape,
                    color = scheme.primaryContainer.copy(alpha = if (isDarkSurface()) 0.36f else 0.45f),
                    border = if (style.isArcFlatLedger) {
                        innerTileBorder()
                    } else {
                        BorderStroke(
                            width = MaaDesignTokens.Separator.thickness,
                            color = scheme.primary.copy(alpha = 0.35f),
                        )
                    },
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxsLg),
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_profit_main_label),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.primary,
                            maxLines = 1,
                        )
                        Row(
                            verticalAlignment = Alignment.Bottom,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = FishProfitEstimator.formatCoins(estimate.estimatedCoins),
                                style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                                color = scheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = stringResource(R.string.fishing_stats_profit_unit_coins),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                modifier = Modifier.padding(bottom = 3.dp),
                            )
                        }
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_profit_direct_sell_fmt,
                                FishProfitEstimator.formatCoins(estimate.directSellCoins),
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_profit_range_fmt,
                                FishProfitEstimator.formatCoinsRange(estimate.minCoins, estimate.maxCoins),
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }

                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxHeight(),
                    shape = tileShape,
                    color = innerTileContainerColor(),
                    border = innerTileBorder(),
                ) {
                    Column(
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxsLg),
                    ) {
                        Text(
                            text = stringResource(R.string.fishing_stats_profit_soup_title),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                        if (estimate.soupPotCount > 0) {
                            Text(
                                text = stringResource(
                                    R.string.fishing_stats_profit_soup_pots_fmt,
                                    estimate.soupPotCount,
                                    estimate.soupCookedFishCount,
                                    estimate.soupEligibleCount,
                                ),
                                style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.Bold,
                                color = scheme.onSurface,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = stringResource(
                                    R.string.fishing_stats_profit_soup_bonus_fmt,
                                    FishProfitEstimator.formatCoins(estimate.soupBonusCoins),
                                ),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.SemiBold,
                                color = palette.success.content,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        } else {
                            Text(
                                text = stringResource(R.string.fishing_stats_profit_soup_none),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        }

        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ProfitSummaryPill(
                text = stringResource(R.string.fishing_stats_profit_priced_pill_fmt, estimate.pricedCount),
                tone = palette.success,
            )
            if (estimate.unpricedCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(R.string.fishing_stats_profit_unpriced_pill_fmt, estimate.unpricedCount),
                    tone = palette.warning,
                )
            }
            if (estimate.excludedRadiantCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(
                        R.string.fishing_stats_profit_radiant_kept_pill_fmt,
                        estimate.excludedRadiantCount,
                    ),
                    tone = radiantTone,
                )
            }
            if (estimate.radiantSoldCount > 0) {
                ProfitSummaryPill(
                    text = stringResource(
                        R.string.fishing_stats_profit_radiant_sold_pill_fmt,
                        estimate.radiantSoldCount,
                    ),
                    tone = palette.violet,
                )
            }
        }

        AnimatedVisibility(visible = optionsExpanded) {
            Column(
                modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))
                Text(
                    text = stringResource(R.string.fishing_stats_profit_star_weights_label),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    StarWeightPreset.entries.forEach { preset ->
                        MaaChoiceChip(
                            label = stringResource(preset.labelRes),
                            selected = weightPreset == preset,
                            onClick = { onSelectWeightPreset(preset) },
                        )
                    }
                }

                Text(
                    text = stringResource(R.string.fishing_stats_profit_soup_tier_label),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    SoupProficiencyTier.entries.forEach { tier ->
                        MaaChoiceChip(
                            label = "${tier.multiplier}x",
                            selected = soupTier == tier,
                            onClick = { onSelectSoupTier(tier) },
                        )
                    }
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_soup_scope_normal),
                        selected = soupScope == SoupScope.NORMAL_ONLY,
                        onClick = { onSelectSoupScope(SoupScope.NORMAL_ONLY) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_soup_scope_all),
                        selected = soupScope == SoupScope.ALL_ELIGIBLE,
                        onClick = { onSelectSoupScope(SoupScope.ALL_ELIGIBLE) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_radiant_keep),
                        selected = radiantPolicy == RadiantPolicy.KEEP,
                        onClick = { onSelectRadiantPolicy(RadiantPolicy.KEEP) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fishing_stats_profit_radiant_sell3),
                        selected = radiantPolicy == RadiantPolicy.SELL_STAR3,
                        onClick = { onSelectRadiantPolicy(RadiantPolicy.SELL_STAR3) },
                    )
                }
            }
        }

        Text(
            text = stringResource(R.string.fishing_stats_profit_disclaimer),
            style = MaterialTheme.typography.labelSmall,
            color = scheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun ProfitSummaryPill(
    text: String,
    tone: MaaTone,
) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(5.dp))
            .background(tone.container)
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall.copy(
                fontSize = 10.sp,
                fontFeatureSettings = "tnum",
            ),
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
            maxLines = 1,
        )
    }
}

@Composable
private fun MonthlyCalendarCard(
    yearMonth: YearMonth,
    monthSnapshot: FishingLedgerSnapshot,
    todayKey: String,
    selectedDayKey: String?,
    onSelectDay: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val radiantColor = radiantTone().content

    val daysInMonth = yearMonth.lengthOfMonth()
    // ISO 周一=1..周日=7，leadingBlanks 范围 0..6
    val leadingBlanks = yearMonth.atDay(1).dayOfWeek.value - 1
    val totalCells = ((leadingBlanks + daysInMonth + 6) / 7) * 7
    val maxDayCatches = remember(monthSnapshot) {
        monthSnapshot.days.values.maxOfOrNull { it.catches }?.coerceAtLeast(1) ?: 1
    }
    val weekdayLabels = listOf(
        R.string.fishing_stats_calendar_weekday_mon,
        R.string.fishing_stats_calendar_weekday_tue,
        R.string.fishing_stats_calendar_weekday_wed,
        R.string.fishing_stats_calendar_weekday_thu,
        R.string.fishing_stats_calendar_weekday_fri,
        R.string.fishing_stats_calendar_weekday_sat,
        R.string.fishing_stats_calendar_weekday_sun,
    )

    MaaCard(
        title = stringResource(R.string.fishing_stats_calendar_title),
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(3.dp),
            ) {
                Text(
                    text = stringResource(R.string.fishing_stats_calendar_less),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                listOf(0f, 0.16f, 0.34f, 0.56f, 0.80f).forEach { alpha ->
                    Box(
                        modifier = Modifier
                            .size(9.dp)
                            .clip(RoundedCornerShape(2.dp))
                            .background(
                                if (alpha == 0f) innerTileContainerColor()
                                else scheme.primary.copy(alpha = alpha),
                            ),
                    )
                }
                Text(
                    text = stringResource(R.string.fishing_stats_calendar_more),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        },
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            weekdayLabels.forEach { res ->
                Text(
                    text = stringResource(res),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    textAlign = TextAlign.Center,
                    modifier = Modifier.weight(1f),
                )
            }
        }

        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
            for (rowStart in 0 until totalCells step 7) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    for (col in 0 until 7) {
                        val dayIndex = rowStart + col - leadingBlanks + 1
                        if (dayIndex !in 1..daysInMonth) {
                            Spacer(modifier = Modifier.weight(1f).aspectRatio(1f))
                        } else {
                            val date = yearMonth.atDay(dayIndex)
                            val dayKey = date.toString()
                            val summary = monthSnapshot.days[dayKey]
                            val catches = summary?.catches ?: 0
                            val ratio = if (catches > 0) catches.toFloat() / maxDayCatches.toFloat() else 0f
                            val heatAlpha = when {
                                catches <= 0 -> 0f
                                ratio <= 0.25f -> 0.16f
                                ratio <= 0.55f -> 0.32f
                                ratio <= 0.80f -> 0.52f
                                else -> 0.74f
                            }
                            val bgColor = if (heatAlpha == 0f) {
                                innerTileContainerColor()
                            } else {
                                scheme.primary.copy(alpha = heatAlpha)
                            }
                            val isSelected = dayKey == selectedDayKey
                            val isToday = dayKey == todayKey
                            val cellShape = RoundedCornerShape(style.radii.inner)
                            val textColor = when {
                                heatAlpha >= 0.52f -> scheme.onPrimary
                                catches > 0 -> scheme.onSurface
                                else -> scheme.onSurfaceVariant
                            }

                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .aspectRatio(1f)
                                    .clip(cellShape)
                                    .background(bgColor)
                                    .then(
                                        when {
                                            isSelected -> Modifier.border(2.dp, scheme.primary, cellShape)
                                            isToday -> Modifier.border(
                                                1.dp,
                                                scheme.primary.copy(alpha = 0.65f),
                                                cellShape,
                                            )
                                            else -> Modifier
                                        },
                                    )
                                    .maaClickable(shape = cellShape, onClick = { onSelectDay(dayKey) })
                                    .padding(vertical = 2.dp),
                                contentAlignment = Alignment.Center,
                            ) {
                                Column(
                                    horizontalAlignment = Alignment.CenterHorizontally,
                                    verticalArrangement = Arrangement.Center,
                                ) {
                                    Text(
                                        text = dayIndex.toString(),
                                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                        fontWeight = if (isSelected || isToday || catches > 0) {
                                            FontWeight.SemiBold
                                        } else {
                                            FontWeight.Normal
                                        },
                                        color = textColor,
                                        maxLines = 1,
                                    )
                                    if (catches > 0) {
                                        Text(
                                            text = catches.toString(),
                                            style = MaterialTheme.typography.labelSmall.copy(
                                                fontSize = 9.sp,
                                                lineHeight = 10.sp,
                                                fontFeatureSettings = "tnum",
                                            ),
                                            color = textColor.copy(alpha = 0.85f),
                                            maxLines = 1,
                                        )
                                    }
                                    if (summary != null &&
                                        (summary.goldRarityCatches > 0 ||
                                            summary.purpleRarityCatches > 0 ||
                                            summary.radiantCatches > 0)
                                    ) {
                                        Row(
                                            horizontalArrangement = Arrangement.spacedBy(2.dp),
                                            modifier = Modifier.padding(top = 1.dp),
                                        ) {
                                            if (summary.goldRarityCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(palette.warning.content),
                                                )
                                            }
                                            if (summary.purpleRarityCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(palette.violet.content),
                                                )
                                            }
                                            if (summary.radiantCatches > 0) {
                                                Box(
                                                    Modifier
                                                        .size(4.dp)
                                                        .clip(CircleShape)
                                                        .background(radiantColor),
                                                )
                                            }
                                        }
                                    }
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
private fun DailyTrendCard(
    yearMonth: YearMonth,
    monthSnapshot: FishingLedgerSnapshot,
    metric: TrendMetric,
    selectedDayKey: String?,
    onSelectMetric: (TrendMetric) -> Unit,
    onSelectDay: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val daysInMonth = yearMonth.lengthOfMonth()

    val values = remember(yearMonth, monthSnapshot, metric) {
        (1..daysInMonth).map { day ->
            val key = yearMonth.atDay(day).toString()
            val summary = monthSnapshot.days[key]
            val value = when (metric) {
                TrendMetric.CATCHES -> (summary?.catches ?: 0).toDouble()
                TrendMetric.RARE -> ((summary?.goldRarityCatches ?: 0) + (summary?.purpleRarityCatches ?: 0)).toDouble()
                TrendMetric.RATE -> summary?.estimatedCatchesPerHour ?: 0.0
                TrendMetric.DURATION -> ((summary?.durationSecs ?: 0L) / 60.0)
            }
            Triple(day, key, value)
        }
    }
    val maxVal = remember(values) { values.maxOfOrNull { it.third } ?: 0.0 }
    val barColor = when (metric) {
        TrendMetric.CATCHES -> scheme.primary
        TrendMetric.RARE -> palette.warning.content
        TrendMetric.RATE -> palette.success.content
        TrendMetric.DURATION -> palette.violet.content
    }

    // 底部明细条：优先展示当前选中日（若在本月），否则展示本月指标最高日
    val focusSummary: FishingDaySummary? = remember(monthSnapshot, selectedDayKey, values) {
        selectedDayKey?.let { monthSnapshot.days[it] }
            ?: values.maxByOrNull { it.third }?.takeIf { it.third > 0.0 }?.second?.let { monthSnapshot.days[it] }
    }

    MaaCard(title = stringResource(R.string.fishing_stats_trend_title)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            TrendMetric.entries.forEach { item ->
                MaaChoiceChip(
                    label = stringResource(item.labelRes),
                    selected = metric == item,
                    onClick = { onSelectMetric(item) },
                )
            }
        }

        if (maxVal <= 0.0) {
            Text(
                text = stringResource(R.string.fishing_stats_trend_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.md),
            )
        } else {
            val maxLabel = when (metric) {
                TrendMetric.CATCHES, TrendMetric.RARE -> maxVal.toInt().toString()
                TrendMetric.RATE, TrendMetric.DURATION -> formatRate1(maxVal)
            }
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                ) {
                    Text(
                        text = "MAX $maxLabel",
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                    )
                }
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(116.dp),
                ) {
                    // 参考虚底线（顶 / 中 / 底）
                    Column(
                        modifier = Modifier.fillMaxSize(),
                        verticalArrangement = Arrangement.SpaceBetween,
                    ) {
                        repeat(3) {
                            HorizontalDivider(
                                thickness = MaaDesignTokens.Separator.thickness,
                                color = scheme.outlineVariant.copy(alpha = 0.55f),
                            )
                        }
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxSize()
                            .padding(top = 4.dp),
                        horizontalArrangement = Arrangement.spacedBy(2.dp),
                        verticalAlignment = Alignment.Bottom,
                    ) {
                        values.forEach { (_, dayKey, value) ->
                            val fraction = (value / maxVal).toFloat().coerceIn(0f, 1f)
                            val isSelected = dayKey == selectedDayKey
                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight()
                                    .maaClickable(pressScale = false, onClick = { onSelectDay(dayKey) }),
                                contentAlignment = Alignment.BottomCenter,
                            ) {
                                if (value > 0.0) {
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .fillMaxHeight(fraction.coerceAtLeast(0.06f))
                                            .clip(RoundedCornerShape(topStart = 3.dp, topEnd = 3.dp))
                                            .background(
                                                if (isSelected) barColor else barColor.copy(alpha = 0.52f),
                                            ),
                                    )
                                } else if (isSelected) {
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .height(3.dp)
                                            .clip(CircleShape)
                                            .background(scheme.primary),
                                    )
                                }
                            }
                        }
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    listOf(1, 10, 20, daysInMonth).forEach { tick ->
                        Text(
                            text = tick.toString(),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
                focusSummary?.let { day ->
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(style.radii.inner),
                        color = innerTileContainerColor(),
                        border = innerTileBorder(),
                    ) {
                        Text(
                            text = stringResource(
                                R.string.fishing_stats_trend_day_summary,
                                day.dayKey,
                                day.catches,
                                day.goldRarityCatches + day.purpleRarityCatches,
                                formatRate1(day.estimatedCatchesPerHour),
                                formatDuration(day.durationSecs),
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurface,
                            modifier = Modifier.padding(
                                horizontal = MaaDesignTokens.Spacing.md,
                                vertical = MaaDesignTokens.Spacing.sm,
                            ),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun FishingModesCard(
    modeCompareSnapshot: FishingLedgerSnapshot,
    selectedMode: FishingMode?,
    onSelectMode: (FishingMode?) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val modeEntries = remember(modeCompareSnapshot) {
        modeCompareSnapshot.byMode.entries.sortedByDescending { it.value.catches }
    }
    val maxModeCatches = remember(modeEntries) {
        modeEntries.maxOfOrNull { it.value.catches }?.coerceAtLeast(1) ?: 1
    }

    MaaCard(title = stringResource(R.string.fishing_stats_modes_title)) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.fishing_stats_mode_all),
                selected = selectedMode == null,
                onClick = { onSelectMode(null) },
            )
            FishingMode.entries.forEach { mode ->
                val count = modeCompareSnapshot.byMode[mode]?.catches ?: 0
                val baseLabel = stringResource(modeLabelRes(mode))
                val chipLabel = if (count > 0) "$baseLabel ($count)" else baseLabel
                MaaChoiceChip(
                    label = chipLabel,
                    selected = selectedMode == mode,
                    onClick = { onSelectMode(mode) },
                )
            }
        }

        if (modeEntries.isEmpty()) {
            Text(
                text = stringResource(R.string.fishing_stats_mode_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                modeEntries.forEach { (mode, stats) ->
                    ModeCompareRow(
                        mode = mode,
                        stats = stats,
                        ratio = (stats.catches.toFloat() / maxModeCatches.toFloat()).coerceIn(0f, 1f),
                        selected = selectedMode == mode,
                        shapeRadius = style.radii.inner,
                        onClick = { onSelectMode(mode) },
                    )
                }
            }
        }
    }
}

@Composable
private fun ModeCompareRow(
    mode: FishingMode,
    stats: FishingModeStats,
    ratio: Float,
    selected: Boolean,
    shapeRadius: androidx.compose.ui.unit.Dp,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val shape = RoundedCornerShape(shapeRadius)
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = if (selected) scheme.primaryContainer.copy(alpha = 0.55f) else innerTileContainerColor(),
        border = if (selected) {
            BorderStroke(MaaDesignTokens.Border.selected, scheme.primary)
        } else {
            innerTileBorder()
        },
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(modeLabelRes(mode)),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    if (stats.goldRarityCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_rarity_gold_short),
                            count = stats.goldRarityCatches,
                            tone = palette.warning,
                        )
                    }
                    if (stats.purpleRarityCatches > 0) {
                        MiniCountPill(
                            label = stringResource(R.string.fishing_stats_rarity_purple_short),
                            count = stats.purpleRarityCatches,
                            tone = palette.violet,
                        )
                    }
                    Text(
                        text = "${stats.catches}${stringResource(R.string.fishing_stats_unit_fish)}",
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                    )
                }
            }
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(5.dp)
                    .clip(CircleShape)
                    .background(scheme.surfaceVariant),
            ) {
                if (ratio > 0f) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth(ratio.coerceAtLeast(0.03f))
                            .fillMaxHeight()
                            .clip(CircleShape)
                            .background(scheme.primary),
                    )
                }
            }
            Text(
                text = stringResource(
                    R.string.fishing_stats_mode_rate_meta,
                    formatRate2(stats.catchesPerMinute),
                    formatRate1(stats.estimatedCatchesPerHour),
                ),
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Medium,
                color = scheme.onSurface,
            )
            Text(
                text = stringResource(
                    R.string.fishing_stats_mode_meta,
                    stats.sessions,
                    formatDuration(stats.durationSecs),
                    formatRate1(stats.catchRatePct),
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun SpeciesLeaderboardCard(
    snapshot: FishingLedgerSnapshot,
    activeTab: SpeciesFilterTab,
    selectedSpecies: String?,
    expanded: Boolean,
    onSelectTab: (SpeciesFilterTab) -> Unit,
    onToggleSpecies: (String) -> Unit,
    onInspectSpecies: (String) -> Unit,
    onToggleExpand: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val radiantTone = radiantTone()

    val allRanked = remember(snapshot.speciesBreakdown) {
        snapshot.speciesBreakdown.sortedWith(
            compareBy<SpeciesStatItem> { it.rarity.sortRank }
                .thenByDescending { it.count }
                .thenByDescending { it.radiantCount }
                .thenBy { it.name },
        )
    }
    val tabCounts = remember(allRanked) {
        mapOf(
            SpeciesFilterTab.ALL to allRanked.size,
            SpeciesFilterTab.GOLD to allRanked.count { it.rarity == FishRarity.GOLD },
            SpeciesFilterTab.PURPLE to allRanked.count { it.rarity == FishRarity.PURPLE },
            SpeciesFilterTab.NORMAL to allRanked.count { it.rarity == FishRarity.NORMAL },
            SpeciesFilterTab.RADIANT to allRanked.count { it.radiantCount > 0 },
        )
    }
    val filtered = remember(allRanked, activeTab) {
        when (activeTab) {
            SpeciesFilterTab.ALL -> allRanked
            SpeciesFilterTab.GOLD -> allRanked.filter { it.rarity == FishRarity.GOLD }
            SpeciesFilterTab.PURPLE -> allRanked.filter { it.rarity == FishRarity.PURPLE }
            SpeciesFilterTab.NORMAL -> allRanked.filter { it.rarity == FishRarity.NORMAL }
            SpeciesFilterTab.RADIANT -> allRanked.filter { it.radiantCount > 0 }
        }
    }
    val visible = remember(filtered, expanded) {
        if (expanded || filtered.size <= INITIAL_SPECIES_LIMIT) filtered else filtered.take(INITIAL_SPECIES_LIMIT)
    }

    MaaCard(title = stringResource(R.string.fishing_stats_species_title)) {
        Text(
            text = stringResource(R.string.fishing_stats_species_tap_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
        RadiantNormalSplitBar(
            totalCatches = snapshot.totalCatches,
            radiantCatches = snapshot.radiantCatches,
        )
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            SpeciesFilterTab.entries.forEach { tab ->
                val count = tabCounts[tab] ?: 0
                val label = "${stringResource(tab.labelRes)} ($count)"
                MaaChoiceChip(
                    label = label,
                    selected = activeTab == tab,
                    onClick = { onSelectTab(tab) },
                )
            }
        }

        if (filtered.isEmpty()) {
            Text(
                text = stringResource(R.string.fishing_stats_species_empty),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.sm),
            )
        } else {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                visible.forEach { item ->
                    val isSelected = selectedSpecies == item.name
                    val tone = rarityTone(item.rarity)
                    val rowShape = RoundedCornerShape(style.radii.inner)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth()
                            .maaClickable(shape = rowShape, onClick = { onToggleSpecies(item.name) }),
                        shape = rowShape,
                        color = if (isSelected) {
                            scheme.primaryContainer.copy(alpha = 0.6f)
                        } else {
                            innerTileContainerColor()
                        },
                        border = if (isSelected) {
                            BorderStroke(MaaDesignTokens.Border.selected, scheme.primary)
                        } else {
                            innerTileBorder()
                        },
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(
                                    horizontal = MaaDesignTokens.Spacing.md,
                                    vertical = MaaDesignTokens.Spacing.sm,
                                ),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                        ) {
                            RarityMiniPill(rarity = item.rarity, tone = tone)
                            Column(
                                modifier = Modifier.weight(1f),
                                verticalArrangement = Arrangement.spacedBy(2.dp),
                            ) {
                                Row(
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                                ) {
                                    Text(
                                        text = item.name,
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = FontWeight.SemiBold,
                                        color = scheme.primary,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier
                                            .weight(1f, fill = false)
                                            .maaClickable(
                                                shape = RoundedCornerShape(4.dp),
                                                onClick = { onInspectSpecies(item.name) },
                                            ),
                                    )
                                    FishPriceInfoButton(onClick = { onInspectSpecies(item.name) })
                                    if (item.radiantCount > 0) {
                                        Row(
                                            modifier = Modifier
                                                .clip(RoundedCornerShape(4.dp))
                                                .background(radiantTone.container)
                                                .padding(horizontal = 5.dp, vertical = 1.dp),
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(2.dp),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Outlined.AutoAwesome,
                                                contentDescription = null,
                                                tint = radiantTone.content,
                                                modifier = Modifier.size(11.dp),
                                            )
                                            Text(
                                                text = "${stringResource(R.string.fishing_stats_radiant_label)}×${item.radiantCount}",
                                                style = MaterialTheme.typography.labelSmall.copy(
                                                    fontSize = 10.sp,
                                                    fontFeatureSettings = "tnum",
                                                ),
                                                fontWeight = FontWeight.SemiBold,
                                                color = radiantTone.content,
                                            )
                                        }
                                    }
                                }
                                Box(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .height(3.dp)
                                        .clip(CircleShape)
                                        .background(scheme.surfaceVariant),
                                ) {
                                    val barFraction = (item.sharePct / 100.0).toFloat().coerceIn(0.03f, 1f)
                                    Box(
                                        modifier = Modifier
                                            .fillMaxWidth(barFraction)
                                            .fillMaxHeight()
                                            .clip(CircleShape)
                                            .background(tone.content.copy(alpha = 0.85f)),
                                    )
                                }
                            }
                            Column(horizontalAlignment = Alignment.End) {
                                Text(
                                    text = "×${item.count}",
                                    style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = scheme.onSurface,
                                )
                                Text(
                                    text = "${formatRate1(item.sharePct)}%",
                                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                        }
                    }
                }
            }

            if (filtered.size > INITIAL_SPECIES_LIMIT) {
                MaaOutlinedButton(
                    onClick = onToggleExpand,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = if (expanded) {
                            stringResource(R.string.fishing_stats_species_collapse)
                        } else {
                            stringResource(R.string.fishing_stats_species_expand, filtered.size)
                        },
                    )
                }
            }
        }
    }
}

@Composable
private fun SessionsFeedCard(
    sessions: List<FishingSessionRecord>,
    dayHeaderKey: String?,
    isSessionRange: Boolean,
    selectedSessionId: String?,
    clearableDayKey: String?,
    hasFilters: Boolean,
    expanded: Boolean,
    profitEstimator: FishProfitEstimator,
    profitOptions: FishProfitOptions,
    onToggleExpand: () -> Unit,
    onRequestDeleteDay: (String) -> Unit,
    onSelectSession: (FishingSessionRecord) -> Unit,
    onSelectSpecies: (String) -> Unit,
    onResetFilters: () -> Unit,
) {
    val title = when {
        isSessionRange -> stringResource(R.string.fishing_stats_sessions_switch_title, sessions.size)
        dayHeaderKey != null -> stringResource(R.string.fishing_stats_sessions_day_title, dayHeaderKey)
        else -> stringResource(R.string.fishing_stats_sessions_title)
    }
    val visible = remember(sessions, expanded) {
        if (expanded || sessions.size <= INITIAL_SESSIONS_LIMIT) sessions else sessions.take(INITIAL_SESSIONS_LIMIT)
    }

    MaaCard(
        title = title,
        trailing = clearableDayKey?.let { dayKey ->
            {
                TextButton(
                    onClick = { onRequestDeleteDay(dayKey) },
                    contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm, vertical = 0.dp),
                ) {
                    Text(
                        text = stringResource(R.string.fishing_stats_clear_day),
                        color = MaterialTheme.colorScheme.error,
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        },
    ) {
        if (sessions.isEmpty()) {
            MaaEmptyState(
                icon = MaaIcons.History,
                title = stringResource(R.string.fishing_stats_filtered_empty_title),
                hint = stringResource(R.string.fishing_stats_filtered_empty_hint),
                modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.md),
                action = if (hasFilters) {
                    {
                        MaaOutlinedButton(onClick = onResetFilters) {
                            Text(stringResource(R.string.fishing_stats_reset_filters))
                        }
                    }
                } else {
                    null
                },
            )
        } else {
            Text(
                text = stringResource(R.string.fishing_stats_sessions_tap_hint),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                visible.forEach { session ->
                    val profitEstimate = remember(session, profitEstimator, profitOptions) {
                        profitEstimator.estimateSession(session, profitOptions)
                    }
                    SessionRecordTile(
                        session = session,
                        singleDayScope = dayHeaderKey != null,
                        selected = selectedSessionId != null && session.sessionId == selectedSessionId,
                        profitText = if (profitEstimate.hasPricedData) {
                            FishProfitEstimator.formatCoins(profitEstimate.estimatedCoins)
                        } else {
                            null
                        },
                        onInspectSession = { onSelectSession(session) },
                        onSelectSpecies = onSelectSpecies,
                    )
                }
            }
            if (sessions.size > INITIAL_SESSIONS_LIMIT) {
                MaaOutlinedButton(
                    onClick = onToggleExpand,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = if (expanded) {
                            stringResource(R.string.fishing_stats_sessions_collapse)
                        } else {
                            stringResource(
                                R.string.fishing_stats_sessions_expand,
                                sessions.size - INITIAL_SESSIONS_LIMIT,
                            )
                        },
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun SessionRecordTile(
    session: FishingSessionRecord,
    singleDayScope: Boolean,
    selected: Boolean,
    profitText: String?,
    onInspectSession: () -> Unit,
    onSelectSpecies: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val style = MaaTheme.style
    val shape = RoundedCornerShape(style.radii.inner)
    val (statusRes, statusTone) = when (session.status) {
        FishingSessionRecord.STATUS_RUNNING -> R.string.fishing_stats_session_status_running to palette.success
        FishingSessionRecord.STATUS_STOPPED -> R.string.fishing_stats_session_status_stopped to palette.warning
        FishingSessionRecord.STATUS_INTERRUPTED -> {
            val reasonRes = com.aliothmoon.maafw.stats.EatDiagnostics.resolveLabelRes(session.interruptReason)
                ?: when (session.interruptReason?.lowercase()) {
                    FishingSessionRecord.REASON_NO_CATCH_TIMEOUT -> R.string.fishing_stats_interrupt_no_catch_timeout
                    FishingSessionRecord.REASON_COAST_SEARCH_FAILED -> R.string.fishing_stats_interrupt_coast_search_failed
                    FishingSessionRecord.REASON_VISIT_RECOVERY_FAILED -> R.string.fishing_stats_interrupt_visit_recovery_failed
                    FishingSessionRecord.REASON_NETWORK_FATAL -> R.string.fishing_stats_interrupt_network_fatal
                    FishingSessionRecord.REASON_BAG_FULL -> R.string.fishing_stats_interrupt_bag_full
                    FishingSessionRecord.REASON_STAMINA_EMPTY -> R.string.fishing_stats_interrupt_stamina_empty
                    FishingSessionRecord.REASON_HUD_LOST -> R.string.fishing_stats_interrupt_hud_lost
                    else -> R.string.fishing_stats_session_status_interrupted
                }
            val tone = if (com.aliothmoon.maafw.stats.EatDiagnostics.isEatReason(session.interruptReason)) {
                palette.warning
            } else {
                palette.neutral
            }
            reasonRes to tone
        }
        else -> {
            val completedRes = if (session.rolloverSplit) {
                R.string.fishing_stats_session_status_rollover_split
            } else {
                R.string.fishing_stats_session_status_completed
            }
            completedRes to palette.info
        }
    }
    val fishList = remember(session.fishCounts, session.fishRarityHints) {
        session.fishCounts.entries
            .map { (name, count) ->
                Triple(name, count, FishRarityCatalog.resolveRarity(name, session.fishRarityHints[name]))
            }
            .sortedWith(compareBy<Triple<String, Int, FishRarity>> { it.third.sortRank }.thenByDescending { it.second })
    }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onInspectSession),
        shape = shape,
        color = if (selected) scheme.primaryContainer.copy(alpha = 0.28f) else innerTileContainerColor(),
        border = if (selected) {
            BorderStroke(1.5.dp, scheme.primary.copy(alpha = 0.72f))
        } else {
            innerTileBorder()
        },
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    modifier = Modifier.weight(1f),
                ) {
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(4.dp))
                            .background(scheme.primaryContainer)
                            .padding(horizontal = 6.dp, vertical = 2.dp),
                    ) {
                        Text(
                            text = stringResource(modeLabelRes(session.fishingMode)),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onPrimaryContainer,
                            maxLines = 1,
                        )
                    }
                    Text(
                        text = formatSessionTime(
                            startedAtMs = session.startedAtMs,
                            endedAtMs = session.endedAtMs,
                            rolloverSplit = session.rolloverSplit,
                            singleDay = singleDayScope,
                        ),
                        style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                    Box(
                        modifier = Modifier
                            .clip(RoundedCornerShape(4.dp))
                            .background(statusTone.container)
                            .padding(horizontal = 5.dp, vertical = 1.dp),
                    ) {
                        Text(
                            text = stringResource(statusRes),
                            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                            color = statusTone.content,
                            maxLines = 1,
                        )
                    }
                }
                Text(
                    text = formatDuration(session.durationSecs),
                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = "${session.catches} ${stringResource(R.string.fishing_stats_unit_fish)}",
                        style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.onSurface,
                    )
                    if (profitText != null) {
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(4.dp))
                                .background(palette.warning.container.copy(alpha = 0.75f))
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.fishing_stats_session_profit_inline, profitText),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                fontWeight = FontWeight.SemiBold,
                                color = palette.warning.content,
                                maxLines = 1,
                            )
                        }
                    }
                }
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_gold_short),
                        count = session.goldRarityCatches,
                        tone = palette.warning,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_purple_short),
                        count = session.purpleRarityCatches,
                        tone = palette.violet,
                    )
                    MiniCountPill(
                        label = stringResource(R.string.fishing_stats_rarity_normal_short),
                        count = session.normalRarityCatches,
                        tone = palette.info,
                    )
                }
            }

            val strategyBadges = remember(
                session.mode,
                session.targetQuality,
                session.patrolStrategy,
                session.castStrategy,
                session.lineModel,
            ) {
                com.aliothmoon.maafw.stats.FishingStrategyFormatter.buildBadges(session)
            }
            if (strategyBadges.isNotEmpty()) {
                val ctx = LocalContext.current
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    strategyBadges.forEach { badge ->
                        val bgColor = when {
                            badge.isFallback -> palette.warning.container.copy(alpha = 0.72f)
                            badge.isUnrecorded -> scheme.surfaceVariant.copy(alpha = 0.65f)
                            else -> scheme.secondaryContainer.copy(alpha = 0.65f)
                        }
                        val fgColor = when {
                            badge.isFallback -> palette.warning.content
                            badge.isUnrecorded -> scheme.onSurfaceVariant
                            else -> scheme.onSecondaryContainer
                        }
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(4.dp))
                                .background(bgColor)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = "${stringResource(badge.labelRes)}: ${badge.resolveValue(ctx)}",
                                style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                                color = fgColor,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(
                        R.string.fishing_stats_session_rate_line,
                        formatRate2(session.catchesPerMinute),
                        formatRate1(session.estimatedCatchesPerHour),
                        session.casts,
                        formatRate1(session.catchRatePct),
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = stringResource(
                            if (selected) {
                                R.string.fishing_stats_session_selected_badge
                            } else {
                                R.string.fishing_stats_session_inspect
                            },
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.primary,
                    )
                    if (!selected) {
                        Icon(
                            imageVector = MaaIcons.KeyboardArrowRight,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(14.dp),
                        )
                    }
                }
            }

            EatDiagnosticsAdviceBanner(session.interruptReason)

            if (fishList.isNotEmpty()) {
                val maxTags = 8
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    fishList.take(maxTags).forEach { (name, count, rarity) ->
                        val tone = rarityTone(rarity)
                        val tagShape = RoundedCornerShape(6.dp)
                        Row(
                            modifier = Modifier
                                .clip(tagShape)
                                .background(tone.container.copy(alpha = 0.65f))
                                .maaClickable(shape = tagShape, onClick = { onSelectSpecies(name) })
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(MaaDesignTokens.IconSize.dotSm)
                                    .clip(CircleShape)
                                    .background(tone.content),
                            )
                            Text(
                                text = "$name ×$count",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurface,
                                maxLines = 1,
                            )
                        }
                    }
                    if (fishList.size > maxTags) {
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(6.dp))
                                .background(scheme.surfaceVariant)
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                        ) {
                            Text(
                                text = "+${fishList.size - maxTags}",
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun RarityMiniPill(rarity: FishRarity, tone: MaaTone) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(4.dp))
            .background(tone.container)
            .padding(horizontal = 5.dp, vertical = 1.dp),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            text = stringResource(rarityShortRes(rarity)),
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            fontWeight = FontWeight.Bold,
            color = tone.content,
            maxLines = 1,
        )
    }
}

@Composable
private fun MiniCountPill(
    label: String,
    count: Int,
    tone: MaaTone,
) {
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(5.dp))
            .background(tone.container)
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            fontWeight = FontWeight.Bold,
            color = tone.content,
        )
        Text(
            text = count.toString(),
            style = MaterialTheme.typography.labelSmall.copy(
                fontSize = 10.sp,
                fontFeatureSettings = "tnum",
            ),
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
        )
    }
}

@Composable
private fun isDarkSurface(): Boolean =
    // 使用 onBackground 亮度判断明暗，兼容壁纸玻璃态下 background == Color.Transparent 的场景
    MaterialTheme.colorScheme.onBackground.luminance() > 0.5f

@Composable
private fun innerTileContainerColor(): Color {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    return when {
        scheme.isPureBlackSurface() -> scheme.surfaceContainer
        style.isArcFlatLedger -> scheme.surfaceContainer
        style.useTonalElevationOnly -> scheme.surfaceContainerLow
        else -> scheme.surfaceVariant.copy(alpha = if (isDarkSurface()) 0.45f else 0.65f)
    }
}

@Composable
private fun innerTileBorder(): BorderStroke? {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val isPureBlack = scheme.isPureBlackSurface()
    val isGlass = scheme.background == Color.Transparent
    return when {
        isPureBlack -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.6f))
        isGlass -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.45f))
        style.useTonalElevationOnly -> null
        else -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant)
    }
}

@Composable
private fun rarityTone(rarity: FishRarity): MaaTone {
    val palette = MaaTheme.palette
    return when (rarity) {
        FishRarity.GOLD -> palette.warning
        FishRarity.PURPLE -> palette.violet
        FishRarity.NORMAL -> palette.info
        FishRarity.UNKNOWN -> palette.neutral
    }
}

@Composable
private fun radiantTone(): MaaTone = if (isDarkSurface()) {
    MaaTone(content = Color(0xFFF472B6), container = Color(0xFF4C1D3A))
} else {
    MaaTone(content = Color(0xFFDB2777), container = Color(0xFFFCE7F3))
}

@StringRes
private fun rarityShortRes(rarity: FishRarity): Int = when (rarity) {
    FishRarity.GOLD -> R.string.fishing_stats_rarity_gold_short
    FishRarity.PURPLE -> R.string.fishing_stats_rarity_purple_short
    FishRarity.NORMAL -> R.string.fishing_stats_rarity_normal_short
    FishRarity.UNKNOWN -> R.string.fishing_stats_rarity_unknown_short
}

@StringRes
private fun modeLabelRes(mode: FishingMode): Int = when (mode) {
    FishingMode.COASTAL -> R.string.fishing_stats_mode_coastal
    FishingMode.RIVER -> R.string.fishing_stats_mode_river
    FishingMode.BAZAAR_BRIDGE -> R.string.fishing_stats_mode_bazaar_bridge
    FishingMode.POND -> R.string.fishing_stats_mode_pond
    FishingMode.SPOT -> R.string.fishing_stats_mode_spot
    FishingMode.ASSIST -> R.string.fishing_stats_mode_assist
}

@Composable
private fun formatDuration(durationSecs: Long): String {
    val safe = durationSecs.coerceAtLeast(0L)
    val hours = safe / 3600L
    val mins = (safe % 3600L) / 60L
    val secs = safe % 60L
    return when {
        hours > 0L -> stringResource(R.string.fishing_stats_duration_hm, hours.toInt(), mins.toInt())
        mins > 0L -> stringResource(R.string.fishing_stats_duration_m, mins.toInt())
        else -> stringResource(R.string.fishing_stats_duration_s, secs.toInt())
    }
}

private fun formatRate2(value: Double): String = String.format(Locale.US, "%.2f", value)

private fun formatRate1(value: Double): String = String.format(Locale.US, "%.1f", value)

private fun formatSessionTime(
    startedAtMs: Long,
    endedAtMs: Long? = null,
    rolloverSplit: Boolean = false,
    singleDay: Boolean,
): String {
    if (startedAtMs <= 0L) return "--:--"
    val zone = ZoneId.systemDefault()
    val startZdt = Instant.ofEpochMilli(startedAtMs).atZone(zone)
    val startText = (if (singleDay) TIME_ONLY_FMT else DATE_TIME_FMT).format(startZdt)
    if (rolloverSplit && endedAtMs != null && endedAtMs > startedAtMs) {
        val endText = TIME_ONLY_FMT.format(Instant.ofEpochMilli(endedAtMs).atZone(zone))
        return "$startText-$endText"
    }
    return startText
}

private fun parseYearMonthSafe(raw: String): YearMonth =
    runCatching { YearMonth.parse(raw) }.getOrElse {
        val today = LocalDate.now()
        YearMonth.of(today.year, today.month)
    }
