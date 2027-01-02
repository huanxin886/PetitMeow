package com.aliothmoon.maafw.ui.starsea

import androidx.lifecycle.ViewModel
import com.aliothmoon.maafw.living.AccountStarseaProgress
import com.aliothmoon.maafw.living.DreamcrownGuide
import com.aliothmoon.maafw.living.DreamcrownGuideNote
import com.aliothmoon.maafw.living.DreamcrownQuickFact
import com.aliothmoon.maafw.living.StarAnchorPlanner
import com.aliothmoon.maafw.living.StarAnchorPlanResult
import com.aliothmoon.maafw.living.StarAnchorTarget
import com.aliothmoon.maafw.living.StarAnchorTargetCategory
import com.aliothmoon.maafw.living.StarseaCatalog
import com.aliothmoon.maafw.living.StarseaIslet
import com.aliothmoon.maafw.living.StarseaProgressStore
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

/** 星海工作台四大功能页签。 */
enum class StarseaTab {
    ISLETS,
    CHESTS,
    PLANNER,
    DREAMCROWN,
}

/** 丰饶宝箱创想卡视图条目（覆盖 35 座含宝箱星屿，其中 32 座含创想卡、3 座沐雪季岛不含创想卡）。 */
data class StarseaChestEntry(
    val islet: StarseaIslet,
    val cardName: String?,
    val opened: Boolean,
)

/** 丰饶宝箱筛选模式。 */
enum class StarseaChestFilterMode {
    ALL,
    UNOPENED,
    OPENED,
}

/** 星海工作台完整 UI 状态快照。 */
data class StarseaWorkbenchUiState(
    val isLoading: Boolean = true,
    val activeTab: StarseaTab = StarseaTab.ISLETS,
    val accountId: String = "default",
    val languageTag: String = "zh-CN",
    val catalog: StarseaCatalog? = null,
    val harvestCatalog: HarvestCatalog? = null,
    val progress: AccountStarseaProgress = AccountStarseaProgress(accountId = "default"),
    val collectedCreatureIds: Set<String>? = null,
    // 星屿图鉴页签状态
    val selectedRegionId: String? = null,
    val isletQuery: String = "",
    val unopenedChestOnly: Boolean = false,
    val hasCardOnly: Boolean = false,
    val unvisitedOnly: Boolean = false,
    val visibleIslets: List<StarseaIslet> = emptyList(),
    val inspectedIsletId: String? = null,
    // 丰饶宝箱页签状态
    val chestQuery: String = "",
    val chestRegionId: String? = null,
    val chestFilterMode: StarseaChestFilterMode = StarseaChestFilterMode.ALL,
    val visibleChests: List<StarseaChestEntry> = emptyList(),
    // 星锚规划页签状态 (#1874)
    val plannerCategory: StarAnchorTargetCategory? = null,
    val plannerQuery: String = "",
    val plannerUncollectedOnly: Boolean = true,
    val plannerRegionId: String? = null,
    val selectedTargetKeys: Set<String> = emptySet(),
    val allPlannerTargets: List<StarAnchorTarget> = emptyList(),
    val filteredPlannerTargets: List<StarAnchorTarget> = emptyList(),
    val plannerResult: StarAnchorPlanResult = StarAnchorPlanResult(emptyList(), emptyList(), emptyList()),
    // 梦冠攻略页签状态
    val dreamcrownQuery: String = "",
    val dreamcrownNotes: List<DreamcrownGuideNote> = emptyList(),
    val dreamcrownQuickFact: DreamcrownQuickFact = DreamcrownGuide.quickFact("zh-CN"),
    val progressUndoState: HandbookProgressUndoState = HandbookProgressUndoState.EMPTY,
    val storageErrorMessage: String? = null,
) {
    val visitedCount: Int get() = catalog?.islets?.count { it.id in progress.visitedIsletIds } ?: 0
    val totalIsletCount: Int get() = catalog?.islets?.size ?: 0
    val openedChestCount: Int get() = catalog?.chestIsletIds?.count { it in progress.openedChestIsletIds } ?: 0
    val totalChestCount: Int get() = catalog?.chestIsletIds?.size ?: 0
    val openedCardCount: Int
        get() = StarseaCatalog.CHEST_CARD_BY_ISLET_ID.keys.count { it in progress.openedChestIsletIds }
    val totalCardCount: Int get() = StarseaCatalog.CHEST_CARD_BY_ISLET_ID.size
    val inspectedIslet: StarseaIslet? get() = inspectedIsletId?.let { catalog?.isletById?.get(it) }
}

