package com.aliothmoon.maafw.ui.crop

import android.content.Context
import androidx.annotation.StringRes
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.RecipeCollectionStore
import com.aliothmoon.maafw.crop.AccountCropProgress
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropDef
import com.aliothmoon.maafw.crop.CropFormationAndRadiantEngine
import com.aliothmoon.maafw.crop.CropFormationId
import com.aliothmoon.maafw.crop.CropMarketBatchPlanResult
import com.aliothmoon.maafw.crop.CropMarketCalculator
import com.aliothmoon.maafw.crop.CropMarketPlanInput
import com.aliothmoon.maafw.crop.CropMarketPlanResult
import com.aliothmoon.maafw.crop.CropMarketStockOffer
import com.aliothmoon.maafw.crop.CropMutantDef
import com.aliothmoon.maafw.crop.CropProgressStore
import com.aliothmoon.maafw.crop.MutantColorTag
import com.aliothmoon.maafw.crop.RadiantEvalResult
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import com.aliothmoon.maafw.util.PinyinSearch
import java.io.File
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 种植与配肥中心顶层页签。 */
enum class CropWorkbenchTab(@param:StringRes val labelRes: Int) {
    HANDBOOK(R.string.crop_hb_tab_handbook),
    RADIANT(R.string.crop_hb_tab_radiant),
    PROGRESS(R.string.crop_hb_tab_progress),
    MARKET(R.string.crop_hb_tab_market),
    FERTILIZER(R.string.crop_hb_tab_fertilizer),
}

/** 图鉴页种植状态筛选。 */
enum class CropProgressFilter {
    ALL,
    MISSING,
    OWNED,
}

/** 图鉴页展示布局模式。 */
enum class CropCatalogLayout {
    GRID,
    LIST,
}

/** 进度页子视图切换（153 形态明细 / Lv.1–12 成长路线）。 */
enum class CropProgressSubTab {
    FORMS,
    LEVELS,
}

/** 一次性 Snackbar 提示事件。 */
data class CropWorkbenchNotice(
    @param:StringRes val messageRes: Int,
    val formatArgs: List<Any> = emptyList(),
    val token: Long,
)

/** 图鉴页单条作物展示模型。 */
data class CropCatalogRowUi(
    val crop: CropDef,
    val planted: Boolean,
    val ownedFormsCount: Int,
    val totalFormsCount: Int,
)

/** 菜谱与料理收集状态离线载入包（供详情页关联菜谱与已收集打勾使用）。 */
data class CropCookingLinkBundle(
    val recipes: List<CookingRecipe> = emptyList(),
    val details: CookingDetailsCatalog = CookingDetailsCatalog.EMPTY,
    val collectedRecipeIds: Set<String> = emptySet(),
)

