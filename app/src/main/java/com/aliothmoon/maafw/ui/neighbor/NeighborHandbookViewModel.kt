package com.aliothmoon.maafw.ui.neighbor

import androidx.lifecycle.ViewModel
import com.aliothmoon.maafw.backpack.BackpackInventoryState
import com.aliothmoon.maafw.living.StarAnchorPlanner
import com.aliothmoon.maafw.neighbor.DislikeTest
import com.aliothmoon.maafw.neighbor.FoundCount
import com.aliothmoon.maafw.neighbor.FoundState
import com.aliothmoon.maafw.neighbor.FurnitureGiving
import com.aliothmoon.maafw.neighbor.GiftChoice
import com.aliothmoon.maafw.neighbor.GiftPlan
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.GiftReceiver
import com.aliothmoon.maafw.neighbor.GiftSource
import com.aliothmoon.maafw.neighbor.GiftSupply
import com.aliothmoon.maafw.neighbor.HeldGift
import com.aliothmoon.maafw.neighbor.LivingCatalogKind
import com.aliothmoon.maafw.neighbor.LivingEntry
import com.aliothmoon.maafw.neighbor.LivingItem
import com.aliothmoon.maafw.neighbor.MadeGift
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.neighbor.NeighborGiftEntry
import com.aliothmoon.maafw.neighbor.NeighborGiftPlanEngine
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.neighbor.NeighborProfileData
import com.aliothmoon.maafw.neighbor.ObservedCredit
import com.aliothmoon.maafw.neighbor.OrderedPreferenceItem
import com.aliothmoon.maafw.neighbor.OutfitToPrepare
import com.aliothmoon.maafw.neighbor.PlanObjective
import com.aliothmoon.maafw.neighbor.UndoHandle
import com.aliothmoon.maafw.neighbor.foundCount
import com.aliothmoon.maafw.neighbor.foundState
import com.aliothmoon.maafw.neighbor.furnitureGiving
import com.aliothmoon.maafw.neighbor.giftKey
import com.aliothmoon.maafw.neighbor.giftUnlockHints
import com.aliothmoon.maafw.neighbor.isGiftable
import com.aliothmoon.maafw.neighbor.neighborVersionId
import com.aliothmoon.maafw.neighbor.nextFoundValue
import com.aliothmoon.maafw.stats.serverGameDayKey
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update

/** 友邻图鉴一级页签：浏览图鉴 vs 实测礼物规划。 */
enum class NeighborHandbookTab {
    BROWSE,
    GIFT_PLAN,
}

/** 友邻图鉴筛选模式。 */
enum class NeighborBrowseFilter {
    ALL,
    UNMET,
    MET,
    SETTLED,
}

/** 友邻图鉴卡片展示条目。 */
data class NeighborCardUiItem(
    val profile: NeighborProfileData,
    val isMet: Boolean,
    val isSettled: Boolean,
    val foundCount: FoundCount?,
)

/** 单条偏好展开后的实测归因与候选物品清单（PR #1884/#1904）。 */
data class InspectedPreferenceSheet(
    val neighborId: String,
    val reaction: GiftReaction,
    val gift: NeighborGiftEntry,
    val giftKey: String,
    val foundState: FoundState,
    val orderedItems: List<OrderedPreferenceItem>,
    val refusedFurniture: List<String>,
    val unsureFurniture: List<String>,
)

/** 单名友邻可穿戴衣橱服饰展示项。 */
data class NeighborWardrobeClothingItem(
    val item: LivingItem,
    val kindName: String,
    val reactions: List<GiftReaction>,
    val owned: Boolean,
)

/** 礼物规划中单名待送友邻的视图模型。 */
data class PlannedNeighborGiftRow(
    val neighbor: NeighborProfileData,
    val choice: GiftChoice?,
    val observedCredit: ObservedCredit?,
    val dislikeTests: List<DislikeTest>,
    val foundCount: FoundCount?,
    val piecesForSameGift: Int,
)

/** 当日已送出礼物的友邻行。 */
data class SentNeighborGiftRow(
    val neighbor: NeighborProfileData,
    val sentGiftName: String?,
)