/**
 * 星海工作台 ViewModel：
 * 统一管理星屿图鉴检索、32 张丰饶宝箱创想卡进度、星锚规划（#1874）与梦冠攻略状态。
 */
class StarseaWorkbenchViewModel(
    private val progressStore: StarseaProgressStore,
    private val textMatcher: (candidate: String, query: String) -> Boolean = StarAnchorPlanner::defaultTextMatcher,
    initialTab: StarseaTab = StarseaTab.ISLETS,
    initialIsletId: String? = null,
) : ViewModel() {

    private val progressUndoByAccount = LinkedHashMap<String, HandbookProgressUndoState>()

    private val _uiState = MutableStateFlow(
        StarseaWorkbenchUiState(
            activeTab = initialTab,
            inspectedIsletId = initialIsletId,
        ),
    )
    val uiState: StateFlow<StarseaWorkbenchUiState> = _uiState.asStateFlow()

    /** 注入异步加载完成的星海与生物目录并立刻派生首屏结果。 */
    fun setCatalogs(
        starsea: StarseaCatalog,
        harvest: HarvestCatalog?,
        accountId: String,
        languageTag: String,
        collectedCreatureIds: Set<String>?,
    ) {
        val loadedProgress = progressStore.load(accountId)
        _uiState.update { cur ->
            recompute(
                cur.copy(
                    isLoading = false,
                    accountId = accountId,
                    languageTag = languageTag,
                    catalog = starsea,
                    harvestCatalog = harvest,
                    progress = loadedProgress,
                    collectedCreatureIds = collectedCreatureIds,
                    progressUndoState = progressUndoByAccount[accountId] ?: HandbookProgressUndoState.EMPTY,
                ),
            )
        }
    }

    /** 响应多账号切换或图鉴收集进度变化。 */
    fun syncContext(
        accountId: String,
        languageTag: String,
        collectedCreatureIds: Set<String>?,
    ) {
        val cur = _uiState.value
        val accountChanged = cur.accountId != accountId
        if (!accountChanged &&
            cur.languageTag == languageTag &&
            cur.collectedCreatureIds == collectedCreatureIds
        ) {
            return
        }
        val nextProgress = if (accountChanged) progressStore.load(accountId) else cur.progress
        _uiState.update { state ->
            recompute(
                state.copy(
                    accountId = accountId,
                    languageTag = languageTag,
                    progress = nextProgress,
                    collectedCreatureIds = collectedCreatureIds,
                    progressUndoState = progressUndoByAccount[accountId] ?: HandbookProgressUndoState.EMPTY,
                ),
            )
        }
    }

    fun selectTab(tab: StarseaTab) {
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun selectRegion(regionId: String?) {
        _uiState.update { recompute(it.copy(selectedRegionId = regionId)) }
    }

    fun updateIsletQuery(query: String) {
        _uiState.update { recompute(it.copy(isletQuery = query)) }
    }

    fun toggleUnopenedChestOnly() {
        _uiState.update { recompute(it.copy(unopenedChestOnly = !it.unopenedChestOnly)) }
    }

    fun toggleHasCardOnly() {
        _uiState.update { recompute(it.copy(hasCardOnly = !it.hasCardOnly)) }
    }

    fun toggleUnvisitedOnly() {
        _uiState.update { recompute(it.copy(unvisitedOnly = !it.unvisitedOnly)) }
    }

    fun inspectIslet(isletId: String?) {
        _uiState.update { it.copy(inspectedIsletId = isletId) }
    }

    fun toggleVisited(isletId: String) {
        val accountId = _uiState.value.accountId
        val result = progressStore.toggleVisited(accountId, isletId)
        val nextUndo = if (result.writeResult.ok) {
            (progressUndoByAccount[accountId] ?: HandbookProgressUndoState.EMPTY)
                .invalidateForExternalChange(setOf(isletId))
                .also { progressUndoByAccount[accountId] = it }
        } else {
            progressUndoByAccount[accountId] ?: HandbookProgressUndoState.EMPTY
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    progress = result.state,
                    progressUndoState = nextUndo,
                    storageErrorMessage = result.writeResult.errorMessage.takeIf { !result.writeResult.ok },
                ),
            )
        }
    }

    fun batchSetVisibleVisited(visited: Boolean) {
        val cur = _uiState.value
        val ids = cur.visibleIslets.map { it.id }
        if (ids.isEmpty()) return
        val result = progressStore.batchSetVisited(cur.accountId, ids, visited)
        val nextUndo = if (result.writeResult.ok) {
            (progressUndoByAccount[cur.accountId] ?: HandbookProgressUndoState.EMPTY)
                .invalidateForExternalChange(ids.toSet())
                .also { progressUndoByAccount[cur.accountId] = it }
        } else {
            progressUndoByAccount[cur.accountId] ?: HandbookProgressUndoState.EMPTY
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    progress = result.state,
                    progressUndoState = nextUndo,
                    storageErrorMessage = result.writeResult.errorMessage.takeIf { !result.writeResult.ok },
                ),
            )
        }
    }

    /** 页头进度明细弹窗批量全选/清空已到访星屿，保留按账号隔离的原位撤销与重叠失效保护（#1903）。 */
    fun applyVisitedProgressBatch(targetKey: String, itemIds: List<String>, action: ProgressBatchAction) {
        val cur = _uiState.value
        val acct = cur.accountId
        val currentVisited = cur.progress.visitedIsletIds
        val prevUndo = progressUndoByAccount[acct] ?: HandbookProgressUndoState.EMPTY
        val (nextUndo, nextVisited) = prevUndo.recordOperation(
            targetKey = targetKey,
            itemIds = itemIds,
            currentCollectedIds = currentVisited,
            action = action,
        )
        if (nextVisited == currentVisited) return
        val delta = LinkedHashMap<String, Boolean>()
        for (id in nextVisited - currentVisited) delta[id] = true
        for (id in currentVisited - nextVisited) delta[id] = false
        if (delta.isEmpty()) return
        val res = progressStore.applyVisitedStates(acct, delta)
        val finalUndo = if (res.writeResult.ok) {
            nextUndo.also { progressUndoByAccount[acct] = it }
        } else {
            prevUndo
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    progress = res.state,
                    progressUndoState = finalUndo,
                    storageErrorMessage = res.writeResult.errorMessage.takeIf { !res.writeResult.ok },
                ),
            )
        }
    }

    /** 原位撤销指定分组或整本的星屿到访批操作（#1903）。 */
    fun undoVisitedProgressBatch(targetKey: String) {
        val cur = _uiState.value
        val acct = cur.accountId
        val prevUndo = progressUndoByAccount[acct] ?: return
        val currentVisited = cur.progress.visitedIsletIds
        val outcome = prevUndo.undoOperation(targetKey, currentVisited) ?: return
        val (nextUndo, restoredVisited) = outcome
        val delta = LinkedHashMap<String, Boolean>()
        for (id in restoredVisited - currentVisited) delta[id] = true
        for (id in currentVisited - restoredVisited) delta[id] = false
        val res = progressStore.applyVisitedStates(acct, delta)
        val finalUndo = if (res.writeResult.ok) {
            nextUndo.also { progressUndoByAccount[acct] = it }
        } else {
            prevUndo
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    progress = res.state,
                    progressUndoState = finalUndo,
                    storageErrorMessage = res.writeResult.errorMessage.takeIf { !res.writeResult.ok },
                ),
            )
        }
    }

    fun toggleChestOpened(isletId: String) {
        val cur = _uiState.value
        if (cur.catalog?.hasChest(isletId) == false) return
        val result = progressStore.toggleChestOpened(cur.accountId, isletId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    progress = result.state,
                    storageErrorMessage = result.writeResult.errorMessage.takeIf { !result.writeResult.ok },
                ),
            )
        }
    }

    // ---- 丰饶宝箱页签操作 ----

    fun updateChestQuery(query: String) {
        _uiState.update { recompute(it.copy(chestQuery = query)) }
    }

    fun selectChestRegion(regionId: String?) {
        _uiState.update { recompute(it.copy(chestRegionId = regionId)) }
    }

    fun selectChestFilterMode(mode: StarseaChestFilterMode) {
        _uiState.update { recompute(it.copy(chestFilterMode = mode)) }
    }

    // ---- 星锚规划页签操作 (#1874) ----

    fun selectPlannerCategory(category: StarAnchorTargetCategory?) {
        _uiState.update { recompute(it.copy(plannerCategory = category)) }
    }

    fun updatePlannerQuery(query: String) {
        _uiState.update { recompute(it.copy(plannerQuery = query)) }
    }

    fun togglePlannerUncollectedOnly() {
        _uiState.update { recompute(it.copy(plannerUncollectedOnly = !it.plannerUncollectedOnly)) }
    }

    fun selectPlannerRegion(regionId: String?) {
        _uiState.update { recompute(it.copy(plannerRegionId = regionId)) }
    }

    fun togglePlannerTarget(targetKey: String) {
        _uiState.update { state ->
            val next = LinkedHashSet(state.selectedTargetKeys)
            if (!next.remove(targetKey)) {
                next.add(targetKey)
            }
            recompute(state.copy(selectedTargetKeys = next))
        }
    }

    fun clearPlannerTargets() {
        _uiState.update { recompute(it.copy(selectedTargetKeys = emptySet())) }
    }

    // ---- 梦冠攻略页签操作 ----

    fun updateDreamcrownQuery(query: String) {
        _uiState.update { recompute(it.copy(dreamcrownQuery = query)) }
    }

    fun clearStorageError() {
        _uiState.update { it.copy(storageErrorMessage = null) }
    }

    /** 相似星屿：按共享生物数量降序返回最多 6 座，用于星屿详情内跳转。 */
    fun similarIsletsOf(islet: StarseaIslet): List<Pair<StarseaIslet, Int>> {
        val catalog = _uiState.value.catalog ?: return emptyList()
        val myIds = creatureIdsOf(islet)
        if (myIds.isEmpty()) return emptyList()
        return catalog.islets
            .asSequence()
            .filter { it.id != islet.id }
            .map { candidate ->
                val common = creatureIdsOf(candidate).count { it in myIds }
                candidate to common
            }
            .filter { it.second > 0 }
            .sortedByDescending { it.second }
            .take(6)
            .toList()
    }

    /** 统计单座星屿已收集与总生物数；未同步图鉴记录时已收集数返回 null。 */
    fun creatureProgressOf(islet: StarseaIslet): Pair<Int?, Int> {
        val ids = creatureIdsOf(islet)
        val collected = _uiState.value.collectedCreatureIds
        val caught = collected?.let { set -> ids.count { it in set } }
        return caught to ids.size
    }

    private fun creatureIdsOf(islet: StarseaIslet): Set<String> {
        val ids = LinkedHashSet<String>()
        islet.creatures.fish.forEach { ids.add(it.toString()) }
        islet.creatures.shore.forEach { ids.add(it.toString()) }
        islet.creatures.insects.forEach { ids.add(it.toString()) }
        return ids
    }

    private fun recompute(state: StarseaWorkbenchUiState): StarseaWorkbenchUiState {
        val dreamcrownNotes = DreamcrownGuide.searchNotes(
            query = state.dreamcrownQuery,
            languageTag = state.languageTag,
            textMatcher = textMatcher,
        )
        val quickFact = DreamcrownGuide.quickFact(state.languageTag)
        val starsea = state.catalog ?: return state.copy(
            dreamcrownNotes = dreamcrownNotes,
            dreamcrownQuickFact = quickFact,
        )

        val openedChests = state.progress.openedChestIsletIds
        val visitedIslets = state.progress.visitedIsletIds

        // 1. 星屿列表筛选（覆盖岛名、生物名、特产名、32 张创想卡名）
        val query = state.isletQuery.trim()
        val visibleIslets = starsea.islets.filter { islet ->
            val effectiveRegion = islet.region ?: StarseaCatalog.ENCOUNTER_REGION_ID
            if (state.selectedRegionId != null && effectiveRegion != state.selectedRegionId) return@filter false
            if (state.unopenedChestOnly && (!starsea.hasChest(islet.id) || islet.id in openedChests)) return@filter false
            if (state.hasCardOnly && starsea.getIsletChestCard(islet.id) == null) return@filter false
            if (state.unvisitedOnly && islet.id in visitedIslets) return@filter false
            if (query.isEmpty()) return@filter true
            matchesIsletQuery(islet, starsea, state.harvestCatalog, query)
        }

        // 2. 丰饶宝箱 32 卡 + 3 无卡宝箱筛选
        val chestQuery = state.chestQuery.trim()
        val visibleChests = starsea.islets
            .asSequence()
            .filter { starsea.hasChest(it.id) }
            .filter { state.chestRegionId == null || it.region == state.chestRegionId }
            .map { islet ->
                StarseaChestEntry(
                    islet = islet,
                    cardName = starsea.getIsletChestCard(islet.id),
                    opened = islet.id in openedChests,
                )
            }
            .filter { entry ->
                when (state.chestFilterMode) {
                    StarseaChestFilterMode.ALL -> true
                    StarseaChestFilterMode.UNOPENED -> !entry.opened
                    StarseaChestFilterMode.OPENED -> entry.opened
                }
            }
            .filter { entry ->
                if (chestQuery.isEmpty()) return@filter true
                (entry.cardName != null && textMatcher(entry.cardName, chestQuery)) ||
                    entry.islet.names.values.any { textMatcher(it, chestQuery) }
            }
            .sortedWith(
                compareBy<StarseaChestEntry> { it.cardName == null }
                    .thenBy { it.opened }
                    .thenBy { it.islet.region.orEmpty() }
                    .thenBy { it.islet.id },
            )
            .toList()

        // 3. 星锚规划目标与推荐 (#1874)
        val allTargets = StarAnchorPlanner.buildTargetCatalog(
            starsea = starsea,
            harvestCatalog = state.harvestCatalog,
            languageTag = state.languageTag,
            collectedCreatureIds = state.collectedCreatureIds,
            openedChestIsletIds = openedChests,
            includeEncounter = false,
        )
        val filteredTargets = StarAnchorPlanner.filterTargets(
            targets = allTargets,
            category = state.plannerCategory,
            query = state.plannerQuery,
            uncollectedOnly = state.plannerUncollectedOnly,
            textMatcher = textMatcher,
        )
        val plannerResult = StarAnchorPlanner.recommendIslets(
            starsea = starsea,
            selectedTargetKeys = state.selectedTargetKeys,
            harvestCatalog = state.harvestCatalog,
            languageTag = state.languageTag,
            regionFilter = state.plannerRegionId,
            collectedCreatureIds = state.collectedCreatureIds,
            openedChestIsletIds = openedChests,
            visitedIsletIds = visitedIslets,
            includeEncounter = false,
        )

        return state.copy(
            visibleIslets = visibleIslets,
            visibleChests = visibleChests,
            allPlannerTargets = allTargets,
            filteredPlannerTargets = filteredTargets,
            plannerResult = plannerResult,
            dreamcrownNotes = dreamcrownNotes,
            dreamcrownQuickFact = quickFact,
        )
    }

    private fun matchesIsletQuery(
        islet: StarseaIslet,
        starsea: StarseaCatalog,
        harvest: HarvestCatalog?,
        query: String,
    ): Boolean {
        if (islet.names.values.any { textMatcher(it, query) }) return true
        val card = starsea.getIsletChestCard(islet.id)
        if (card != null && textMatcher(card, query)) return true
        if (islet.specialties.any { spec ->
                starsea.items[spec.itemId.toString()]?.values?.any { textMatcher(it, query) } == true
            }
        ) {
            return true
        }
        val creatureIds = creatureIdsOf(islet)
        return creatureIds.any { id ->
            val spec = harvest?.byId?.get(id)
            val hitSpec = spec != null && (
                textMatcher(spec.name, query) ||
                    textMatcher(spec.nameTw, query) ||
                    textMatcher(spec.nameEn, query)
                )
            hitSpec || starsea.items[id]?.values?.any { textMatcher(it, query) } == true
        }
    }
}