/** 种植与配肥中心不可变 UI 总状态。 */
data class CropWorkbenchUiState(
    val activeTab: CropWorkbenchTab = CropWorkbenchTab.HANDBOOK,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    val progress: AccountCropProgress = AccountCropProgress(AccountScopedStats.DEFAULT_ACCOUNT_KEY),
    val storageBlocked: Boolean = false,
    val undoOwnedFruitIds: Set<Int>? = null,
    val progressUndoState: HandbookProgressUndoState = HandbookProgressUndoState.EMPTY,
    val notice: CropWorkbenchNotice? = null,
    // Tab 1: 图鉴目录与详情
    val query: String = "",
    val progressFilter: CropProgressFilter = CropProgressFilter.ALL,
    val layout: CropCatalogLayout = CropCatalogLayout.GRID,
    val allRows: List<CropCatalogRowUi> = emptyList(),
    val visibleRows: List<CropCatalogRowUi> = emptyList(),
    val plantedCount: Int = 0,
    val detailSeedId: Int? = null,
    val cookingBundle: CropCookingLinkBundle = CropCookingLinkBundle(),
    // Tab 2: 焕彩诱变与阵型指南
    val radiantCropSeedId: Int = DEFAULT_RADIANT_SEED_ID,
    val radiantMutantIndex: Int = 0,
    val surroundingTags: Map<MutantColorTag, Int> = CropFormationAndRadiantEngine.emptySurroundingTags(),
    val nineGrid: List<MutantColorTag?> = CropFormationAndRadiantEngine.emptyNineGrid(),
    val selectedBrush: MutantColorTag? = MutantColorTag.RED,
    val formationId: CropFormationId = CropFormationId.RADIANT,
    // Tab 3: 进度与 12 级成长路线
    val progressSubTab: CropProgressSubTab = CropProgressSubTab.FORMS,
    // Tab 4: 菜市行情计算器（1s 倒计时拆为独立 StateFlow 仅在菜市页签收集，避免每秒重组其它页签）
    val marketUseLocalTz: Boolean = false,
    val marketCropSeedId: Int = DEFAULT_MARKET_SEED_ID,
    val marketQuantity: Int = 60,
    val marketDailyUsed: Int = 0,
    val marketOwnPricePct: Int = 135,
    val marketFriendPricePct: Int = 240,
    val marketIsCurrentPeriod: Boolean = true,
    val marketUseKingUnit: Boolean = false,
    val marketBasketOffers: List<CropMarketStockOffer> = emptyList(),
) {
    val detailCrop: CropDef?
        get() = detailSeedId?.let(CropCatalog::bySeedId)

    val radiantCrop: CropDef
        get() = CropCatalog.bySeedId(radiantCropSeedId) ?: CropCatalog.ALL_CROPS.first()

    val radiantMutant: CropMutantDef
        get() {
            val crop = radiantCrop
            return crop.mutants.getOrElse(radiantMutantIndex) { crop.mutants.first() }
        }

    val radiantEval: RadiantEvalResult
        get() = CropFormationAndRadiantEngine.evaluateRadiantProbabilities(
            crop = radiantCrop,
            pityCommonCount = progress.radiantPityCount,
            surroundingTagCounts = surroundingTags,
        )

    val marketCrop: CropDef
        get() = CropCatalog.bySeedId(marketCropSeedId)?.takeIf { it.inCropMarket }
            ?: CropCatalog.MARKET_CROPS.first()

    val marketPlan: CropMarketPlanResult
        get() = CropMarketCalculator.evaluateCropMarketPlan(
            CropMarketPlanInput(
                crop = marketCrop,
                quantity = marketQuantity,
                isCurrentPeriod = marketIsCurrentPeriod,
                ownPricePct = marketOwnPricePct,
                friendPricePct = marketFriendPricePct,
                dailyUsedSoFar = marketDailyUsed,
                useKingUnit = marketUseKingUnit,
            ),
        )

    val marketBatchPlan: CropMarketBatchPlanResult
        get() = CropMarketCalculator.maximizeDailyProfit(
            offers = marketBasketOffers,
            dailyUsedSoFar = marketDailyUsed,
        )

    val outerPlacedCount: Int
        get() = nineGrid.indices.count { idx ->
            idx != CropFormationAndRadiantEngine.NINE_GRID_CENTER_INDEX && nineGrid[idx] != null
        }

    companion object {
        val DEFAULT_RADIANT_SEED_ID: Int = CropCatalog.ALL_CROPS.getOrElse(1) { CropCatalog.ALL_CROPS.first() }.seedId
        val DEFAULT_MARKET_SEED_ID: Int = CropCatalog.MARKET_CROPS.getOrElse(1) { CropCatalog.MARKET_CROPS.first() }.seedId
    }
}

/**
 * 种植与配肥中心 ViewModel：
 * - 统一管理 17 种作物图鉴检索（支持 `PinyinSearch.matches`）、9 形态与 1–12 级账号隔离进度持久化、
 *   焕彩九宫格诱变模拟与阵型切换、今日菜市 12:00/20:00 倒计时及单/多作物 200 上限分配试算；
 * - 磁盘读写与菜谱离线 JSON 载入一律运行于 [ioDispatcher]，绝不阻塞主线程。
 */