/** 仅能靠友邻服饰解锁的准备清单行。 */
data class WardrobePrepRow(
    val neighbor: NeighborProfileData,
    val outfit: OutfitToPrepare,
)

/** 跨账号安全撤销事件（支持结识态切换撤销与偏好标记已解锁撤销）。 */
sealed interface NeighborUndoBanner {
    data class MetToggle(
        val handle: NeighborMetUndoHandle,
        val markedMet: Boolean,
        val affectedCount: Int,
        val singleNeighborName: String? = null,
    ) : NeighborUndoBanner

    data class PreferenceFound(
        val handle: UndoHandle,
        val neighborName: String,
        val giftName: String,
    ) : NeighborUndoBanner
}

/** 友邻图鉴与礼物推荐页完整 UI 状态。 */
data class NeighborHandbookUiState(
    val isLoading: Boolean = true,
    val activeTab: NeighborHandbookTab = NeighborHandbookTab.BROWSE,
    val accountId: String = "default",
    val languageTag: String = "zh-CN",
    val dayKey: String = "",
    val catalog: NeighborGiftCatalog? = null,
    val directoryState: AccountNeighborDirectoryState = AccountNeighborDirectoryState(accountId = "default"),
    val foundByNeighbor: Map<String, Map<GiftReaction, Map<String, Boolean>>> = emptyMap(),
    val effectiveMetIds: Set<String> = emptySet(),
    // 图鉴浏览态
    val query: String = "",
    val browseFilter: NeighborBrowseFilter = NeighborBrowseFilter.ALL,
    val visibleNeighbors: List<NeighborCardUiItem> = emptyList(),
    val inspectedNeighborId: String? = null,
    val inspectedPreference: InspectedPreferenceSheet? = null,
    val inspectedWardrobe: List<NeighborWardrobeClothingItem> = emptyList(),
    val wardrobeQuery: String = "",
    // 礼物推荐态 (#1904)
    val giftPlan: GiftPlan = GiftPlan(emptyMap(), 0.0, 0),
    val waitingRows: List<PlannedNeighborGiftRow> = emptyList(),
    val sentRows: List<SentNeighborGiftRow> = emptyList(),
    val awayNeighbors: List<NeighborProfileData> = emptyList(),
    val outfitsToPrepare: List<WardrobePrepRow> = emptyList(),
    val skippedTodayByNeighbor: Map<String, Set<String>> = emptyMap(),
    val undoBanner: NeighborUndoBanner? = null,
    val storageErrorMessage: String? = null,
) {
    val totalNeighborsCount: Int get() = catalog?.neighbors?.size ?: 0
    val metCount: Int get() = catalog?.neighbors?.count { it.id in effectiveMetIds } ?: 0
    val settledCount: Int get() = catalog?.neighbors?.count { it.id in effectiveMetIds && directoryState.isSettled(it.id) } ?: 0
    val freshChoiceCount: Int get() = giftPlan.gifts.values.count { it.fresh && !it.doubtful }
    val inspectedNeighbor: NeighborProfileData? get() = inspectedNeighborId?.let { catalog?.neighbor(it) }
}

/**
 * 独立友邻图鉴与实测送礼规划 ViewModel：
 * - 接通真实 10 人 [NeighborGiftCatalog]、[NeighborGiftPlanEngine] (#1904) 与 [NeighborPreferenceStore]；
 * - 支持点头像直切结识态与跨账号安全撤销 (#1902)；
 * - 支持双标签实测归因排序、反感试探、衣橱服饰尺码过滤与「为以后准备的友邻服饰」。
 */
