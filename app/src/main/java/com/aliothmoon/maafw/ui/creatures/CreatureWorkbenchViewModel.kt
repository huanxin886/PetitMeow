package com.aliothmoon.maafw.ui.creatures

import android.content.Context
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.creature.CreatureAreaFilter
import com.aliothmoon.maafw.creature.CreatureCatalogIndex
import com.aliothmoon.maafw.creature.CreatureCompanionScope
import com.aliothmoon.maafw.creature.CreatureExcludeState
import com.aliothmoon.maafw.creature.CreatureFarmingPlan
import com.aliothmoon.maafw.creature.CreatureFilterEngine
import com.aliothmoon.maafw.creature.CreatureFilterQuery
import com.aliothmoon.maafw.creature.CreatureMatchMode
import com.aliothmoon.maafw.creature.CreaturePlanComparison
import com.aliothmoon.maafw.creature.CreaturePlanSortMode
import com.aliothmoon.maafw.creature.CreaturePlannerEngine
import com.aliothmoon.maafw.creature.CreaturePoolSummary
import com.aliothmoon.maafw.creature.CreatureSeason
import com.aliothmoon.maafw.creature.CreatureSortMode
import com.aliothmoon.maafw.creature.CreatureStarseaScope
import com.aliothmoon.maafw.creature.CreatureTimeOfDay
import com.aliothmoon.maafw.creature.CreatureWeather
import com.aliothmoon.maafw.creature.GameClockEngine
import com.aliothmoon.maafw.creature.GameClockOverride
import com.aliothmoon.maafw.creature.GameClockSnapshot
import com.aliothmoon.maafw.creature.GameServerRegion
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.creature.PlannerConditionFilter
import com.aliothmoon.maafw.creature.PlannerTargetRegionGroup
import com.aliothmoon.maafw.creature.SunHoursConfig
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.AlbumHandbookGroup
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.ui.handbook.ClearableFilterSnapshot
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import java.time.ZoneId
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 生物工作台顶层双页签。 */
enum class CreatureWorkbenchTab {
    BROWSE,
    PLANNER,
}

/** 生物图鉴浏览视图布局。 */
enum class CreatureViewMode {
    GRID,
    LIST,
    ALBUM,
}

/** 生物工作台完整不可变 UI 状态快照。 */
data class CreatureWorkbenchUiState(
    val isLoading: Boolean = true,
    val activeTab: CreatureWorkbenchTab = CreatureWorkbenchTab.BROWSE,
    val viewMode: CreatureViewMode = CreatureViewMode.GRID,
    val accountId: String = "default",
    val languageTag: String = "zh-CN",
    val catalog: HarvestCatalog = HarvestCatalog.EMPTY,
    val starseaCatalog: StarseaCatalog? = null,
    val neighborCatalog: NeighborGiftCatalog? = null,
    val index: CreatureCatalogIndex = CreatureCatalogIndex.EMPTY,
    val collectedIds: Set<String> = emptySet(),
    val radiantIds: Set<String> = emptySet(),
    val progressLoaded: Boolean = false,
    // 游戏实时钟与模拟覆写
    val serverRegion: GameServerRegion = GameServerRegion.CN,
    val sunHours: SunHoursConfig = SunHoursConfig.DEFAULT,
    val clockOverride: GameClockOverride = GameClockOverride.NONE,
    val clock: GameClockSnapshot = GameClockEngine.snapshot(),
    // 图鉴浏览筛选（含清空原位撤销）
    val filterSnapshot: ClearableFilterSnapshot<CreatureFilterQuery> =
        ClearableFilterSnapshot(CreatureFilterQuery.DEFAULT),
    val visibleCreatures: List<HarvestSpeciesSpec> = emptyList(),
    val albumGroups: List<AlbumHandbookGroup> = emptyList(),
    val poolSummary: CreaturePoolSummary = CreaturePoolSummary(),
    val areaCounts: Map<CreatureAreaFilter, Int> = emptyMap(),
    val habitatOptions: List<String> = emptyList(),
    val inspectedCreatureId: String? = null,
    // 页头进度弹窗原位撤销态 (#1903)
    val progressUndoState: HandbookProgressUndoState = HandbookProgressUndoState.EMPTY,
    // 捕捉计划器状态
    val plannerQuery: String = "",
    val plannerCondition: PlannerConditionFilter = PlannerConditionFilter.EMPTY,
    val targetIds: List<String> = emptyList(),
    val matchedTargetIds: List<String> = emptyList(),
    val targetRegionGroups: List<PlannerTargetRegionGroup> = emptyList(),
    val unownedIds: List<String> = emptyList(),
    val filteredUnownedIds: List<String> = emptyList(),
    val ownedTargetIds: List<String> = emptyList(),
    val plannerCandidates: List<HarvestSpeciesSpec> = emptyList(),
    val companionScope: CreatureCompanionScope = CreatureCompanionScope.SAME_HABITAT,
    val planSortMode: CreaturePlanSortMode = CreaturePlanSortMode.COVERAGE,
    val onlyMissingCompanions: Boolean = false,
    val recommendedPlans: List<CreatureFarmingPlan> = emptyList(),
    val pinnedPlans: List<CreatureFarmingPlan> = emptyList(),
    val planComparison: CreaturePlanComparison = CreaturePlanComparison(),
    val currentScenarioPlan: CreatureFarmingPlan? = null,
) {
    val filters: CreatureFilterQuery get() = filterSnapshot.current
    val canUndoClearFilters: Boolean get() = filterSnapshot.canUndoClear
    val totalSpeciesCount: Int get() = catalog.species.size
    val collectedCount: Int get() = catalog.species.count { it.id in collectedIds }
    val inspectedCreature: HarvestSpeciesSpec? get() = inspectedCreatureId?.let { catalog.byId[it] }
    val currentScenarioPinned: Boolean
        get() = currentScenarioPlan != null && pinnedPlans.any { it.id == currentScenarioPlan.id }
    val canPinMorePlans: Boolean get() = pinnedPlans.size < CreaturePlannerEngine.MAX_PINNED_PLANS
    val plannerBadgeCount: Int get() = targetIds.size + pinnedPlans.size
    val hiddenTargetCount: Int get() = (targetIds.size - matchedTargetIds.size).coerceAtLeast(0)
}