class CropWorkbenchViewModel(
    private val progressStore: CropProgressStore,
    private val cookingLoader: suspend () -> CropCookingLinkBundle = { CropCookingLinkBundle() },
    private val accountRegistryFlow: StateFlow<AccountRegistrySnapshot> = AccountScopedStatsBus.registryState,
    private val textMatcher: (candidate: String, query: String) -> Boolean = PinyinSearch::matches,
    initialTab: CropWorkbenchTab = CropWorkbenchTab.HANDBOOK,
    initialCropSeedId: Int? = null,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val clock: () -> Long = System::currentTimeMillis,
    autoTick: Boolean = true,
    private val recipeCollectionStore: RecipeCollectionStore? = null,
    private val recipeCollectedIdsLoader: (suspend (accountKey: String) -> Set<String>)? = null,
) : ViewModel() {

    private val noticeSeq = AtomicLong(1L)
    private val accountLoadSeq = AtomicLong(0L)
    /** 串行化全部进度读写与账号切载，杜绝并发 IO 乱序回写覆盖新态。 */
    private val progressIoMutex = Mutex()
    /** 按账号隔离页头进度弹窗原位撤销栈（#1903）。 */
    private val progressUndoByAccount = LinkedHashMap<String, HandbookProgressUndoState>()

    private val _marketNowMs = MutableStateFlow(clock())
    /** 独立 1s 菜市倒计时流，仅在 [CropMarketTab] 内收集且仅在菜市页签活跃时推进。 */
    val marketNowMs: StateFlow<Long> = _marketNowMs.asStateFlow()

    private val _uiState = MutableStateFlow(
        buildInitialState(
            initialTab = if (initialCropSeedId != null && CropCatalog.bySeedId(initialCropSeedId) != null) {
                CropWorkbenchTab.HANDBOOK
            } else {
                initialTab
            },
            initialCropSeedId = initialCropSeedId?.takeIf { CropCatalog.bySeedId(it) != null },
            registry = accountRegistryFlow.value,
        ),
    )
    val uiState: StateFlow<CropWorkbenchUiState> = _uiState.asStateFlow()

    init {
        initialize(autoTick)
    }

    private fun globalActiveAccountKey(): String =
        accountRegistryFlow.value.activeAccountKey.ifBlank { AccountScopedStats.DEFAULT_ACCOUNT_KEY }

    private fun initialize(autoTick: Boolean) {
        viewModelScope.launch {
            val activeKey = _uiState.value.activeAccountKey
            loadAccountState(activeKey, accountLoadSeq.incrementAndGet())
        }

        viewModelScope.launch {
            val bundle = try {
                withContext(ioDispatcher) { cookingLoader() }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "CropWorkbenchViewModel: failed to load cooking link bundle")
                CropCookingLinkBundle()
            }
            val usesScopedRecipeStore = recipeCollectionStore != null || recipeCollectedIdsLoader != null
            _uiState.update { cur ->
                cur.copy(
                    cookingBundle = if (usesScopedRecipeStore) {
                        cur.cookingBundle.copy(
                            recipes = bundle.recipes,
                            details = bundle.details,
                        )
                    } else {
                        bundle
                    },
                )
            }
        }

        if (recipeCollectionStore != null) {
            viewModelScope.launch {
                recipeCollectionStore.state.collect { recState ->
                    if (!recipeCollectionStore.isLoaded) return@collect
                    val globalKey = globalActiveAccountKey()
                    _uiState.update { cur ->
                        if (cur.activeAccountKey != globalKey ||
                            cur.cookingBundle.collectedRecipeIds == recState.collectedIds
                        ) {
                            cur
                        } else {
                            cur.copy(
                                cookingBundle = cur.cookingBundle.copy(
                                    collectedRecipeIds = recState.collectedIds,
                                ),
                            )
                        }
                    }
                }
            }
        }

        viewModelScope.launch {
            accountRegistryFlow.collectLatest { registry ->
                val prevKey = _uiState.value.activeAccountKey
                val nextKey = registry.activeAccountKey.ifBlank { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
                _uiState.update { it.copy(accounts = registry.accounts) }
                if (nextKey != prevKey) {
                    selectAccount(nextKey)
                }
            }
        }

        if (autoTick) {
            viewModelScope.launch {
                while (isActive) {
                    delay(1_000L)
                    if (_uiState.value.activeTab == CropWorkbenchTab.MARKET) {
                        _marketNowMs.value = clock()
                    }
                }
            }
        }
    }

    private suspend fun loadAccountState(accountKey: String, seq: Long) {
        progressIoMutex.withLock {
            loadAccountStateLocked(accountKey, seq)
        }
    }

    private suspend fun loadAccountStateLocked(accountKey: String, seq: Long) {
        if (seq != accountLoadSeq.get() || accountKey != _uiState.value.activeAccountKey) return
        val (loaded, blocked) = try {
            withContext(ioDispatcher) {
                val state = progressStore.load(accountKey)
                state to progressStore.isPersistBlocked(accountKey)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.e(e, "CropWorkbenchViewModel: failed to load crop progress")
            AccountCropProgress(accountKey) to progressStore.isPersistBlocked(accountKey)
        }

        val scopedCollectedRecipes: Set<String>? = loadScopedCollectedRecipes(accountKey)
        if (seq != accountLoadSeq.get() || accountKey != _uiState.value.activeAccountKey) return
        _uiState.update { cur ->
            val nextBundle = if (scopedCollectedRecipes != null) {
                cur.cookingBundle.copy(collectedRecipeIds = scopedCollectedRecipes)
            } else {
                cur.cookingBundle
            }
            recomputeCatalogRows(
                cur.copy(
                    activeAccountKey = accountKey,
                    progress = loaded,
                    storageBlocked = blocked,
                    undoOwnedFruitIds = null,
                    progressUndoState = progressUndoByAccount[accountKey] ?: HandbookProgressUndoState.EMPTY,
                    cookingBundle = nextBundle,
                ),
            )
        }
    }

    private suspend fun loadScopedCollectedRecipes(accountKey: String): Set<String>? {
        val store = recipeCollectionStore
        val loader = recipeCollectedIdsLoader
        if (store == null && loader == null) return null
        return try {
            withContext(ioDispatcher) {
                when {
                    store != null && accountKey == globalActiveAccountKey() ->
                        store.ensureLoaded().collectedIds
                    loader != null ->
                        loader(accountKey)
                    else ->
                        emptySet()
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "CropWorkbenchViewModel: failed to load collected recipes for account")
            emptySet()
        }
    }

    // ---------- 顶层导航与账号 ----------

    fun selectTab(tab: CropWorkbenchTab) {
        if (_uiState.value.activeTab == tab) return
        if (tab == CropWorkbenchTab.MARKET) {
            _marketNowMs.value = clock()
        }
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun selectAccount(accountKey: String) {
        val clean = accountKey.trim().ifEmpty { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
        if (clean == _uiState.value.activeAccountKey) return
        val seq = accountLoadSeq.incrementAndGet()
        _uiState.update {
            it.copy(
                activeAccountKey = clean,
                undoOwnedFruitIds = null,
                progressUndoState = progressUndoByAccount[clean] ?: HandbookProgressUndoState.EMPTY,
            )
        }
        viewModelScope.launch {
            loadAccountState(clean, seq)
        }
    }

    fun clearNotice() {
        if (_uiState.value.notice != null) {
            _uiState.update { it.copy(notice = null) }
        }
    }

    private fun postNotice(@StringRes resId: Int, vararg args: Any) {
        _uiState.update {
            it.copy(
                notice = CropWorkbenchNotice(
                    messageRes = resId,
                    formatArgs = args.toList(),
                    token = noticeSeq.getAndIncrement(),
                ),
            )
        }
    }

    // ---------- Tab 1: 图鉴目录与详情 ----------

    fun updateQuery(query: String) {
        _uiState.update { cur ->
            if (cur.query == query) cur else recomputeCatalogRows(cur.copy(query = query))
        }
    }

    fun selectProgressFilter(filter: CropProgressFilter) {
        _uiState.update { cur ->
            if (cur.progressFilter == filter) cur else recomputeCatalogRows(cur.copy(progressFilter = filter))
        }
    }

    fun selectLayout(layout: CropCatalogLayout) {
        _uiState.update { it.copy(layout = layout) }
    }

    fun resetHandbookFilters() {
        _uiState.update { cur ->
            recomputeCatalogRows(cur.copy(query = "", progressFilter = CropProgressFilter.ALL))
        }
    }

    fun openCropDetail(seedId: Int?) {
        _uiState.update { it.copy(detailSeedId = seedId) }
    }

    fun openRadiantForCrop(seedId: Int) {
        if (CropCatalog.bySeedId(seedId) == null) return
        _uiState.update { cur ->
            cur.copy(
                detailSeedId = null,
                radiantCropSeedId = seedId,
                radiantMutantIndex = 0,
                activeTab = CropWorkbenchTab.RADIANT,
            )
        }
    }

    // ---------- 收集进度与 1–12 级持久化 ----------

    fun toggleFruitOwned(fruitId: Int) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.toggleFruit(acct, fruitId)
                }
                if (res.writeResult.ok) {
                    invalidateProgressUndoLocked(acct, setOf(fruitId.toString()))
                }
                applyMutationResult(acct, res, clearUndo = true)
            }
        }
    }

    fun setCropAllOwned(seedId: Int, owned: Boolean) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.setCropAllOwned(acct, seedId, owned)
                }
                if (res.writeResult.ok) {
                    val changed = (res.previousOwnedFruitIds - res.state.ownedFruitIds) +
                        (res.state.ownedFruitIds - res.previousOwnedFruitIds)
                    invalidateProgressUndoLocked(acct, changed.mapTo(HashSet()) { it.toString() })
                }
                val undoSnap = res.previousOwnedFruitIds.takeIf { it != res.state.ownedFruitIds }
                applyMutationResult(acct, res, undoSnapshot = undoSnap)
            }
        }
    }

    fun clearAllOwnedFruits() {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.clearOwnedFruits(acct)
                }
                if (res.previousOwnedFruitIds.isEmpty() && res.state.ownedFruitIds.isEmpty()) {
                    return@withLock
                }
                if (res.writeResult.ok) {
                    invalidateProgressUndoLocked(
                        acct,
                        res.previousOwnedFruitIds.mapTo(HashSet()) { it.toString() },
                    )
                }
                val undoSnap = res.previousOwnedFruitIds.takeIf { it != res.state.ownedFruitIds }
                applyMutationResult(acct, res, undoSnapshot = undoSnap)
            }
        }
    }

    fun undoLastClearOrBatch() {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val snapshot = _uiState.value.undoOwnedFruitIds ?: return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.restoreOwnedFruits(acct, snapshot)
                }
                if (res.writeResult.ok) {
                    val changed = (res.previousOwnedFruitIds - res.state.ownedFruitIds) +
                        (res.state.ownedFruitIds - res.previousOwnedFruitIds)
                    invalidateProgressUndoLocked(acct, changed.mapTo(HashSet()) { it.toString() })
                }
                applyMutationResult(acct, res, clearUndo = true)
            }
        }
    }

    /** 页头进度明细弹窗批量全选/清空（按账号隔离原位撤销并支持跨重叠分组失效保护，#1903）。 */
    fun applyProgressBatch(targetKey: String, itemIds: List<String>, action: ProgressBatchAction) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val curOwnedIds = _uiState.value.progress.ownedFruitIds.mapTo(LinkedHashSet()) { it.toString() }
                val prevUndo = progressUndoByAccount[acct] ?: HandbookProgressUndoState.EMPTY
                val (nextUndo, nextIds) = prevUndo.recordOperation(
                    targetKey = targetKey,
                    itemIds = itemIds,
                    currentCollectedIds = curOwnedIds,
                    action = action,
                )
                if (nextIds == curOwnedIds) return@withLock
                val nextInts = nextIds.mapNotNullTo(LinkedHashSet()) { it.toIntOrNull() }
                val res = withContext(ioDispatcher) {
                    progressStore.restoreOwnedFruits(acct, nextInts)
                }
                if (res.writeResult.ok) {
                    progressUndoByAccount[acct] = nextUndo
                }
                applyMutationResult(acct, res, clearUndo = false)
            }
        }
    }

    /** 原位撤销指定分组或整本的最近一次果实批量操作（#1903）。 */
    fun undoProgressBatch(targetKey: String) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val prevUndo = progressUndoByAccount[acct] ?: return@withLock
                val curOwnedIds = _uiState.value.progress.ownedFruitIds.mapTo(LinkedHashSet()) { it.toString() }
                val outcome = prevUndo.undoOperation(targetKey, curOwnedIds) ?: return@withLock
                val (nextUndo, restoredIds) = outcome
                val restoredInts = restoredIds.mapNotNullTo(LinkedHashSet()) { it.toIntOrNull() }
                val res = withContext(ioDispatcher) {
                    progressStore.restoreOwnedFruits(acct, restoredInts)
                }
                if (res.writeResult.ok) {
                    progressUndoByAccount[acct] = nextUndo
                }
                applyMutationResult(acct, res, clearUndo = false)
            }
        }
    }

    private fun invalidateProgressUndoLocked(accountKey: String, changedIds: Set<String>) {
        if (changedIds.isEmpty()) return
        val existing = progressUndoByAccount[accountKey] ?: return
        progressUndoByAccount[accountKey] = existing.invalidateForExternalChange(changedIds)
    }

    fun setPlantingLevel(level: Int) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.setPlantingLevel(acct, level)
                }
                applyMutationResult(acct, res, clearUndo = false)
            }
        }
    }

    fun setRadiantPityCount(pityCount: Int) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.setRadiantPityCount(acct, pityCount)
                }
                applyMutationResult(acct, res, clearUndo = false)
            }
        }
    }

    fun resetAndUnblockStorage() {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val writeRes = withContext(ioDispatcher) {
                    progressStore.clearAndUnblock(acct)
                }
                if (writeRes.ok) {
                    loadAccountStateLocked(acct, accountLoadSeq.get())
                    postNotice(R.string.crop_hb_storage_reset_done)
                } else {
                    postNotice(R.string.crop_hb_save_failed)
                }
            }
        }
    }

    private fun applyMutationResult(
        accountKey: String,
        result: com.aliothmoon.maafw.crop.CropProgressMutationResult,
        undoSnapshot: Set<Int>? = null,
        clearUndo: Boolean = false,
    ) {
        if (accountKey != _uiState.value.activeAccountKey) return
        val blocked = progressStore.isPersistBlocked(accountKey)
        if (!result.writeResult.ok) {
            postNotice(R.string.crop_hb_save_failed)
        }
        _uiState.update { cur ->
            val nextUndo = when {
                !result.writeResult.ok -> cur.undoOwnedFruitIds
                undoSnapshot != null -> undoSnapshot
                clearUndo -> null
                else -> cur.undoOwnedFruitIds
            }
            recomputeCatalogRows(
                cur.copy(
                    progress = result.state,
                    storageBlocked = blocked,
                    undoOwnedFruitIds = nextUndo,
                    progressUndoState = progressUndoByAccount[accountKey] ?: HandbookProgressUndoState.EMPTY,
                ),
            )
        }
    }

    // ---------- Tab 2: 焕彩诱变与九宫格模拟器 ----------

    fun selectRadiantCrop(seedId: Int, mutantIndex: Int = 0) {
        val crop = CropCatalog.bySeedId(seedId) ?: return
        val safeIdx = mutantIndex.coerceIn(0, (crop.mutants.size - 1).coerceAtLeast(0))
        _uiState.update {
            it.copy(
                radiantCropSeedId = seedId,
                radiantMutantIndex = safeIdx,
            )
        }
    }

    fun selectRadiantMutant(index: Int) {
        _uiState.update { cur ->
            val maxIdx = (cur.radiantCrop.mutants.size - 1).coerceAtLeast(0)
            cur.copy(radiantMutantIndex = index.coerceIn(0, maxIdx))
        }
    }

    fun selectBrush(brush: MutantColorTag?) {
        _uiState.update { it.copy(selectedBrush = brush) }
    }

    fun tapNineGridCell(cellIndex: Int) {
        if (cellIndex !in 0..<CropFormationAndRadiantEngine.NINE_GRID_SIZE ||
            cellIndex == CropFormationAndRadiantEngine.NINE_GRID_CENTER_INDEX
        ) {
            return
        }
        _uiState.update { cur ->
            val nextGrid = cur.nineGrid.toMutableList()
            val brush = cur.selectedBrush
            nextGrid[cellIndex] = if (brush == null || nextGrid[cellIndex] == brush) null else brush
            val nextTags = CropFormationAndRadiantEngine.countSurroundingFromNineGrid(nextGrid)
            cur.copy(nineGrid = nextGrid, surroundingTags = nextTags)
        }
    }

    fun adjustSurroundingTag(tag: MutantColorTag, delta: Int) {
        _uiState.update { cur ->
            val currentVal = cur.surroundingTags[tag] ?: 0
            // 九宫格周围仅有 8 个外圈格位，增量按剩余可用格数夹紧，确保 6 色总和严格 <= 8。
            val otherTagsSum = cur.surroundingTags.entries.sumOf { (k, v) ->
                if (k == tag) 0 else v.coerceAtLeast(0)
            }
            val remaining = (CropFormationAndRadiantEngine.MAX_SURROUNDING_SLOTS - otherTagsSum)
                .coerceAtLeast(0)
            val nextVal = if (delta > 0) {
                (currentVal + delta).coerceIn(0, remaining)
            } else {
                (currentVal + delta).coerceAtLeast(0)
            }
            if (nextVal == currentVal) return@update cur
            val nextTags = LinkedHashMap(cur.surroundingTags).apply { put(tag, nextVal) }
            val nextGrid = CropFormationAndRadiantEngine.nineGridFromSurroundingCounts(nextTags)
            cur.copy(surroundingTags = nextTags, nineGrid = nextGrid)
        }
    }

    fun applyOptimalSurroundingForMutant(index: Int) {
        _uiState.update { cur ->
            val crop = cur.radiantCrop
            val safeIdx = index.coerceIn(0, (crop.mutants.size - 1).coerceAtLeast(0))
            val mutant = crop.mutants[safeIdx]
            val optimalTags = CropFormationAndRadiantEngine.optimalSurroundingForMutant(mutant)
            val nextGrid = CropFormationAndRadiantEngine.nineGridFromSurroundingCounts(optimalTags)
            cur.copy(
                radiantMutantIndex = safeIdx,
                surroundingTags = optimalTags,
                nineGrid = nextGrid,
                selectedBrush = mutant.colorTags.firstOrNull() ?: cur.selectedBrush,
            )
        }
    }

    fun resetSurroundingTags() {
        _uiState.update {
            it.copy(
                surroundingTags = CropFormationAndRadiantEngine.emptySurroundingTags(),
                nineGrid = CropFormationAndRadiantEngine.emptyNineGrid(),
            )
        }
    }

    fun selectFormation(formationId: CropFormationId) {
        _uiState.update { it.copy(formationId = formationId) }
    }

    // ---------- Tab 3: 进度子视图 ----------

    fun selectProgressSubTab(subTab: CropProgressSubTab) {
        _uiState.update { it.copy(progressSubTab = subTab) }
    }

    // ---------- Tab 4: 菜市行情 ----------

    fun setMarketUseLocalTz(useLocal: Boolean) {
        _marketNowMs.value = clock()
        _uiState.update { it.copy(marketUseLocalTz = useLocal) }
    }

    fun selectMarketCrop(seedId: Int) {
        val crop = CropCatalog.bySeedId(seedId) ?: return
        if (!crop.inCropMarket) return
        _uiState.update { it.copy(marketCropSeedId = seedId) }
    }

    fun setMarketQuantity(quantity: Int) {
        _uiState.update { it.copy(marketQuantity = quantity.coerceIn(0, 999)) }
    }

    fun setMarketDailyUsed(used: Int) {
        _uiState.update { it.copy(marketDailyUsed = used.coerceIn(0, CropMarketCalculator.DAILY_TOTAL_LIMIT)) }
    }

    fun setMarketOwnPricePct(pct: Int) {
        val snapped = snapPricePct(pct)
        _uiState.update { it.copy(marketOwnPricePct = snapped) }
    }

    fun setMarketFriendPricePct(pct: Int) {
        val snapped = snapPricePct(pct)
        _uiState.update { it.copy(marketFriendPricePct = snapped) }
    }

    fun setMarketIsCurrentPeriod(isCurrent: Boolean) {
        _uiState.update { it.copy(marketIsCurrentPeriod = isCurrent) }
    }

    fun setMarketUseKingUnit(useKing: Boolean) {
        _uiState.update { it.copy(marketUseKingUnit = useKing) }
    }

    fun addCurrentToMarketBasket() {
        _uiState.update { cur ->
            val offer = CropMarketStockOffer(
                crop = cur.marketCrop,
                quantity = cur.marketQuantity.coerceAtLeast(1),
                ownPricePct = cur.marketOwnPricePct,
                friendPricePct = cur.marketFriendPricePct,
                isCurrentPeriod = cur.marketIsCurrentPeriod,
                useKingUnit = cur.marketUseKingUnit,
            )
            val updated = cur.marketBasketOffers
                .filterNot { it.crop.seedId == offer.crop.seedId } + offer
            cur.copy(marketBasketOffers = updated)
        }
    }

    fun removeMarketBasketOffer(seedId: Int) {
        _uiState.update { cur ->
            cur.copy(marketBasketOffers = cur.marketBasketOffers.filterNot { it.crop.seedId == seedId })
        }
    }

    fun clearMarketBasket() {
        _uiState.update { it.copy(marketBasketOffers = emptyList()) }
    }

    // ---------- 内部行构建 ----------

    private fun buildInitialState(
        initialTab: CropWorkbenchTab,
        initialCropSeedId: Int?,
        registry: AccountRegistrySnapshot,
    ): CropWorkbenchUiState {
        val activeKey = registry.activeAccountKey.ifBlank { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
        return recomputeCatalogRows(
            CropWorkbenchUiState(
                activeTab = initialTab,
                activeAccountKey = activeKey,
                accounts = registry.accounts,
                progress = AccountCropProgress(activeKey),
                detailSeedId = initialCropSeedId,
            ),
        )
    }

    private fun recomputeCatalogRows(state: CropWorkbenchUiState): CropWorkbenchUiState {
        val owned = state.progress.ownedFruitIds
        val allRows = CropCatalog.ALL_CROPS.map { crop ->
            val normalId = crop.normalFruit?.id
            val planted = normalId != null && normalId in owned
            val formsOwned = crop.fruits.count { it.id in owned }
            CropCatalogRowUi(
                crop = crop,
                planted = planted,
                ownedFormsCount = formsOwned,
                totalFormsCount = crop.fruits.size,
            )
        }
        val plantedCount = allRows.count { it.planted }
        val trimmedQuery = state.query.trim()
        val matchingSeeds = if (trimmedQuery.isEmpty()) {
            null
        } else {
            CropCatalog.searchCrops(trimmedQuery, textMatcher).mapTo(HashSet()) { it.seedId }
        }
        val visibleRows = allRows.filter { row ->
            val matchesQuery = matchingSeeds == null || row.crop.seedId in matchingSeeds
            val matchesProgress = when (state.progressFilter) {
                CropProgressFilter.ALL -> true
                CropProgressFilter.MISSING -> !row.planted
                CropProgressFilter.OWNED -> row.planted
            }
            matchesQuery && matchesProgress
        }
        return state.copy(
            allRows = allRows,
            visibleRows = visibleRows,
            plantedCount = plantedCount,
        )
    }

    private fun snapPricePct(raw: Int): Int {
        val clamped = raw.coerceIn(CropMarketCalculator.MIN_PRICE_PCT, CropMarketCalculator.MAX_PRICE_PCT)
        val step = CropMarketCalculator.PRICE_STEP_PCT
        return ((clamped + step / 2) / step) * step
    }

    companion object {
        fun defaultFactory(
            context: Context,
            initialTab: CropWorkbenchTab = CropWorkbenchTab.HANDBOOK,
            initialCropSeedId: Int? = null,
            progressStore: CropProgressStore? = null,
        ): ViewModelProvider.Factory {
            val appContext = context.applicationContext
            val resolvedStore = progressStore ?: CropProgressStore(appContext)
            val singletonCollectionStore = (appContext as? MaaFwApp)
                ?.getOrCreateRecipeCollectionStore(deferInitialLoad = true)
            return object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T {
                    return CropWorkbenchViewModel(
                        progressStore = resolvedStore,
                        cookingLoader = { loadCookingCatalogsFromApp(appContext) },
                        initialTab = initialTab,
                        initialCropSeedId = initialCropSeedId,
                        recipeCollectionStore = singletonCollectionStore,
                        recipeCollectedIdsLoader = { accountKey ->
                            loadRecipeCollectedIdsForAccount(appContext, accountKey, singletonCollectionStore)
                        },
                    ) as T
                }
            }
        }

        private fun loadCookingCatalogsFromApp(appContext: Context): CropCookingLinkBundle {
            val recipes = runCatching { CookingPlanner.loadCatalogFromAssets(appContext) }
                .getOrDefault(emptyList())
            val details = runCatching { CookingDetailsCatalog.fromAssets(appContext) }
                .getOrDefault(CookingDetailsCatalog.EMPTY)
            return CropCookingLinkBundle(
                recipes = recipes,
                details = details,
            )
        }

        private fun resolveBackpackDirForAccount(appContext: Context, accountKey: String): File {
            AccountScopedStatsBus.currentManager()?.let { mgr ->
                return mgr.backpackDirFor(accountKey)
            }
            val statsRoot = AppPaths.storageLayoutOrNull()?.accountStatsDir
                ?: File(appContext.filesDir, "account_stats")
            return if (accountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
                File(statsRoot, AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME)
            } else {
                val safeKey = accountKey.replace(Regex("[^A-Za-z0-9._-]"), "_")
                File(File(File(statsRoot, "accounts"), safeKey), "backpack")
            }
        }

        private fun loadRecipeCollectedIdsForAccount(
            appContext: Context,
            accountKey: String,
            singletonStore: RecipeCollectionStore?,
        ): Set<String> {
            val globalKey = AccountScopedStatsBus.registryState.value.activeAccountKey
                .ifBlank { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
            if (singletonStore != null && accountKey == globalKey) {
                return runCatching { singletonStore.ensureLoaded().collectedIds }
                    .getOrDefault(emptySet())
            }
            val dir = resolveBackpackDirForAccount(appContext, accountKey)
            if (singletonStore != null &&
                runCatching { singletonStore.activeDir().canonicalFile == dir.canonicalFile }.getOrDefault(false)
            ) {
                return runCatching { singletonStore.ensureLoaded().collectedIds }
                    .getOrDefault(emptySet())
            }
            return runCatching {
                RecipeCollectionStore(initialDir = dir, deferInitialLoad = true)
                    .ensureLoaded()
                    .collectedIds
            }.getOrDefault(emptySet())
        }
    }
}