class NeighborHandbookViewModel(
    private val preferenceStore: NeighborPreferenceStore,
    private val directoryStore: NeighborDirectoryStore,
    private val textMatcher: (candidate: String, query: String) -> Boolean = StarAnchorPlanner::defaultTextMatcher,
    private val dayKeyProvider: () -> String = { serverGameDayKey(System.currentTimeMillis()) },
    private val supplyOverride: ((GiftSupply) -> GiftSupply)? = null,
    initialTab: NeighborHandbookTab = NeighborHandbookTab.BROWSE,
    initialNeighborId: String? = null,
) : ViewModel() {

    private var latestBackpackState: BackpackInventoryState? = null

    private val _uiState = MutableStateFlow(
        NeighborHandbookUiState(
            activeTab = initialTab,
            inspectedNeighborId = initialNeighborId,
            dayKey = dayKeyProvider(),
        ),
    )
    val uiState: StateFlow<NeighborHandbookUiState> = _uiState.asStateFlow()

    /** 注入真实 10 人友邻目录并立即计算浏览列表与当日礼物方案。 */
    fun setCatalog(
        catalog: NeighborGiftCatalog,
        accountId: String,
        languageTag: String = "zh-CN",
        backpackState: BackpackInventoryState? = null,
    ) {
        latestBackpackState = backpackState
        preferenceStore.setActiveAccount(accountId)
        val dirState = directoryStore.load(accountId)
        val found = preferenceStore.getAccountFound(accountId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    isLoading = false,
                    accountId = accountId,
                    languageTag = languageTag,
                    dayKey = dayKeyProvider(),
                    catalog = catalog,
                    directoryState = dirState,
                    foundByNeighbor = found,
                ),
            )
        }
    }

    /** 同步外部账号切换、语言切换或背包库存更新。 */
    fun syncContext(
        accountId: String,
        languageTag: String,
        backpackState: BackpackInventoryState? = latestBackpackState,
    ) {
        latestBackpackState = backpackState
        val cur = _uiState.value
        val accountChanged = cur.accountId != accountId
        val nextDay = dayKeyProvider()
        if (accountChanged) {
            preferenceStore.setActiveAccount(accountId)
        }
        val dirState = directoryStore.load(accountId)
        val found = preferenceStore.getAccountFound(accountId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    accountId = accountId,
                    languageTag = languageTag,
                    dayKey = nextDay,
                    directoryState = dirState,
                    foundByNeighbor = found,
                    skippedTodayByNeighbor = if (accountChanged || nextDay != state.dayKey) {
                        emptyMap()
                    } else {
                        state.skippedTodayByNeighbor
                    },
                ),
            )
        }
    }

    fun selectTab(tab: NeighborHandbookTab) {
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun updateQuery(query: String) {
        _uiState.update { recompute(it.copy(query = query)) }
    }

    fun selectBrowseFilter(filter: NeighborBrowseFilter) {
        _uiState.update { recompute(it.copy(browseFilter = filter)) }
    }

    fun inspectNeighbor(neighborId: String?) {
        _uiState.update { state ->
            recompute(
                state.copy(
                    inspectedNeighborId = neighborId,
                    inspectedPreference = null,
                    wardrobeQuery = "",
                ),
            )
        }
    }

    fun updateWardrobeQuery(query: String) {
        _uiState.update { recompute(it.copy(wardrobeQuery = query)) }
    }

    /**
     * 点头像直切友邻结识态（PR #1902）：
     * 即使该友邻已有入住/喜好解锁记录，也可直接取消结识（不删除原记录），并生成可撤销句柄。
     */
    fun toggleMet(neighborId: String) {
        val cur = _uiState.value
        val catalog = cur.catalog ?: return
        val profile = catalog.neighbor(neighborId) ?: return
        val currentlyMet = neighborId in cur.effectiveMetIds
        val mutation = directoryStore.toggleMet(cur.accountId, neighborId, currentlyMet)
        val banner = mutation.undoHandle?.let { handle ->
            NeighborUndoBanner.MetToggle(
                handle = handle,
                markedMet = !currentlyMet,
                affectedCount = 1,
                singleNeighborName = profile.names.resolve(cur.languageTag),
            )
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = mutation.state,
                    undoBanner = banner,
                    storageErrorMessage = mutation.writeResult.errorMessage.takeIf { !mutation.writeResult.ok },
                ),
            )
        }
    }

    /** 批量标记/取消标记当前可见友邻结识态（PR #1902），支持整批撤销。 */
    fun batchSetVisibleMet(met: Boolean) {
        val cur = _uiState.value
        val ids = cur.visibleNeighbors.map { it.profile.id }
        if (ids.isEmpty()) return
        val mutation = directoryStore.batchSetMet(cur.accountId, ids, met)
        val banner = mutation.undoHandle?.let { handle ->
            NeighborUndoBanner.MetToggle(
                handle = handle,
                markedMet = met,
                affectedCount = ids.size,
            )
        }
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = mutation.state,
                    undoBanner = banner,
                    storageErrorMessage = mutation.writeResult.errorMessage.takeIf { !mutation.writeResult.ok },
                ),
            )
        }
    }

    /** 切换友邻入住状态（标记入住时自动清除未结识覆盖）。 */
    fun setSettled(neighborId: String, settled: Boolean) {
        val cur = _uiState.value
        val writeRes = directoryStore.setSettled(cur.accountId, neighborId, settled)
        val refreshed = directoryStore.load(cur.accountId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = refreshed,
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    /** 循环切换单条偏好解锁态：未记录 -> 已解锁 -> 未解锁 -> 未记录。 */
    fun cyclePreferenceFound(neighborId: String, reaction: GiftReaction, gift: NeighborGiftEntry) {
        val cur = _uiState.value
        val key = giftKey(gift)
        val currentState = foundState(cur.foundByNeighbor[neighborId], reaction, key)
        val nextValue = nextFoundValue(currentState)
        val ok = preferenceStore.setPreference(cur.accountId, neighborId, reaction, key, nextValue)
        if (!ok) {
            _uiState.update {
                it.copy(storageErrorMessage = preferenceStore.lastStorageError.value?.message ?: "Save failed")
            }
            return
        }
        val refreshedFound = preferenceStore.getAccountFound(cur.accountId)
        _uiState.update { state ->
            recompute(state.copy(foundByNeighbor = refreshedFound))
        }
    }

    /** 快捷标记偏好已解锁（返回撤销条，适用于礼物推荐里的「已解锁」与反感试探「已试探」）。 */
    fun markPreferenceFound(neighborId: String, reaction: GiftReaction, key: String, displayGiftName: String) {
        val cur = _uiState.value
        val profile = cur.catalog?.neighbor(neighborId) ?: return
        val handle = preferenceStore.markPreferenceFound(cur.accountId, neighborId, reaction, key) ?: return
        val refreshedFound = preferenceStore.getAccountFound(cur.accountId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    foundByNeighbor = refreshedFound,
                    undoBanner = NeighborUndoBanner.PreferenceFound(
                        handle = handle,
                        neighborName = profile.names.resolve(cur.languageTag),
                        giftName = displayGiftName,
                    ),
                ),
            )
        }
    }

    /** 执行最近一次撤销横幅（支持跨账号安全回滚结识态与偏好解锁态）。 */
    fun performUndo() {
        val cur = _uiState.value
        val banner = cur.undoBanner ?: return
        when (banner) {
            is NeighborUndoBanner.MetToggle -> {
                directoryStore.undoMet(banner.handle)
            }
            is NeighborUndoBanner.PreferenceFound -> {
                preferenceStore.undo(banner.handle)
            }
        }
        val dirState = directoryStore.load(cur.accountId)
        val found = preferenceStore.getAccountFound(cur.accountId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = dirState,
                    foundByNeighbor = found,
                    undoBanner = null,
                ),
            )
        }
    }

    fun dismissUndoBanner() {
        _uiState.update { it.copy(undoBanner = null) }
    }

    /** 打开单条偏好/标签详情（含 #1904 双标签实测归因排序与不可赠家具分组）。 */
    fun openPreferenceSheet(neighborId: String, reaction: GiftReaction, gift: NeighborGiftEntry) {
        _uiState.update { state ->
            val sheet = buildPreferenceSheet(state, neighborId, reaction, gift)
            state.copy(inspectedPreference = sheet)
        }
    }

    fun closePreferenceSheet() {
        _uiState.update { it.copy(inspectedPreference = null) }
    }

    // ---- 礼物推荐操作 (#1904) ----

    fun setPlanObjective(objective: PlanObjective) {
        val cur = _uiState.value
        val writeRes = directoryStore.setPlanOptions(cur.accountId, objective, cur.directoryState.giveLast)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = directoryStore.load(cur.accountId),
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    fun toggleGiveLast() {
        val cur = _uiState.value
        val writeRes = directoryStore.setPlanOptions(
            cur.accountId,
            cur.directoryState.planObjective,
            !cur.directoryState.giveLast,
        )
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = directoryStore.load(cur.accountId),
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    /**
     * 标记今日已送礼：
     * 严格对齐 PR #1904——当推荐礼物带有 `doubtful == true`（含实测双标签重叠）时绝不自动标记喜好已解锁，
     * 仅记录已送礼，保留给用户游戏内确认后手动勾选。
     */
    fun markGiftSent(neighborId: String, giftChoice: GiftChoice?) {
        val cur = _uiState.value
        val writeRes = directoryStore.markSent(cur.accountId, cur.dayKey, neighborId, giftChoice?.name)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = directoryStore.load(cur.accountId),
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    fun undoGiftSent(neighborId: String) {
        val cur = _uiState.value
        val writeRes = directoryStore.undoSent(cur.accountId, cur.dayKey, neighborId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = directoryStore.load(cur.accountId),
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    /** 为单名友邻跳过当前推荐物品并即时重排（「换一个」）。 */
    fun skipGiftToday(neighborId: String, itemName: String) {
        _uiState.update { state ->
            val nextSkipped = LinkedHashMap(state.skippedTodayByNeighbor)
            val set = LinkedHashSet(nextSkipped[neighborId].orEmpty())
            set.add(itemName)
            nextSkipped[neighborId] = set
            recompute(state.copy(skippedTodayByNeighbor = nextSkipped))
        }
    }

    /** 切换衣橱普通款服饰拥有状态（实时刷新「为以后准备」清单与衣橱列表）。 */
    fun toggleOwnedClothing(itemId: Long) {
        val cur = _uiState.value
        val writeRes = directoryStore.toggleOwnedClothing(cur.accountId, itemId)
        _uiState.update { state ->
            recompute(
                state.copy(
                    directoryState = directoryStore.load(cur.accountId),
                    storageErrorMessage = writeRes.errorMessage.takeIf { !writeRes.ok },
                ),
            )
        }
    }

    fun clearStorageError() {
        _uiState.update { it.copy(storageErrorMessage = null) }
    }

    private fun recompute(state: NeighborHandbookUiState): NeighborHandbookUiState {
        val catalog = state.catalog ?: return state
        val effectiveMet = state.directoryState.effectiveMetIds(state.foundByNeighbor)
        val trimmedQuery = state.query.trim()

        // 1. 友邻图鉴筛选列表
        val visibleNeighbors = catalog.neighbors
            .map { profile ->
                val isMet = profile.id in effectiveMet
                val isSettled = isMet && state.directoryState.isSettled(profile.id)
                NeighborCardUiItem(
                    profile = profile,
                    isMet = isMet,
                    isSettled = isSettled,
                    foundCount = foundCount(profile, state.foundByNeighbor[profile.id]),
                )
            }
            .filter { card ->
                val modeMatch = when (state.browseFilter) {
                    NeighborBrowseFilter.ALL -> true
                    NeighborBrowseFilter.UNMET -> !card.isMet
                    NeighborBrowseFilter.MET -> card.isMet
                    NeighborBrowseFilter.SETTLED -> card.isSettled
                }
                if (!modeMatch) return@filter false
                if (trimmedQuery.isEmpty()) return@filter true
                matchesNeighborQuery(card.profile, trimmedQuery)
            }

        // 2. 构建供给快照并求解当日礼物方案 (#1904)
        val baseSupply = buildSupply(catalog, latestBackpackState, state.directoryState.giveLast)
        val effectiveSupply = supplyOverride?.invoke(baseSupply) ?: baseSupply

        val metProfiles = catalog.neighbors.filter { it.id in effectiveMet }
        val housedProfiles = metProfiles.filter { state.directoryState.isSettled(it.id) }
        val awayProfiles = metProfiles.filterNot { state.directoryState.isSettled(it.id) }

        val sentRows = ArrayList<SentNeighborGiftRow>()
        val waitingProfiles = ArrayList<NeighborProfileData>()
        for (neighbor in housedProfiles) {
            val sent = state.directoryState.sentRecordFor(state.dayKey, neighbor.id)
            if (sent != null) {
                sentRows += SentNeighborGiftRow(neighbor = neighbor, sentGiftName = sent.giftName)
            } else {
                waitingProfiles += neighbor
            }
        }

        val receiversById = LinkedHashMap<String, GiftReceiver>(housedProfiles.size)
        for (neighbor in housedProfiles) {
            receiversById[neighbor.id] = catalog.buildReceiver(
                neighbor = neighbor,
                found = state.foundByNeighbor[neighbor.id],
                skipped = state.skippedTodayByNeighbor[neighbor.id].orEmpty(),
            )
        }
        val waitingReceivers = waitingProfiles.mapNotNull { receiversById[it.id] }
        val plan = NeighborGiftPlanEngine.solveGiftPlan(
            receivers = waitingReceivers,
            supply = effectiveSupply,
            objective = state.directoryState.planObjective,
        )

        val waitingRows = waitingProfiles.map { neighbor ->
            val choice = plan.gifts[neighbor.id]
            val receiver = receiversById.getValue(neighbor.id)
            val tests = if (state.foundByNeighbor[neighbor.id] != null) {
                NeighborGiftPlanEngine.dislikeTests(receiver, effectiveSupply)
            } else {
                emptyList()
            }
            val observed = choice?.let { NeighborGiftPlanEngine.observedGiftCredit(neighbor.id, it.name) }
            val pieces = choice?.let { NeighborGiftPlanEngine.giftPieces(plan, it.name, it.source) } ?: 0
            PlannedNeighborGiftRow(
                neighbor = neighbor,
                choice = choice,
                observedCredit = observed,
                dislikeTests = tests,
                foundCount = foundCount(neighbor, state.foundByNeighbor[neighbor.id]),
                piecesForSameGift = pieces,
            )
        }

        // 3. 仅靠友邻服饰可解锁的「为以后准备」清单 (#1682/#1904)
        val outfitsPrep = ArrayList<WardrobePrepRow>()
        for (neighbor in housedProfiles) {
            if (state.foundByNeighbor[neighbor.id] == null) continue
            val receiver = receiversById[neighbor.id] ?: continue
            val preps = NeighborGiftPlanEngine.outfitsToPrepare(
                receiver = receiver,
                supply = effectiveSupply,
                livingByName = catalog.livingByName,
                ownedClothingIds = state.directoryState.ownedClothingIds,
            )
            for (prep in preps) {
                outfitsPrep += WardrobePrepRow(neighbor = neighbor, outfit = prep)
            }
        }

        // 4. 当前查看友邻的可穿戴衣橱服饰列表（自动按 L/M/S 体型过滤）
        val wardrobe = state.inspectedNeighborId?.let { nbId ->
            buildWardrobeFor(
                catalog = catalog,
                neighborId = nbId,
                ownedClothingIds = state.directoryState.ownedClothingIds,
                query = state.wardrobeQuery,
            )
        }.orEmpty()

        // 5. 若偏好弹窗处于打开态，随最新解锁记录同步刷新其解锁提示与排序
        val refreshedSheet = state.inspectedPreference?.let { sheet ->
            buildPreferenceSheet(
                state = state.copy(catalog = catalog),
                neighborId = sheet.neighborId,
                reaction = sheet.reaction,
                gift = sheet.gift,
            )
        }

        return state.copy(
            effectiveMetIds = effectiveMet,
            visibleNeighbors = visibleNeighbors,
            giftPlan = plan,
            waitingRows = waitingRows,
            sentRows = sentRows,
            awayNeighbors = awayProfiles,
            outfitsToPrepare = outfitsPrep,
            inspectedWardrobe = wardrobe,
            inspectedPreference = refreshedSheet,
        )
    }

    private fun buildPreferenceSheet(
        state: NeighborHandbookUiState,
        neighborId: String,
        reaction: GiftReaction,
        gift: NeighborGiftEntry,
    ): InspectedPreferenceSheet? {
        val catalog = state.catalog ?: return null
        val neighbor = catalog.neighbor(neighborId) ?: return null
        val key = giftKey(gift)
        val foundMap = state.foundByNeighbor[neighborId]
        val receiver = catalog.buildReceiver(neighbor, foundMap)
        val tagItems = catalog.giftPreferenceItems(gift, neighborId)
        val supply = buildSupply(catalog, latestBackpackState, state.directoryState.giveLast)
        val effectiveSupply = supplyOverride?.invoke(supply) ?: supply

        val allCandidateNames = LinkedHashSet<String>()
        if (tagItems != null) {
            allCandidateNames.addAll(tagItems.items)
            allCandidateNames.addAll(tagItems.inferred)
        } else if (!gift.isTag) {
            allCandidateNames.add(gift.name)
        }

        val hints = if (reaction != GiftReaction.DISLIKE) {
            giftUnlockHints(receiver, reaction, key)
        } else {
            null
        }
        val ordered = NeighborGiftPlanEngine.orderPreferenceItems(
            items = allCandidateNames.toList(),
            hints = hints,
            stockedLookup = { it in effectiveSupply.bag },
            priceLookup = { itemName ->
                effectiveSupply.bag[itemName]?.value
                    ?: effectiveSupply.shop[itemName]
                    ?: catalog.livingByName[itemName]?.item?.let { entry ->
                        entry.neighborPrice?.toDouble() ?: entry.glenn?.toDouble() ?: entry.sell?.toDouble()
                    }
            },
        )
        return InspectedPreferenceSheet(
            neighborId = neighborId,
            reaction = reaction,
            gift = gift,
            giftKey = key,
            foundState = foundState(foundMap, reaction, key),
            orderedItems = ordered,
            refusedFurniture = tagItems?.refused.orEmpty(),
            unsureFurniture = tagItems?.unsure.orEmpty(),
        )
    }

    private fun buildWardrobeFor(
        catalog: NeighborGiftCatalog,
        neighborId: String,
        ownedClothingIds: Set<Long>,
        query: String,
    ): List<NeighborWardrobeClothingItem> {
        val neighbor = catalog.neighbor(neighborId) ?: return emptyList()
        val trimmed = query.trim()
        val results = ArrayList<NeighborWardrobeClothingItem>()
        for (item in catalog.clothingCatalog.items) {
            if (!isGiftable(LivingCatalogKind.CLOTHING, item, neighbor.bodySize)) continue
            val kindName = catalog.clothingCatalog.kinds[item.kind]?.name ?: item.kind
            if (trimmed.isNotEmpty() &&
                !textMatcher(item.name, trimmed) &&
                !textMatcher(kindName, trimmed) &&
                item.styles.none { textMatcher(it, trimmed) } &&
                item.colors.none { textMatcher(it, trimmed) }
            ) {
                continue
            }
            val entry = LivingEntry(LivingCatalogKind.CLOTHING, item, kindName)
            val reactions = catalog.livingGiftReactions(entry, neighborId)
            results += NeighborWardrobeClothingItem(
                item = item,
                kindName = kindName,
                reactions = reactions,
                owned = item.id in ownedClothingIds,
            )
        }
        return results.sortedWith(
            compareByDescending<NeighborWardrobeClothingItem> { GiftReaction.LOVE in it.reactions }
                .thenByDescending { GiftReaction.LIKE in it.reactions }
                .thenBy { GiftReaction.DISLIKE in it.reactions }
                .thenByDescending { it.owned }
                .thenBy { it.item.neighborPrice ?: Int.MAX_VALUE }
                .thenBy { it.item.id },
        )
    }

    private fun matchesNeighborQuery(profile: NeighborProfileData, query: String): Boolean {
        if (textMatcher(profile.names.zhCn, query) ||
            textMatcher(profile.names.zhTw, query) ||
            textMatcher(profile.names.en, query) ||
            textMatcher(profile.nickname, query)
        ) {
            return true
        }
        if (profile.hobbies.any { textMatcher(it, query) }) return true
        if (profile.recipe != null && (
                textMatcher(profile.recipe.names.zhCn, query) ||
                    textMatcher(profile.recipe.names.zhTw, query) ||
                    textMatcher(profile.recipe.names.en, query)
                )
        ) {
            return true
        }
        return profile.bestieOutfit != null && (
            textMatcher(profile.bestieOutfit.names.zhCn, query) ||
                textMatcher(profile.bestieOutfit.names.zhTw, query) ||
                textMatcher(profile.bestieOutfit.names.en, query)
            )
    }

    companion object {
        /**
         * 从真实图鉴目录与账号背包库存组装 [GiftSupply]：
         * - 背包中可赠物品（含友邻版服饰 `+1,100,000` ID 映射）进入 `bag`；
         * - 家具图鉴中可自制且满足 `furnitureGiving == CAN` 的条目进入 `made`（当背包扫描含材料数量时可用）；
         * - 格连商店标价且可赠家具进入 `shop`（单日串门购买上限默认 5 件）。
         */
        fun buildSupply(
            catalog: NeighborGiftCatalog,
            backpack: BackpackInventoryState?,
            giveLast: Boolean,
            purchasesLeft: Int = 5,
        ): GiftSupply {
            val ids = LinkedHashMap<String, String>()
            val bag = LinkedHashMap<String, HeldGift>()
            val made = LinkedHashMap<String, MadeGift>()
            val materials = LinkedHashMap<String, Int>()
            val shop = LinkedHashMap<String, Double>()

            val flatCountsByItemId = LinkedHashMap<String, Int>()
            if (backpack != null) {
                for (section in backpack.sections.values) {
                    for ((id, count) in section.items) {
                        if (count != null && count > 0) {
                            flatCountsByItemId[id] = maxOf(flatCountsByItemId[id] ?: 0, count)
                        }
                    }
                }
            }
            materials.putAll(flatCountsByItemId)

            for ((name, entry) in catalog.livingByName) {
                val item = entry.item
                val effectiveId = if (entry.catalogKind == LivingCatalogKind.CLOTHING) {
                    neighborVersionId(item.id).toString()
                } else {
                    item.id.toString()
                }
                ids[name] = effectiveId

                val bagCount = flatCountsByItemId[effectiveId]
                if (bagCount != null && bagCount > 0) {
                    val unitValue = if (entry.catalogKind == LivingCatalogKind.CLOTHING) {
                        item.neighborPrice?.toDouble() ?: item.glenn?.toDouble()
                    } else {
                        item.glenn?.toDouble() ?: item.sell?.toDouble()
                    }
                    bag[name] = HeldGift(
                        id = effectiveId,
                        count = bagCount,
                        value = unitValue,
                        keepLast = !giveLast,
                        outfit = entry.catalogKind == LivingCatalogKind.CLOTHING,
                    )
                }

                if (entry.catalogKind == LivingCatalogKind.FURNITURE && furnitureGiving(item) == FurnitureGiving.CAN) {
                    if (item.hasCraft) {
                        val reqMats = item.craft.orEmpty()
                        if (reqMats.isNotEmpty() && reqMats.keys.all { (materials[it] ?: 0) > 0 }) {
                            made[name] = MadeGift(
                                source = GiftSource.CRAFT,
                                materials = reqMats,
                                value = item.sell?.toDouble() ?: item.glenn?.toDouble(),
                            )
                        }
                    }
                    val glennPrice = item.glenn
                    if (glennPrice != null && glennPrice > 0) {
                        shop[name] = glennPrice.toDouble()
                    }
                }
            }

            return GiftSupply(
                ids = ids,
                bag = bag,
                made = made,
                materials = materials,
                shop = shop,
                purchases = purchasesLeft.coerceAtLeast(0),
            )
        }
    }
}