/** 生物、星海与友邻静态 JSON 资产内存缓存，避免重复 IO。 */
internal object CreatureWorkbenchAssetCache {
    private const val STARSEA_ASSET_PATH = "data/starsea.json"

    @Volatile
    private var cachedStarsea: StarseaCatalog? = null

    @Volatile
    private var cachedNeighbor: NeighborGiftCatalog? = null

    fun loadAll(context: Context): Triple<HarvestCatalog, StarseaCatalog?, NeighborGiftCatalog?> {
        val appContext = context.applicationContext ?: context
        val harvest = AlbumProgressBus.catalog().takeIf { it.species.isNotEmpty() }
            ?: HarvestCatalog.cachedOrNull()?.takeIf { it.species.isNotEmpty() }
            ?: HarvestCatalog.fromAssets(appContext)
        val starsea = cachedStarsea ?: synchronized(this) {
            cachedStarsea ?: runCatching {
                appContext.assets.open(STARSEA_ASSET_PATH)
                    .bufferedReader(Charsets.UTF_8)
                    .use { StarseaCatalog.parse(it.readText()) }
            }.onFailure { err ->
                Timber.w(err, "Failed to load starsea catalog for CreatureWorkbench")
            }.getOrNull()?.also { cachedStarsea = it }
        }
        val neighbor = cachedNeighbor ?: synchronized(this) {
            cachedNeighbor ?: runCatching {
                NeighborGiftCatalog.fromAssets(appContext)
            }.onFailure { err ->
                Timber.w(err, "Failed to load neighbor catalog for CreatureWorkbench")
            }.getOrNull()?.also { cachedNeighbor = it }
        }
        return Triple(harvest, starsea, neighbor)
    }
}

/**
 * 独立生物百科与捕捉计划器工作台 ViewModel：
 * - 统一驱动图鉴浏览（拼音、多选/反选、清空原位撤销、实时钟、排除条件、多位友邻组合）
 *   与捕捉计划器（目标导入、伴生分析、最多 3 套方案钉选对比、推荐星屿跳转）；
 * - 只通过 [AlbumProgressBus] 既有公开接口读写生物收集态，严禁侵入或修改底层存储结构。
 */
class CreatureWorkbenchViewModel(
    initialTab: CreatureWorkbenchTab = CreatureWorkbenchTab.BROWSE,
    initialCreatureId: String? = null,
    private val clockNowProvider: () -> Long = System::currentTimeMillis,
    private val localZoneProvider: () -> ZoneId = ZoneId::systemDefault,
    private val enableAutoClockTicker: Boolean = true,
    private val onToggleCollectedStore: (String) -> Boolean = AlbumProgressBus::toggleCollected,
    private val onSetCollectedBatchStore: (Collection<String>, Boolean) -> Int = AlbumProgressBus::setCollectedBatch,
    private val currentCollectedIdsProvider: (() -> Set<String>)? = null,
) : ViewModel() {

    private val _uiState = MutableStateFlow(
        CreatureWorkbenchUiState(
            activeTab = initialTab,
            inspectedCreatureId = initialCreatureId,
            clock = GameClockEngine.snapshot(
                nowMs = clockNowProvider(),
                localZoneId = localZoneProvider(),
            ),
        ),
    )
    val uiState: StateFlow<CreatureWorkbenchUiState> = _uiState.asStateFlow()

    init {
        if (enableAutoClockTicker) {
            startClockTicker()
        }
    }

    /** 注入已加载的目录与账号上下文，并计算首屏全量派生状态。 */
    fun setCatalogs(
        harvest: HarvestCatalog,
        starsea: StarseaCatalog?,
        neighbor: NeighborGiftCatalog?,
        accountId: String,
        languageTag: String,
        collectedIds: Set<String>,
        radiantIds: Set<String> = emptySet(),
    ) {
        val index = CreatureCatalogIndex.build(
            catalog = harvest,
            starseaCatalog = starsea,
            neighborCatalog = neighbor,
        )
        _uiState.update { current ->
            var nextFilters = current.filters
            val initialId = current.inspectedCreatureId
            if (!initialId.isNullOrBlank()) {
                val target = harvest.byId[initialId]
                if (target != null && !CreatureFilterEngine.isInArea(target, nextFilters.area, index)) {
                    nextFilters = nextFilters.copy(area = CreatureFilterEngine.areaForCreature(target, index))
                }
            }
            recompute(
                current.copy(
                    isLoading = false,
                    accountId = accountId,
                    languageTag = languageTag,
                    catalog = harvest,
                    starseaCatalog = starsea,
                    neighborCatalog = neighbor,
                    index = index,
                    collectedIds = collectedIds,
                    radiantIds = radiantIds,
                    progressLoaded = true,
                    filterSnapshot = current.filterSnapshot.mutate(nextFilters),
                ),
            )
        }
    }

    /** 在 IO 线程懒加载目录资源。 */
    fun loadCatalogsFromContext(
        context: Context,
        accountId: String,
        languageTag: String,
        collectedIds: Set<String>,
        radiantIds: Set<String> = emptySet(),
    ) {
        if (!_uiState.value.isLoading && _uiState.value.catalog.species.isNotEmpty()) return
        viewModelScope.launch {
            val (harvest, starsea, neighbor) = withContext(MaaDispatchers.IO) {
                CreatureWorkbenchAssetCache.loadAll(context)
            }
            setCatalogs(
                harvest = harvest,
                starsea = starsea,
                neighbor = neighbor,
                accountId = accountId,
                languageTag = languageTag,
                collectedIds = collectedIds,
                radiantIds = radiantIds,
            )
        }
    }

    /** 响应外部账号切换、语言变化或 `AlbumProgressBus` 收集/焕彩态更新。 */
    fun syncContext(
        accountId: String,
        languageTag: String,
        collectedIds: Set<String>,
        radiantIds: Set<String> = _uiState.value.radiantIds,
    ) {
        val cur = _uiState.value
        val accountChanged = cur.accountId != accountId
        val collectedChanged = cur.collectedIds != collectedIds
        val radiantChanged = cur.radiantIds != radiantIds
        if (!accountChanged && !collectedChanged && !radiantChanged && cur.languageTag == languageTag) return

        val changedDiff = if (collectedChanged) {
            (cur.collectedIds - collectedIds) + (collectedIds - cur.collectedIds)
        } else {
            emptySet()
        }
        val nextUndoState = when {
            accountChanged -> HandbookProgressUndoState.EMPTY
            changedDiff.isNotEmpty() -> cur.progressUndoState.invalidateForExternalChange(changedDiff)
            else -> cur.progressUndoState
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    accountId = accountId,
                    languageTag = languageTag,
                    collectedIds = collectedIds,
                    radiantIds = radiantIds,
                    progressUndoState = nextUndoState,
                ),
            )
        }
    }

    fun selectTab(tab: CreatureWorkbenchTab) {
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun selectViewMode(mode: CreatureViewMode) {
        _uiState.update { it.copy(viewMode = mode) }
    }

    fun inspectCreature(creatureId: String?) {
        _uiState.update { it.copy(inspectedCreatureId = creatureId) }
    }

    // ---------- 游戏实时钟与模拟 ----------

    fun refreshClock() {
        _uiState.update { state ->
            val nextClock = GameClockEngine.snapshot(
                nowMs = clockNowProvider(),
                server = state.serverRegion,
                sunHours = state.sunHours,
                override = state.clockOverride,
                localZoneId = localZoneProvider(),
            )
            if (nextClock.effectiveSeason == state.clock.effectiveSeason &&
                nextClock.effectiveTimeOfDay == state.clock.effectiveTimeOfDay &&
                nextClock.effectiveWeather == state.clock.effectiveWeather &&
                nextClock.serverHour == state.clock.serverHour &&
                nextClock.serverMinute == state.clock.serverMinute
            ) {
                state
            } else {
                recompute(state.copy(clock = nextClock))
            }
        }
    }

    fun selectServerRegion(region: GameServerRegion) {
        _uiState.update { state ->
            val nextClock = GameClockEngine.snapshot(
                nowMs = clockNowProvider(),
                server = region,
                sunHours = state.sunHours,
                override = state.clockOverride,
                localZoneId = localZoneProvider(),
            )
            recompute(state.copy(serverRegion = region, clock = nextClock))
        }
    }

    fun updateClockOverride(override: GameClockOverride) {
        _uiState.update { state ->
            val nextClock = GameClockEngine.snapshot(
                nowMs = clockNowProvider(),
                server = state.serverRegion,
                sunHours = state.sunHours,
                override = override,
                localZoneId = localZoneProvider(),
            )
            recompute(state.copy(clockOverride = override, clock = nextClock))
        }
    }

    fun resetClockSimulation() {
        updateClockOverride(GameClockOverride.NONE)
    }

    // ---------- 图鉴浏览筛选与多选/反选/清空撤销 (#1897) ----------

    private fun updateFilters(transform: (CreatureFilterQuery) -> CreatureFilterQuery) {
        _uiState.update { state ->
            val nextQuery = transform(state.filters)
            recompute(state.copy(filterSnapshot = state.filterSnapshot.mutate(nextQuery)))
        }
    }

    fun updateSearchQuery(query: String) {
        updateFilters { it.copy(query = query) }
    }

    fun updateKindSelection(selection: HandbookMultiSelection<HarvestKind>) {
        updateFilters { current ->
            val allowedHabitats = CreatureFilterEngine.habitatsForKinds(
                catalog = _uiState.value.catalog,
                kinds = selection.included,
                excludedKinds = selection.excluded,
            ).toSet()
            current.copy(
                kinds = selection.included,
                excludedKinds = selection.excluded,
                habitats = current.habitats.filterTo(LinkedHashSet()) { it in allowedHabitats },
                excludedHabitats = current.excludedHabitats.filterTo(LinkedHashSet()) { it in allowedHabitats },
            )
        }
    }

    fun selectArea(area: CreatureAreaFilter) {
        updateFilters { current ->
            current.copy(
                area = area,
                starseaScope = if (area == CreatureAreaFilter.STARSEA) current.starseaScope else CreatureStarseaScope.ANY,
                starseaIsletId = if (area == CreatureAreaFilter.STARSEA) current.starseaIsletId else null,
            )
        }
    }

    fun selectStarseaScope(scope: CreatureStarseaScope) {
        updateFilters { current ->
            current.copy(
                starseaScope = scope,
                starseaIsletId = if (scope != CreatureStarseaScope.ANY) null else current.starseaIsletId,
            )
        }
    }

    fun selectStarseaIslet(isletId: String?) {
        updateFilters { current ->
            current.copy(
                starseaIsletId = isletId,
                starseaScope = if (!isletId.isNullOrBlank()) CreatureStarseaScope.ANY else current.starseaScope,
            )
        }
    }

    fun updateHabitatSelection(selection: HandbookMultiSelection<String>) {
        updateFilters { current ->
            current.copy(
                habitats = selection.included,
                excludedHabitats = selection.excluded,
            )
        }
    }

    fun updateRaritySelection(selection: HandbookMultiSelection<FishRarity>) {
        updateFilters { current ->
            current.copy(
                rarities = selection.included,
                excludedRarities = selection.excluded,
            )
        }
    }

    fun toggleRankFilter(rank: Int) {
        updateFilters { current ->
            val next = if (rank in current.ranks) current.ranks - rank else current.ranks + rank
            current.copy(ranks = next)
        }
    }

    fun selectCollectionFilter(filter: AlbumCollectionFilter) {
        updateFilters { it.copy(collectionFilter = filter) }
    }

    fun toggleAvailableNowOnly() {
        _uiState.update { state ->
            val current = state.filters
            val enable = !current.availableNowOnly
            val clearWeather = enable && state.clock.effectiveWeather != null
            val nextQuery = current.copy(
                availableNowOnly = enable,
                time = if (enable) null else current.time,
                timeMatchMode = if (enable) null else current.timeMatchMode,
                weather = if (clearWeather) null else current.weather,
                weatherMatchMode = if (clearWeather) null else current.weatherMatchMode,
            )
            recompute(state.copy(filterSnapshot = state.filterSnapshot.mutate(nextQuery)))
        }
    }

    fun toggleCurrentSeasonScope() {
        updateFilters { current ->
            val nextScope = !current.currentSeasonScope
            current.copy(
                currentSeasonScope = nextScope,
                season = if (nextScope) null else current.season,
            )
        }
    }

    /** 选择具体时段与匹配模式（明确区分「白天可遇」与「白天限定」）。 */
    fun selectTimeFilter(time: CreatureTimeOfDay?, mode: CreatureMatchMode = CreatureMatchMode.POOL) {
        updateFilters { current ->
            CreatureFilterEngine.selectTimeCondition(current, time).copy(
                availableNowOnly = false,
                timeMatchMode = if (time != null) mode else null,
            )
        }
    }

    /** 选择具体天气与匹配模式（明确区分「雪天可遇」与「雪天限定」）。 */
    fun selectWeatherFilter(weather: CreatureWeather?, mode: CreatureMatchMode = CreatureMatchMode.POOL) {
        updateFilters { current ->
            CreatureFilterEngine.selectWeatherCondition(current, weather).copy(
                weatherMatchMode = if (weather != null) mode else null,
            )
        }
    }

    fun selectSeasonFilter(season: CreatureSeason?, mode: CreatureMatchMode = CreatureMatchMode.POOL) {
        updateFilters { current ->
            CreatureFilterEngine.selectSeasonCondition(current, season).copy(
                currentSeasonScope = if (season != null) false else current.currentSeasonScope,
                seasonMatchMode = if (season != null) mode else null,
            )
        }
    }

    fun selectSortMode(sortMode: CreatureSortMode) {
        updateFilters { it.copy(sortBy = sortMode) }
    }

    fun toggleBrowseExcludeSeason(season: CreatureSeason) {
        updateFilters { CreatureFilterEngine.toggleExcludeSeason(it, season) }
    }

    fun toggleBrowseExcludeTime(time: CreatureTimeOfDay) {
        updateFilters { CreatureFilterEngine.toggleExcludeTime(it, time) }
    }

    fun toggleBrowseExcludeWeather(weather: CreatureWeather) {
        updateFilters { CreatureFilterEngine.toggleExcludeWeather(it, weather) }
    }

    fun clearBrowseExclusions() {
        updateFilters { it.copy(exclusions = CreatureExcludeState.EMPTY) }
    }

    fun toggleNeighborGiftReaction(
        neighborId: String,
        reaction: GiftReaction,
        exclude: Boolean = false,
    ) {
        updateFilters { current ->
            current.copy(
                neighborGiftFilter = current.neighborGiftFilter.toggleReaction(
                    neighborId = neighborId,
                    reaction = reaction,
                    exclude = exclude,
                ),
            )
        }
    }

    fun setNeighborGiftCombinator(combinator: MultiNeighborCombinator) {
        updateFilters { current ->
            current.copy(neighborGiftFilter = current.neighborGiftFilter.copy(combinator = combinator))
        }
    }

    fun removeNeighborGiftFilter(neighborId: String) {
        updateFilters { current ->
            current.copy(neighborGiftFilter = current.neighborGiftFilter.removeNeighbor(neighborId))
        }
    }

    fun clearNeighborGiftFilter() {
        updateFilters { it.copy(neighborGiftFilter = MultiNeighborGiftFilter.EMPTY) }
    }

    /** 清空全部图鉴筛选条件并保存原位撤销快照 (#1897)。 */
    fun clearAllFilters() {
        _uiState.update { state ->
            recompute(
                state.copy(
                    filterSnapshot = state.filterSnapshot.clearAll(CreatureFilterQuery.DEFAULT),
                ),
            )
        }
    }

    /** 原位撤销「清空筛选」，完整恢复清空前的全部条件 (#1897)。 */
    fun undoClearFilters() {
        _uiState.update { state ->
            recompute(state.copy(filterSnapshot = state.filterSnapshot.undoClear()))
        }
    }

    // ---------- 收集态直切 (#1902) 与页头进度明细批量/原位撤销 (#1903) ----------

    fun toggleCollected(speciesId: String) {
        val current = _uiState.value
        if (!current.catalog.byId.containsKey(speciesId)) return
        val nowCollected = onToggleCollectedStore(speciesId)
        val nextSet = if (nowCollected) {
            current.collectedIds + speciesId
        } else {
            current.collectedIds - speciesId
        }
        val nextUndo = current.progressUndoState.invalidateForExternalChange(setOf(speciesId))
        _uiState.update { state ->
            recompute(
                state.copy(
                    collectedIds = nextSet,
                    progressUndoState = nextUndo,
                ),
            )
        }
    }

    fun applyProgressBatch(
        targetKey: String,
        itemIds: List<String>,
        action: ProgressBatchAction,
    ) {
        val current = _uiState.value
        // 对齐 AlbumProgressStore.setCollectedBatch 的焕彩防误取消护栏：
        // 清空时先排除受保护的 radiantIds，避免乐观更新与落盘集合分叉导致下一帧 syncContext 误销撤销栈或永久失步。
        val mutableItemIds = itemIds.filter { id ->
            (current.catalog.byId.isEmpty() || current.catalog.byId.containsKey(id)) &&
                !(action == ProgressBatchAction.CLEAR_ALL && id in current.radiantIds)
        }
        if (mutableItemIds.isEmpty()) return

        val (candidateUndo, candidateCollected) = current.progressUndoState.recordOperation(
            targetKey = targetKey,
            itemIds = mutableItemIds,
            currentCollectedIds = current.collectedIds,
            action = action,
        )
        if (candidateCollected == current.collectedIds) return

        val toMarkTrue = candidateCollected - current.collectedIds
        val toMarkFalse = (current.collectedIds - candidateCollected) - current.radiantIds
        if (toMarkTrue.isEmpty() && toMarkFalse.isEmpty()) return

        val changedTrue = if (toMarkTrue.isNotEmpty()) onSetCollectedBatchStore(toMarkTrue, true) else 0
        val changedFalse = if (toMarkFalse.isNotEmpty()) onSetCollectedBatchStore(toMarkFalse, false) else 0
        if (changedTrue <= 0 && changedFalse <= 0) {
            val persisted = currentCollectedIdsProvider?.invoke()
            if (persisted != null && persisted != current.collectedIds) {
                val diff = (current.collectedIds - persisted) + (persisted - current.collectedIds)
                _uiState.update { state ->
                    recompute(
                        state.copy(
                            collectedIds = persisted,
                            progressUndoState = state.progressUndoState.invalidateForExternalChange(diff),
                        ),
                    )
                }
            }
            return
        }

        val actualCollected = currentCollectedIdsProvider?.invoke() ?: run {
            val next = LinkedHashSet(current.collectedIds)
            if (changedTrue > 0) next.addAll(toMarkTrue)
            if (changedFalse > 0) next.removeAll(toMarkFalse)
            next
        }
        val finalUndo = if (actualCollected == candidateCollected) {
            candidateUndo
        } else {
            val actualChangedIds = (current.collectedIds - actualCollected) + (actualCollected - current.collectedIds)
            val effectiveChanged = mutableItemIds.filter { it in actualChangedIds }
            if (effectiveChanged.isEmpty()) {
                current.progressUndoState
            } else {
                current.progressUndoState.recordOperation(
                    targetKey = targetKey,
                    itemIds = effectiveChanged,
                    currentCollectedIds = current.collectedIds,
                    action = action,
                ).first
            }
        }

        _uiState.update { state ->
            recompute(
                state.copy(
                    collectedIds = actualCollected,
                    progressUndoState = finalUndo,
                ),
            )
        }
    }

    fun undoProgressBatch(targetKey: String) {
        val current = _uiState.value
        val outcome = current.progressUndoState.undoOperation(
            targetKey = targetKey,
            currentCollectedIds = current.collectedIds,
        ) ?: return
        val (nextUndo, rawRestored) = outcome
        val toMarkTrue = rawRestored - current.collectedIds
        // 撤销恢复为未收集时同样排除受保护的 radiantIds，防止全选后新标焕彩的物种导致 UI 与磁盘失步。
        val toMarkFalse = (current.collectedIds - rawRestored) - current.radiantIds
        val changedTrue = if (toMarkTrue.isNotEmpty()) onSetCollectedBatchStore(toMarkTrue, true) else 0
        val changedFalse = if (toMarkFalse.isNotEmpty()) onSetCollectedBatchStore(toMarkFalse, false) else 0
        val actualRestored = currentCollectedIdsProvider?.invoke() ?: run {
            val next = LinkedHashSet(current.collectedIds)
            if (changedTrue > 0) next.addAll(toMarkTrue)
            if (changedFalse > 0) next.removeAll(toMarkFalse)
            next
        }

        _uiState.update { state ->
            recompute(
                state.copy(
                    collectedIds = actualRestored,
                    progressUndoState = nextUndo,
                ),
            )
        }
    }

    // ---------- 捕捉计划器 ----------

    fun updatePlannerQuery(query: String) {
        _uiState.update { recompute(it.copy(plannerQuery = query)) }
    }

    fun selectPlannerArea(area: CreatureAreaFilter) {
        _uiState.update { recompute(it.copy(plannerCondition = it.plannerCondition.copy(area = area))) }
    }

    fun selectPlannerSeason(season: CreatureSeason?) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val nextExcl = if (season != null) cur.exclusions.copy(seasons = cur.exclusions.seasons - season) else cur.exclusions
            recompute(state.copy(plannerCondition = cur.copy(season = season, exclusions = nextExcl)))
        }
    }

    fun selectPlannerTime(time: CreatureTimeOfDay?) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val nextExcl = if (time != null) cur.exclusions.copy(times = cur.exclusions.times - time) else cur.exclusions
            recompute(state.copy(plannerCondition = cur.copy(time = time, exclusions = nextExcl)))
        }
    }

    fun selectPlannerWeather(weather: CreatureWeather?) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val nextExcl = if (weather != null) cur.exclusions.copy(weathers = cur.exclusions.weathers - weather) else cur.exclusions
            recompute(state.copy(plannerCondition = cur.copy(weather = weather, exclusions = nextExcl)))
        }
    }

    fun togglePlannerExcludeSeason(season: CreatureSeason) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val adding = season !in cur.exclusions.seasons
            val nextSet = if (adding) cur.exclusions.seasons + season else cur.exclusions.seasons - season
            val nextSeason = if (adding && cur.season == season) null else cur.season
            recompute(
                state.copy(
                    plannerCondition = cur.copy(
                        season = nextSeason,
                        exclusions = cur.exclusions.copy(seasons = nextSet),
                    ),
                ),
            )
        }
    }

    fun togglePlannerExcludeTime(time: CreatureTimeOfDay) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val adding = time !in cur.exclusions.times
            val nextSet = if (adding) cur.exclusions.times + time else cur.exclusions.times - time
            val nextTime = if (adding && cur.time == time) null else cur.time
            recompute(
                state.copy(
                    plannerCondition = cur.copy(
                        time = nextTime,
                        exclusions = cur.exclusions.copy(times = nextSet),
                    ),
                ),
            )
        }
    }

    fun togglePlannerExcludeWeather(weather: CreatureWeather) {
        _uiState.update { state ->
            val cur = state.plannerCondition
            val adding = weather !in cur.exclusions.weathers
            val nextSet = if (adding) cur.exclusions.weathers + weather else cur.exclusions.weathers - weather
            val nextWeather = if (adding && cur.weather == weather) null else cur.weather
            recompute(
                state.copy(
                    plannerCondition = cur.copy(
                        weather = nextWeather,
                        exclusions = cur.exclusions.copy(weathers = nextSet),
                    ),
                ),
            )
        }
    }

    fun clearPlannerExclusions() {
        _uiState.update { state ->
            recompute(
                state.copy(
                    plannerCondition = state.plannerCondition.copy(exclusions = CreatureExcludeState.EMPTY),
                ),
            )
        }
    }

    fun toggleTarget(creatureId: String) {
        _uiState.update { state ->
            val next = if (creatureId in state.targetIds) {
                state.targetIds.filterNot { it == creatureId }
            } else if (state.catalog.byId.containsKey(creatureId)) {
                state.targetIds + creatureId
            } else {
                state.targetIds
            }
            recompute(state.copy(targetIds = next))
        }
    }

    fun addTargets(ids: Collection<String>) {
        if (ids.isEmpty()) return
        _uiState.update { state ->
            val existing = state.targetIds.toCollection(LinkedHashSet())
            val next = state.targetIds.toMutableList()
            for (id in ids) {
                if (id !in existing && state.catalog.byId.containsKey(id)) {
                    existing.add(id)
                    next.add(id)
                }
            }
            if (next.size == state.targetIds.size) state else recompute(state.copy(targetIds = next))
        }
    }

    fun removeTargets(ids: Collection<String>) {
        if (ids.isEmpty()) return
        val removing = ids.toSet()
        _uiState.update { state ->
            val next = state.targetIds.filterNot { it in removing }
            if (next.size == state.targetIds.size) state else recompute(state.copy(targetIds = next))
        }
    }

    fun clearTargets() {
        _uiState.update { recompute(it.copy(targetIds = emptyList())) }
    }

    fun openPlannerForCreature(creatureId: String) {
        addTargets(listOf(creatureId))
        _uiState.update { it.copy(inspectedCreatureId = null, activeTab = CreatureWorkbenchTab.PLANNER) }
    }

    fun selectCompanionScope(scope: CreatureCompanionScope) {
        _uiState.update { recompute(it.copy(companionScope = scope)) }
    }

    fun selectPlanSortMode(mode: CreaturePlanSortMode) {
        _uiState.update { recompute(it.copy(planSortMode = mode)) }
    }

    fun toggleOnlyMissingCompanions() {
        _uiState.update { it.copy(onlyMissingCompanions = !it.onlyMissingCompanions) }
    }

    fun togglePinPlan(plan: CreatureFarmingPlan) {
        _uiState.update { state ->
            val nextPinned = CreaturePlannerEngine.togglePinPlan(state.pinnedPlans, plan)
            recompute(state.copy(pinnedPlans = nextPinned))
        }
    }

    fun togglePinCurrentScenario() {
        val currentPlan = _uiState.value.currentScenarioPlan ?: return
        togglePinPlan(currentPlan)
    }

    fun clearPinnedPlans() {
        _uiState.update { recompute(it.copy(pinnedPlans = emptyList())) }
    }

    private fun startClockTicker() {
        viewModelScope.launch {
            while (isActive) {
                val now = clockNowProvider()
                val waitMs = GameClockEngine.delayUntilNextMinuteMs(now).coerceIn(1_000L, 60_000L)
                try {
                    delay(waitMs)
                } catch (e: CancellationException) {
                    throw e
                }
                refreshClock()
            }
        }
    }

    private fun recompute(state: CreatureWorkbenchUiState): CreatureWorkbenchUiState {
        val catalog = state.catalog
        if (catalog.species.isEmpty()) return state

        val filters = state.filters
        val collected = state.collectedIds
        val clock = state.clock
        val index = state.index

        val visible = CreatureFilterEngine.filter(
            catalog = catalog,
            query = filters,
            collectedIds = collected,
            clock = clock,
            index = index,
        )
        val summary = CreatureFilterEngine.summarize(visible, collected)
        val areaCounts = CreatureFilterEngine.countByArea(catalog, filters, collected, clock, index)
        val habitatOptions = CreatureFilterEngine.habitatsForKinds(
            catalog = catalog,
            kinds = filters.kinds,
            excludedKinds = filters.excludedKinds,
        )
        val albumGroups = CreatureFilterEngine.buildAlbumGroups(catalog, visible, collected)

        val matchedTargets = CreaturePlannerEngine.filterTargetIdsByConditions(
            targetIds = state.targetIds,
            catalog = catalog,
            conditionFilter = state.plannerCondition,
            index = index,
        )
        val selectedSpecs = matchedTargets.mapNotNull { catalog.byId[it] }
        val targetGroups = CreaturePlannerEngine.groupTargetsByRegion(selectedSpecs)
        val unownedIds = CreaturePlannerEngine.collectUnownedTargetIds(catalog, collected)
        val filteredUnownedIds = CreaturePlannerEngine.collectUnownedTargetIds(
            catalog = catalog,
            collectedIds = collected,
            conditionFilter = state.plannerCondition,
            index = index,
        )
        val ownedTargets = state.targetIds.filter { it in collected }

        val trimmedPlannerQuery = state.plannerQuery.trim()
        val candidatePool = if (trimmedPlannerQuery.isNotEmpty()) {
            catalog.species.filter { CreatureFilterEngine.matchesSearchQuery(it, trimmedPlannerQuery) }
        } else {
            catalog.species.filter { it.id !in collected && it.rank >= 2 }
        }
        val plannerCandidates = candidatePool
            .filter { CreaturePlannerEngine.matchesPlannerCondition(it, state.plannerCondition, index) }
            .take(12)

        val recommendedPlans = CreaturePlannerEngine.buildTargetPlans(
            catalog = catalog,
            targetIds = matchedTargets,
            collectedIds = collected,
            conditionFilter = state.plannerCondition,
            companionScope = state.companionScope,
            sortBy = state.planSortMode,
            index = index,
        )
        val livePinned = state.pinnedPlans.map { plan ->
            CreaturePlannerEngine.refreshPlanOwnedStats(plan, catalog, collected, matchedTargets)
        }
        val comparison = CreaturePlannerEngine.comparePlans(livePinned)
        val currentScenario = if (visible.isNotEmpty()) {
            CreaturePlannerEngine.buildPlanFromFilters(
                catalog = catalog,
                filters = filters,
                collectedIds = collected,
                targetIds = state.targetIds,
                clock = clock,
                index = index,
            )
        } else {
            null
        }

        return state.copy(
            visibleCreatures = visible,
            albumGroups = albumGroups,
            poolSummary = summary,
            areaCounts = areaCounts,
            habitatOptions = habitatOptions,
            matchedTargetIds = matchedTargets,
            targetRegionGroups = targetGroups,
            unownedIds = unownedIds,
            filteredUnownedIds = filteredUnownedIds,
            ownedTargetIds = ownedTargets,
            plannerCandidates = plannerCandidates,
            recommendedPlans = recommendedPlans,
            pinnedPlans = livePinned,
            planComparison = comparison,
            currentScenarioPlan = currentScenario,
        )
    }

    companion object {
        fun factory(
            initialTab: CreatureWorkbenchTab = CreatureWorkbenchTab.BROWSE,
            initialCreatureId: String? = null,
        ): ViewModelProvider.Factory = object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T =
                CreatureWorkbenchViewModel(
                    initialTab = initialTab,
                    initialCreatureId = initialCreatureId,
                    currentCollectedIdsProvider = { AlbumProgressBus.state.value.collectedIds },
                ) as T
        }
    }
}
