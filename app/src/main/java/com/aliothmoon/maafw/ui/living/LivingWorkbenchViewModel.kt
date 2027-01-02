package com.aliothmoon.maafw.ui.living

import android.content.Context
import androidx.annotation.StringRes
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.backpack.BackpackInventoryState
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagSectionState
import com.aliothmoon.maafw.backpack.BagShelves
import com.aliothmoon.maafw.backpack.HeldCount
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.NO_STAR_LEVEL
import com.aliothmoon.maafw.crafting.CraftEarnings
import com.aliothmoon.maafw.crafting.CraftEstimate
import com.aliothmoon.maafw.crafting.CraftMaterial
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftProfit
import com.aliothmoon.maafw.crafting.CraftProfitCalculator
import com.aliothmoon.maafw.crafting.CraftQueueEntry
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeState
import com.aliothmoon.maafw.crafting.CraftQueueRuntimeStore
import com.aliothmoon.maafw.crafting.CraftableFurnitureItem
import com.aliothmoon.maafw.crafting.MAX_CRAFT_KINDS
import com.aliothmoon.maafw.crafting.MaterialCategory
import com.aliothmoon.maafw.crafting.MaterialShelf
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.living.AccountWishlistState
import com.aliothmoon.maafw.living.CraftEntry
import com.aliothmoon.maafw.living.CraftImportDraft
import com.aliothmoon.maafw.living.CraftImportRejectReason
import com.aliothmoon.maafw.living.CraftQueueStore
import com.aliothmoon.maafw.living.FinishedInventory
import com.aliothmoon.maafw.living.FinishedStockEntry
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.LivingItem
import com.aliothmoon.maafw.living.LivingWayOption
import com.aliothmoon.maafw.living.PresetEditStatus
import com.aliothmoon.maafw.living.WishItem
import com.aliothmoon.maafw.living.WishMaterialNeed
import com.aliothmoon.maafw.living.WishPreferredWay
import com.aliothmoon.maafw.living.WishPrice
import com.aliothmoon.maafw.living.WishSection
import com.aliothmoon.maafw.living.WishSourceGroup
import com.aliothmoon.maafw.living.WishlistStore
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.ui.handbook.ClearableFilterSnapshot
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import com.aliothmoon.maafw.ui.handbook.HandbookProgressGroup
import com.aliothmoon.maafw.ui.handbook.HandbookProgressUndoState
import com.aliothmoon.maafw.ui.handbook.ProgressBatchAction
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryRuntime
import com.aliothmoon.maafw.util.PinyinSearch
import java.io.File
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 生活与制造总工作台 4 个顶层页签。 */
enum class LivingWorkbenchTab(@param:StringRes val labelRes: Int) {
    CATALOG(R.string.living_tab_catalog),
    WISHLIST(R.string.living_tab_wishlist),
    BACKPACK(R.string.living_tab_backpack),
    CRAFT_QUEUE(R.string.living_tab_craft_queue),
}

/** 图鉴页收集状态筛选。 */
enum class LivingCollectionFilter {
    ALL,
    COLLECTED,
    UNCOLLECTED,
}

/** 背包与材料库存页签内的双视图切换。 */
enum class LivingStockSubMode {
    CRAFT_MATERIALS,
    BACKPACK_TABS,
}

/** Tab 1 图鉴筛选状态（兼容单选旧字段与 PR #1897 多选/反选/多友邻送礼组合）。 */
data class LivingCatalogFilter(
    val query: String = "",
    val kind: String? = null,
    val set: String? = null,
    val wayGroup: String? = null,
    val subWay: String? = null,
    val collection: LivingCollectionFilter = LivingCollectionFilter.ALL,
    val craftableOnly: Boolean = false,
    val qualities: HandbookMultiSelection<Int> = HandbookMultiSelection.empty(),
    val kindSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val setSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val wayGroupSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val subWaySelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val styleSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val colorSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val materialSelection: HandbookMultiSelection<String> = HandbookMultiSelection.empty(),
    val neighborGiftFilter: MultiNeighborGiftFilter = MultiNeighborGiftFilter.EMPTY,
) {
    val effectiveKinds: HandbookMultiSelection<String>
        get() = if (!kindSelection.isEmpty) kindSelection
        else kind?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val effectiveSets: HandbookMultiSelection<String>
        get() = if (!setSelection.isEmpty) setSelection
        else set?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val effectiveWayGroups: HandbookMultiSelection<String>
        get() = if (!wayGroupSelection.isEmpty) wayGroupSelection
        else wayGroup?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val effectiveSubWays: HandbookMultiSelection<String>
        get() = if (!subWaySelection.isEmpty) subWaySelection
        else subWay?.let { HandbookMultiSelection(included = linkedSetOf(it)) } ?: HandbookMultiSelection.empty()

    val hasActiveFilters: Boolean
        get() = query.isNotBlank() ||
            !effectiveKinds.isEmpty ||
            !effectiveSets.isEmpty ||
            !effectiveWayGroups.isEmpty ||
            !effectiveSubWays.isEmpty ||
            !qualities.isEmpty ||
            !styleSelection.isEmpty ||
            !colorSelection.isEmpty ||
            !materialSelection.isEmpty ||
            neighborGiftFilter.isActive ||
            collection != LivingCollectionFilter.ALL ||
            craftableOnly
}

/** 图鉴下拉选项（分类 / 套组）。 */
data class LivingFilterOption(
    val key: String,
    val label: String,
    val count: Int,
)

/** Tab 1 单条展示模型。 */
data class LivingCatalogRowUi(
    val item: LivingItem,
    val kindName: String,
    val collected: Boolean,
    val inBackpackCount: Int?,
    val wishCount: Int,
    val unitProfit: Int?,
    val isGiftBoxItem: Boolean,
    val craftSummary: String,
)

/** Tab 3 104 种手工材料库存单行模型。 */
data class LivingMaterialStockRowUi(
    val material: CraftMaterial,
    val shelf: MaterialShelf,
    val held: HeldCount,
    val queueNeed: Int,
    val shortBy: Int?,
    val isShort: Boolean,
    val isStarred: Boolean,
)

/** Tab 3 6 页签背包单条展示模型。 */
data class LivingBagItemRowUi(
    val itemId: String,
    val displayName: String,
    val count: Int?,
    val carried: Boolean,
    val edited: Boolean,
)

/** Tab 4 当前制作队列单行模型。 */
data class LivingCraftQueueRowUi(
    val entry: CraftQueueEntry,
    val name: String,
    val quality: Int,
    val materialsSummary: String,
    val unitProfit: Int?,
    val subtotalProfit: Int?,
    val possibleCount: Int?,
    val inBackpackCount: Int?,
)

/** Tab 4 家具制造收益排行单行模型。 */
data class LivingProfitRankRowUi(
    val item: CraftableFurnitureItem,
    val profit: CraftProfit,
    val inQueueCount: Int,
    val materialsSummary: String,
)

/** 工作台一次性提示横幅 / Snackbar 事件。 */
data class LivingNotice(
    @param:StringRes val messageRes: Int,
    val formatArgs: List<Any> = emptyList(),
    val token: Long,
)

/** 离线图鉴数据聚合包（零 Android 耦合，便于 JVM 单元测试直接从本地文件加载）。 */
data class LivingWorkbenchCatalogBundle(
    val furnitureCatalog: LivingCatalog,
    val clothingCatalog: LivingCatalog,
    val craftCatalog: CraftMaterialCatalog,
    val cookingCatalog: CookingDetailsCatalog = CookingDetailsCatalog.EMPTY,
    val neighborCatalog: NeighborGiftCatalog? = null,
) {
    companion object {
        val EMPTY = LivingWorkbenchCatalogBundle(
            furnitureCatalog = LivingCatalog.empty(LivingCatalogId.FURNITURE),
            clothingCatalog = LivingCatalog.empty(LivingCatalogId.CLOTHING),
            craftCatalog = CraftMaterialCatalog(emptyMap(), emptyMap(), emptyMap()),
            cookingCatalog = CookingDetailsCatalog.EMPTY,
            neighborCatalog = null,
        )

        fun fromAssets(context: Context): LivingWorkbenchCatalogBundle {
            val assets = context.applicationContext.assets
            val furniture = LivingCatalog.fromAssets(assets, LivingCatalogId.FURNITURE)
            val clothing = LivingCatalog.fromAssets(assets, LivingCatalogId.CLOTHING)
            val craft = CraftMaterialCatalog.fromAssets(assets)
            val cooking = runCatching { CookingDetailsCatalog.fromAssets(context) }
                .getOrDefault(CookingDetailsCatalog.EMPTY)
            val neighbor = runCatching { NeighborDirectoryRuntime.loadCatalogFromAssets(context) }
                .getOrNull()
            return LivingWorkbenchCatalogBundle(
                furnitureCatalog = furniture,
                clothingCatalog = clothing,
                craftCatalog = craft,
                cookingCatalog = cooking,
                neighborCatalog = neighbor,
            )
        }
    }
}

/** 生活与制造总工作台不可变 UI 总状态。 */
data class LivingWorkbenchUiState(
    val loading: Boolean = true,
    val activeTab: LivingWorkbenchTab = LivingWorkbenchTab.CATALOG,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    val storageBlocked: Boolean = false,
    val notice: LivingNotice? = null,
    // Tab 1: 家具与服饰图鉴
    val activeCatalogId: LivingCatalogId = LivingCatalogId.FURNITURE,
    val furnitureTotal: Int = 0,
    val clothingTotal: Int = 0,
    val furnitureCollectedCount: Int = 0,
    val clothingCollectedCount: Int = 0,
    val catalogFilterSnapshot: ClearableFilterSnapshot<LivingCatalogFilter> =
        ClearableFilterSnapshot(LivingCatalogFilter()),
    val kindOptions: List<LivingFilterOption> = emptyList(),
    val setOptions: List<LivingFilterOption> = emptyList(),
    val wayOptions: List<LivingWayOption> = emptyList(),
    val qualityOptions: List<LivingFilterOption> = emptyList(),
    val styleOptions: List<LivingFilterOption> = emptyList(),
    val colorOptions: List<LivingFilterOption> = emptyList(),
    val materialOptions: List<LivingFilterOption> = emptyList(),
    val neighborOptions: List<Pair<String, String>> = emptyList(),
    val activeAllItemIds: List<String> = emptyList(),
    val activeCollectedIds: Set<String> = emptySet(),
    val progressKindGroups: List<HandbookProgressGroup> = emptyList(),
    val progressSetGroups: List<HandbookProgressGroup> = emptyList(),
    val progressNoSetItemIds: List<String> = emptyList(),
    val activeProgressUndoState: HandbookProgressUndoState = HandbookProgressUndoState.EMPTY,
    val filteredCatalogRows: List<LivingCatalogRowUi> = emptyList(),
    val detailItemId: String? = null,
    // Tab 2: 愿望单
    val wishlistAccountId: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val wishTotalDistinct: Int = 0,
    val wishGroups: List<WishSourceGroup> = emptyList(),
    val wishCurrencyTotals: List<WishPrice> = emptyList(),
    val wishCraftMaterials: List<WishMaterialNeed> = emptyList(),
    val craftableWishCount: Int = 0,
    val finishedInventory: FinishedInventory = FinishedInventory(),
    val wishImportDraft: CraftImportDraft? = null,
    // Tab 3: 背包与 104 种手工材料库存
    val stockSubMode: LivingStockSubMode = LivingStockSubMode.CRAFT_MATERIALS,
    val stockQuery: String = "",
    val stockCategory: MaterialCategory? = null,
    val stockMissingOnly: Boolean = false,
    val stockStockedOnly: Boolean = false,
    val materialStockRows: List<LivingMaterialStockRowUi> = emptyList(),
    val totalCraftMaterials: Int = 0,
    val heldCraftMaterials: Int = 0,
    val shortCraftMaterials: Int = 0,
    val selectedBagSection: BagSectionId = BagSectionId.PLANTING,
    val bagSectionStates: Map<BagSectionId, BagSectionState> = emptyMap(),
    val bagSectionRows: List<LivingBagItemRowUi> = emptyList(),
    // Tab 4: 手工制造队列与收益
    val craftQueueRows: List<LivingCraftQueueRowUi> = emptyList(),
    val craftEstimate: CraftEstimate = CraftEstimate(emptyList(), emptyMap()),
    val craftEarnings: CraftEarnings = CraftEarnings(emptyMap(), null, 0),
    val craftAddQuery: String = "",
    val craftAddSuggestions: List<CraftableFurnitureItem> = emptyList(),
    val profitRankQuery: String = "",
    val profitRankingRows: List<LivingProfitRankRowUi> = emptyList(),
    val presets: Map<String, List<CraftEntry>> = emptyMap(),
    val maxQueueKinds: Int = MAX_CRAFT_KINDS,
) {
    val catalogFilter: LivingCatalogFilter
        get() = catalogFilterSnapshot.current

    val canUndoClearCatalogFilters: Boolean
        get() = catalogFilterSnapshot.canUndoClear

    val activeCatalogTotal: Int
        get() = if (activeCatalogId == LivingCatalogId.FURNITURE) furnitureTotal else clothingTotal

    val activeCatalogCollectedCount: Int
        get() = if (activeCatalogId == LivingCatalogId.FURNITURE) furnitureCollectedCount else clothingCollectedCount

    val selectedDetailRow: LivingCatalogRowUi?
        get() = detailItemId?.let { id -> filteredCatalogRows.firstOrNull { it.item.itemId == id } }
}

/**
 * 生活与制造总工作台 ViewModel：
 * 统一衔接 `LivingCatalog`、`WishlistStore`、`BackpackInventoryStore`、`CookingBackpackStore`、
 * `CraftMaterialCatalog`、`CraftProfitCalculator`、`CraftQueueStore`、`CraftQueueRuntimeStore` 与全局 `PinyinSearch`。
 */
class LivingWorkbenchViewModel(
    private val catalogLoader: suspend () -> LivingWorkbenchCatalogBundle,
    private val wishlistStore: WishlistStore,
    private val backpackStore: BackpackInventoryStore,
    private val cookingStore: CookingBackpackStore,
    private val craftQueueStore: CraftQueueStore,
    private val craftRuntimeStore: CraftQueueRuntimeStore,
    private val accountRegistryFlow: StateFlow<AccountRegistrySnapshot> = AccountScopedStatsBus.registryState,
    private val albumStateFlow: StateFlow<AlbumProgressSnapshot> = AlbumProgressBus.state,
    initialTab: LivingWorkbenchTab = LivingWorkbenchTab.CATALOG,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val computeDispatcher: CoroutineDispatcher = Dispatchers.Default,
    private val clock: () -> Long = System::currentTimeMillis,
    private val livingCollectionStore: LivingCollectionStore = LivingCollectionStore(rootDir = null, clock = clock),
) : ViewModel() {

    private val noticeSeq = AtomicLong(1L)
    private val sessionSeq = AtomicLong(1L)
    private val rebuildSeq = AtomicLong(0L)
    private val wishlistLoadSeq = AtomicLong(0L)
    /** 串行化全部图鉴收集/进度批操作与账号切载读写，防快速连点乱序写回或撤销失步（#1903）。 */
    private val progressIoMutex = Mutex()
    private var rebuildJob: Job? = null

    private var catalogs: LivingWorkbenchCatalogBundle = LivingWorkbenchCatalogBundle.EMPTY
    private var allProfitRanking: List<Pair<CraftableFurnitureItem, CraftProfit>> = emptyList()
    private var wishlistState: AccountWishlistState = AccountWishlistState(
        accountId = accountRegistryFlow.value.activeAccountKey,
    )
    private var livingCollectionState: AccountLivingCollectionState = AccountLivingCollectionState(
        accountId = accountRegistryFlow.value.activeAccountKey,
    )
    private val progressUndoByScope = LinkedHashMap<Pair<String, LivingCatalogId>, HandbookProgressUndoState>()
    private var cachedPresets: Map<String, List<CraftEntry>> = emptyMap()
    private var latestBackpackState: BackpackInventoryState = backpackStore.state.value
    private var latestCookingState: CookingBackpackState = cookingStore.state.value
    private var latestCraftRuntimeState: CraftQueueRuntimeState = craftRuntimeStore.state.value
    private var latestAlbumSnapshot: AlbumProgressSnapshot = albumStateFlow.value
    private var latestRegistry: AccountRegistrySnapshot = accountRegistryFlow.value

    private val _uiState = MutableStateFlow(
        LivingWorkbenchUiState(
            loading = true,
            activeTab = initialTab,
            activeAccountKey = latestRegistry.activeAccountKey,
            accounts = latestRegistry.accounts,
            wishlistAccountId = latestRegistry.activeAccountKey,
        ),
    )
    val uiState: StateFlow<LivingWorkbenchUiState> = _uiState.asStateFlow()

    init {
        initializeAndObserve()
    }

    private fun initializeAndObserve() {
        viewModelScope.launch {
            val loadedBundle = try {
                withContext(ioDispatcher) {
                    backpackStore.ensureLoaded()
                    cookingStore.ensureLoaded()
                    craftRuntimeStore.ensureLoaded()
                    val bundle = catalogLoader()
                    val acctId = accountRegistryFlow.value.activeAccountKey
                    val loadedWishlist = wishlistStore.load(acctId)
                    val loadedPresets = craftQueueStore.loadPresets()
                    livingCollectionState = livingCollectionStore.load(acctId)
                    // 若运行态队列为空而旧版 CraftQueueStore 存在队列，做一次温和承接不丢数据
                    if (craftRuntimeStore.state.value.entries.isEmpty()) {
                        val legacyQueue = craftQueueStore.loadQueue()
                        if (legacyQueue.isNotEmpty()) {
                            craftRuntimeStore.atLeastCrafts(
                                legacyQueue.map { CraftQueueEntry(it.id, clampUiCraftCount(it.count)) },
                            )
                        }
                    }
                    Triple(bundle, loadedWishlist, loadedPresets)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.e(e, "LivingWorkbenchViewModel: failed to load catalogs/stores")
                _uiState.update { it.copy(loading = false) }
                return@launch
            }

            catalogs = loadedBundle.first
            if (loadedBundle.second.accountId == _uiState.value.wishlistAccountId) {
                wishlistState = loadedBundle.second
            }
            cachedPresets = loadedBundle.third
            allProfitRanking = withContext(computeDispatcher) {
                computeAllProfitRankings(catalogs.craftCatalog)
            }
            latestBackpackState = backpackStore.state.value
            latestCookingState = cookingStore.state.value
            latestCraftRuntimeState = craftRuntimeStore.state.value
            latestAlbumSnapshot = albumStateFlow.value
            latestRegistry = accountRegistryFlow.value

            scheduleRebuild(loading = false)

            // 监听背包、料理食材、制造队列、图鉴收集态与账号切换实时刷新 UI
            launch {
                combine(
                    backpackStore.state,
                    cookingStore.state,
                    craftRuntimeStore.state,
                    albumStateFlow,
                    accountRegistryFlow,
                ) { bag, cooking, craftRt, album, reg ->
                    LiveInputs(bag, cooking, craftRt, album, reg)
                }.collectLatest { inputs ->
                    val prevActiveAccount = latestRegistry.activeAccountKey
                    latestBackpackState = inputs.bag
                    latestCookingState = inputs.cooking
                    latestCraftRuntimeState = inputs.craftRt
                    latestAlbumSnapshot = inputs.album
                    latestRegistry = inputs.registry

                    if (inputs.registry.activeAccountKey != prevActiveAccount) {
                        val nextAcct = inputs.registry.activeAccountKey
                        progressIoMutex.withLock {
                            val loadedCol = withContext(ioDispatcher) { livingCollectionStore.load(nextAcct) }
                            if (latestRegistry.activeAccountKey == nextAcct) {
                                livingCollectionState = loadedCol
                            }
                        }
                        if (_uiState.value.wishlistAccountId == prevActiveAccount) {
                            val loadSeq = wishlistLoadSeq.incrementAndGet()
                            _uiState.update {
                                it.copy(
                                    activeAccountKey = nextAcct,
                                    wishlistAccountId = nextAcct,
                                    accounts = inputs.registry.accounts,
                                    wishImportDraft = null,
                                    activeProgressUndoState = progressUndoByScope[nextAcct to it.activeCatalogId]
                                        ?: HandbookProgressUndoState.EMPTY,
                                )
                            }
                            val loaded = withContext(ioDispatcher) { wishlistStore.load(nextAcct) }
                            if (loadSeq == wishlistLoadSeq.get() && _uiState.value.wishlistAccountId == nextAcct) {
                                wishlistState = loaded
                            }
                        } else {
                            _uiState.update {
                                it.copy(
                                    activeAccountKey = nextAcct,
                                    accounts = inputs.registry.accounts,
                                    activeProgressUndoState = progressUndoByScope[nextAcct to it.activeCatalogId]
                                        ?: HandbookProgressUndoState.EMPTY,
                                )
                            }
                        }
                    } else {
                        _uiState.update {
                            it.copy(
                                activeAccountKey = inputs.registry.activeAccountKey,
                                accounts = inputs.registry.accounts,
                            )
                        }
                    }
                    scheduleRebuild(loading = false)
                }
            }
        }
    }

    private data class LiveInputs(
        val bag: BackpackInventoryState,
        val cooking: CookingBackpackState,
        val craftRt: CraftQueueRuntimeState,
        val album: AlbumProgressSnapshot,
        val registry: AccountRegistrySnapshot,
    )

    // ---------- 顶层与提示 ----------

    fun selectTab(tab: LivingWorkbenchTab) {
        if (_uiState.value.activeTab == tab) return
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun clearNotice() {
        if (_uiState.value.notice != null) {
            _uiState.update { it.copy(notice = null) }
        }
    }

    private fun postNotice(@StringRes resId: Int, vararg args: Any) {
        _uiState.update {
            it.copy(
                notice = LivingNotice(
                    messageRes = resId,
                    formatArgs = args.toList(),
                    token = noticeSeq.getAndIncrement(),
                ),
            )
        }
    }

    // ---------- Tab 1: 家具与服饰图鉴 ----------

    fun selectCatalog(catalogId: LivingCatalogId) {
        if (_uiState.value.activeCatalogId == catalogId) return
        _uiState.update { cur ->
            val nextFilter = cur.catalogFilter.copy(
                kind = null,
                set = null,
                wayGroup = null,
                subWay = null,
                craftableOnly = false,
                kindSelection = HandbookMultiSelection.empty(),
                setSelection = HandbookMultiSelection.empty(),
                wayGroupSelection = HandbookMultiSelection.empty(),
                subWaySelection = HandbookMultiSelection.empty(),
                styleSelection = HandbookMultiSelection.empty(),
                colorSelection = HandbookMultiSelection.empty(),
                materialSelection = HandbookMultiSelection.empty(),
            )
            cur.copy(
                activeCatalogId = catalogId,
                catalogFilterSnapshot = ClearableFilterSnapshot(nextFilter),
                activeProgressUndoState = progressUndoByScope[cur.activeAccountKey to catalogId]
                    ?: HandbookProgressUndoState.EMPTY,
                detailItemId = null,
            )
        }
        scheduleRebuild(loading = false)
    }

    fun updateCatalogFilter(transform: (LivingCatalogFilter) -> LivingCatalogFilter) {
        var changed = false
        _uiState.update { cur ->
            val prev = cur.catalogFilter
            val next = transform(prev)
            if (next == prev) {
                cur
            } else {
                changed = true
                val normalized = normalizeSubWaysForWayGroups(cur.activeCatalogId, prev, next)
                cur.copy(catalogFilterSnapshot = cur.catalogFilterSnapshot.mutate(normalized))
            }
        }
        if (changed) {
            scheduleRebuild(loading = false)
        }
    }

    fun resetCatalogFilters() {
        _uiState.update { cur ->
            cur.copy(catalogFilterSnapshot = cur.catalogFilterSnapshot.clearAll(LivingCatalogFilter()))
        }
        scheduleRebuild(loading = false)
    }

    /** 原位撤销「清空筛选」（#1897）。 */
    fun undoClearCatalogFilters() {
        _uiState.update { cur ->
            if (!cur.canUndoClearCatalogFilters) cur
            else cur.copy(catalogFilterSnapshot = cur.catalogFilterSnapshot.undoClear())
        }
        scheduleRebuild(loading = false)
    }

    /** 逐项清除已生效筛选芯片（#1897）。 */
    fun removeCatalogFilterChip(chip: HandbookActiveFilterChip) {
        updateCatalogFilter { cur ->
            when (chip.groupKey) {
                CHIP_QUERY -> cur.copy(query = "")
                CHIP_COLLECTION -> cur.copy(collection = LivingCollectionFilter.ALL)
                CHIP_CRAFTABLE -> cur.copy(craftableOnly = false)
                CHIP_QUALITY -> chip.itemKey.toIntOrNull()?.let { q ->
                    cur.copy(qualities = cur.qualities.remove(q))
                } ?: cur
                CHIP_KIND -> cur.copy(
                    kind = null,
                    kindSelection = cur.effectiveKinds.remove(chip.itemKey),
                )
                CHIP_SET -> cur.copy(
                    set = null,
                    setSelection = cur.effectiveSets.remove(chip.itemKey),
                )
                CHIP_WAY_GROUP -> cur.copy(
                    wayGroup = null,
                    wayGroupSelection = cur.effectiveWayGroups.remove(chip.itemKey),
                )
                CHIP_SUB_WAY -> cur.copy(
                    subWay = null,
                    subWaySelection = cur.effectiveSubWays.remove(chip.itemKey),
                )
                CHIP_STYLE -> cur.copy(styleSelection = cur.styleSelection.remove(chip.itemKey))
                CHIP_COLOR -> cur.copy(colorSelection = cur.colorSelection.remove(chip.itemKey))
                CHIP_MATERIAL -> cur.copy(materialSelection = cur.materialSelection.remove(chip.itemKey))
                CHIP_NEIGHBOR -> cur.copy(
                    neighborGiftFilter = cur.neighborGiftFilter.removeNeighbor(chip.itemKey),
                )
                else -> cur
            }
        }
    }

    fun toggleNeighborGiftReaction(neighborId: String, reaction: GiftReaction, exclude: Boolean = false) {
        updateCatalogFilter { cur ->
            cur.copy(
                neighborGiftFilter = cur.neighborGiftFilter.toggleReaction(
                    neighborId = neighborId,
                    reaction = reaction,
                    exclude = exclude,
                ),
            )
        }
    }

    fun setNeighborGiftCombinator(combinator: MultiNeighborCombinator) {
        updateCatalogFilter { cur ->
            cur.copy(neighborGiftFilter = cur.neighborGiftFilter.copy(combinator = combinator))
        }
    }

    fun clearNeighborGiftFilter() {
        updateCatalogFilter { cur -> cur.copy(neighborGiftFilter = MultiNeighborGiftFilter.EMPTY) }
    }

    /** 点击家具/服饰图标直接切换收集状态，并使重叠分组的批操作撤销失效（#1903）。 */
    fun toggleItemCollected(itemId: String) {
        val accountKey = _uiState.value.activeAccountKey
        val catalogId = _uiState.value.activeCatalogId
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (accountKey != _uiState.value.activeAccountKey || catalogId != _uiState.value.activeCatalogId) {
                    return@withLock
                }
                val baseIds = baseAlbumCollectedIds(latestAlbumSnapshot, activeCatalogOf(catalogId))
                val currentColState = if (livingCollectionState.accountId == accountKey) {
                    livingCollectionState
                } else {
                    withContext(ioDispatcher) { livingCollectionStore.load(accountKey) }
                }
                val currentCollected = currentColState.resolveCollected(catalogId, baseIds)
                val currentlyCollected = itemId in currentCollected
                val targetStates = mapOf(itemId to !currentlyCollected)
                val res = withContext(ioDispatcher) {
                    livingCollectionStore.applyCollectedStates(
                        accountId = accountKey,
                        catalogId = catalogId,
                        targetStates = targetStates,
                        baseCollectedIds = baseIds,
                    )
                }
                if (!res.writeResult.ok) {
                    postNotice(R.string.living_craft_storage_error_banner)
                    return@withLock
                }
                if (accountKey == _uiState.value.activeAccountKey) {
                    livingCollectionState = res.state
                    val scopeKey = accountKey to catalogId
                    val nextUndo = (progressUndoByScope[scopeKey] ?: HandbookProgressUndoState.EMPTY)
                        .invalidateForExternalChange(setOf(itemId))
                    progressUndoByScope[scopeKey] = nextUndo
                    if (catalogId == _uiState.value.activeCatalogId) {
                        val updatedCollected = res.state.resolveCollected(catalogId, baseIds)
                        _uiState.update {
                            it.copy(
                                activeCollectedIds = updatedCollected,
                                activeProgressUndoState = nextUndo,
                            )
                        }
                    }
                    scheduleRebuild(loading = false)
                }
            }
        }
    }

    /** 页头进度明细弹窗批量全选/清空（按 `(accountKey, catalogId)` 维护独立原位撤销与重叠失效保护，#1903）。 */
    fun applyProgressBatch(targetKey: String, itemIds: List<String>, action: ProgressBatchAction) {
        val accountKey = _uiState.value.activeAccountKey
        val catalogId = _uiState.value.activeCatalogId
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (accountKey != _uiState.value.activeAccountKey || catalogId != _uiState.value.activeCatalogId) {
                    return@withLock
                }
                val scopeKey = accountKey to catalogId
                val baseIds = baseAlbumCollectedIds(latestAlbumSnapshot, activeCatalogOf(catalogId))
                val currentColState = if (livingCollectionState.accountId == accountKey) {
                    livingCollectionState
                } else {
                    withContext(ioDispatcher) { livingCollectionStore.load(accountKey) }
                }
                val currentCollected = currentColState.resolveCollected(catalogId, baseIds)
                val prevUndo = progressUndoByScope[scopeKey] ?: HandbookProgressUndoState.EMPTY
                val (nextUndo, nextCollected) = prevUndo.recordOperation(
                    targetKey = targetKey,
                    itemIds = itemIds,
                    currentCollectedIds = currentCollected,
                    action = action,
                )
                if (nextCollected == currentCollected) return@withLock
                val delta = LinkedHashMap<String, Boolean>()
                for (id in itemIds) {
                    val was = id in currentCollected
                    val now = id in nextCollected
                    if (was != now) delta[id] = now
                }
                if (delta.isEmpty()) return@withLock
                val res = withContext(ioDispatcher) {
                    livingCollectionStore.applyCollectedStates(
                        accountId = accountKey,
                        catalogId = catalogId,
                        targetStates = delta,
                        baseCollectedIds = baseIds,
                    )
                }
                if (!res.writeResult.ok) {
                    postNotice(R.string.living_craft_storage_error_banner)
                    return@withLock
                }
                if (accountKey == _uiState.value.activeAccountKey) {
                    livingCollectionState = res.state
                    progressUndoByScope[scopeKey] = nextUndo
                    if (catalogId == _uiState.value.activeCatalogId) {
                        val updatedCollected = res.state.resolveCollected(catalogId, baseIds)
                        _uiState.update {
                            it.copy(
                                activeCollectedIds = updatedCollected,
                                activeProgressUndoState = nextUndo,
                            )
                        }
                    }
                    scheduleRebuild(loading = false)
                }
            }
        }
    }

    /** 原位撤销指定分组或整本的最近一次批量操作（#1903）。 */
    fun undoProgressBatch(targetKey: String) {
        val accountKey = _uiState.value.activeAccountKey
        val catalogId = _uiState.value.activeCatalogId
        viewModelScope.launch {
            progressIoMutex.withLock {
                if (accountKey != _uiState.value.activeAccountKey || catalogId != _uiState.value.activeCatalogId) {
                    return@withLock
                }
                val scopeKey = accountKey to catalogId
                val prevUndo = progressUndoByScope[scopeKey] ?: return@withLock
                val entry = prevUndo.entryFor(targetKey) ?: return@withLock
                val baseIds = baseAlbumCollectedIds(latestAlbumSnapshot, activeCatalogOf(catalogId))
                val currentColState = if (livingCollectionState.accountId == accountKey) {
                    livingCollectionState
                } else {
                    withContext(ioDispatcher) { livingCollectionStore.load(accountKey) }
                }
                val currentCollected = currentColState.resolveCollected(catalogId, baseIds)
                val outcome = prevUndo.undoOperation(targetKey, currentCollected) ?: return@withLock
                val (nextUndo, _) = outcome
                val res = withContext(ioDispatcher) {
                    livingCollectionStore.applyCollectedStates(
                        accountId = accountKey,
                        catalogId = catalogId,
                        targetStates = entry.previousStates,
                        baseCollectedIds = baseIds,
                    )
                }
                if (!res.writeResult.ok) {
                    postNotice(R.string.living_craft_storage_error_banner)
                    return@withLock
                }
                if (accountKey == _uiState.value.activeAccountKey) {
                    livingCollectionState = res.state
                    progressUndoByScope[scopeKey] = nextUndo
                    if (catalogId == _uiState.value.activeCatalogId) {
                        val updatedCollected = res.state.resolveCollected(catalogId, baseIds)
                        _uiState.update {
                            it.copy(
                                activeCollectedIds = updatedCollected,
                                activeProgressUndoState = nextUndo,
                            )
                        }
                    }
                    scheduleRebuild(loading = false)
                }
            }
        }
    }

    private fun activeCatalogOf(catalogId: LivingCatalogId): LivingCatalog =
        if (catalogId == LivingCatalogId.FURNITURE) catalogs.furnitureCatalog else catalogs.clothingCatalog

    private fun normalizeSubWaysForWayGroups(
        catalogId: LivingCatalogId,
        prev: LivingCatalogFilter,
        next: LivingCatalogFilter,
    ): LivingCatalogFilter {
        if (prev.effectiveWayGroups == next.effectiveWayGroups) return next
        val allowedGroups = next.effectiveWayGroups
        if (allowedGroups.isEmpty) {
            return next.copy(subWay = null, subWaySelection = HandbookMultiSelection.empty())
        }
        val currentSub = next.effectiveSubWays
        val prunedIncluded = currentSub.included.filterTo(LinkedHashSet()) { w ->
            allowedGroups.matches(LivingCatalog.livingWayGroup(catalogId, w))
        }
        val prunedExcluded = currentSub.excluded.filterTo(LinkedHashSet()) { w ->
            allowedGroups.matches(LivingCatalog.livingWayGroup(catalogId, w))
        }
        val keptSub = next.subWay?.takeIf { w ->
            allowedGroups.matches(LivingCatalog.livingWayGroup(catalogId, w))
        }
        return next.copy(
            subWay = keptSub,
            subWaySelection = HandbookMultiSelection(prunedIncluded, prunedExcluded),
        )
    }

    fun openItemDetail(itemId: String?) {
        _uiState.update { it.copy(detailItemId = itemId) }
    }

    // ---------- Tab 2: 愿望单 ----------

    fun selectWishlistAccount(accountId: String) {
        val clean = accountId.trim().ifEmpty { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
        if (clean == _uiState.value.wishlistAccountId) return
        val loadSeq = wishlistLoadSeq.incrementAndGet()
        _uiState.update { it.copy(wishlistAccountId = clean, wishImportDraft = null) }
        viewModelScope.launch {
            val loaded = withContext(ioDispatcher) { wishlistStore.load(clean) }
            if (loadSeq != wishlistLoadSeq.get() || _uiState.value.wishlistAccountId != clean) {
                return@launch
            }
            wishlistState = loaded
            scheduleRebuild(loading = false)
        }
    }

    fun toggleWishlistItem(itemId: String) {
        val curAcct = _uiState.value.wishlistAccountId
        val existing = if (wishlistState.accountId == curAcct) {
            wishlistState.wishes[itemId]?.count ?: 0
        } else {
            0
        }
        setWishlistItemCount(itemId, if (existing > 0) 0 else 1)
    }

    fun setWishlistItemCount(itemId: String, count: Int, preferredWay: WishPreferredWay? = null) {
        val acctId = _uiState.value.wishlistAccountId
        viewModelScope.launch {
            val res = withContext(ioDispatcher) {
                wishlistStore.setWish(
                    accountId = acctId,
                    itemId = itemId,
                    count = count,
                    way = preferredWay,
                )
            }
            if (!res.writeResult.ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            if (acctId == _uiState.value.wishlistAccountId) {
                wishlistState = res.state
                scheduleRebuild(loading = false)
            }
        }
    }

    fun clearWishlist() {
        val acctId = _uiState.value.wishlistAccountId
        viewModelScope.launch {
            val res = withContext(ioDispatcher) { wishlistStore.clear(acctId) }
            if (!res.ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            if (acctId == _uiState.value.wishlistAccountId) {
                wishlistState = AccountWishlistState(accountId = acctId)
                scheduleRebuild(loading = false)
            }
        }
    }

    fun openWishImportPreview() {
        val curAcct = _uiState.value.wishlistAccountId
        val wishes = if (wishlistState.accountId == curAcct) wishlistState.wishes else emptyMap()
        val craftEntries = CraftQueueStore.craftWishes(catalogs.furnitureCatalog, wishes)
        if (craftEntries.isEmpty()) {
            postNotice(R.string.living_wish_import_failed_empty)
            return
        }
        val currentQueue = latestCraftRuntimeState.entries.map { CraftEntry(it.id, it.count) }
        val finished = buildFinishedInventory(latestBackpackState, _uiState.value.activeAccountKey)
        val source = CraftQueueStore.prepareWishImport(
            accountId = curAcct,
            currentQueue = currentQueue,
            entries = craftEntries,
            backpack = finished,
        )
        _uiState.update { it.copy(wishImportDraft = CraftImportDraft(source = source)) }
    }

    fun dismissWishImportPreview() {
        if (_uiState.value.wishImportDraft != null) {
            _uiState.update { it.copy(wishImportDraft = null) }
        }
    }

    fun updateWishImportDraft(transform: (CraftImportDraft) -> CraftImportDraft) {
        _uiState.update { cur ->
            val draft = cur.wishImportDraft ?: return@update cur
            cur.copy(wishImportDraft = transform(draft))
        }
    }

    /**
     * 将愿望单中勾选的可制作家具导入制造队列（完整走 `CraftQueueStore.importCrafts` 校验与合并/替换，
     * 并原子写回 `CraftQueueRuntimeStore` 与 `CraftQueueStore`）。
     */
    fun confirmWishImport(replace: Boolean) {
        val draft = _uiState.value.wishImportDraft ?: return
        val selected = draft.selectedEntries.map { CraftEntry(it.id, clampUiCraftCount(it.count)) }
        viewModelScope.launch {
            val currentRuntimeEntries = latestCraftRuntimeState.entries.map { CraftEntry(it.id, it.count) }
            val eval = CraftQueueStore.importCrafts(
                source = draft.source,
                selected = selected,
                replace = replace,
                currentAccountId = _uiState.value.wishlistAccountId,
                isRunning = false,
                currentQueue = currentRuntimeEntries,
                maxDistinct = MAX_CRAFT_KINDS,
            )
            if (!eval.applied) {
                val resId = when (eval.rejectReason) {
                    CraftImportRejectReason.EXCEEDS_MAX_DISTINCT -> R.string.living_wish_import_failed_capacity
                    CraftImportRejectReason.CONCURRENT_QUEUE_CHANGE -> R.string.living_wish_import_failed_concurrent
                    CraftImportRejectReason.EMPTY_SELECTION -> R.string.living_wish_import_failed_empty
                    else -> R.string.living_wish_import_failed_generic
                }
                postNotice(resId)
                return@launch
            }
            val persisted = withContext(ioDispatcher) {
                applyFullQueueToStores(eval.queue)
            }
            if (!persisted) {
                postNotice(R.string.living_wish_import_failed_generic)
                return@launch
            }
            _uiState.update { it.copy(wishImportDraft = null) }
            postNotice(R.string.living_wish_import_success_fmt, selected.size)
            scheduleRebuild(loading = false)
        }
    }

    /** 快捷一键将当前愿望单全部可制作家具合并导入制造队列（可选扣除背包已确认成品）。 */
    fun importAllCraftableWishes(deductStock: Boolean = false, replace: Boolean = false) {
        val curAcct = _uiState.value.wishlistAccountId
        val wishes = if (wishlistState.accountId == curAcct) wishlistState.wishes else emptyMap()
        val craftEntries = CraftQueueStore.craftWishes(catalogs.furnitureCatalog, wishes)
        if (craftEntries.isEmpty()) {
            postNotice(R.string.living_wish_import_failed_empty)
            return
        }
        val currentQueue = latestCraftRuntimeState.entries.map { CraftEntry(it.id, it.count) }
        val finished = buildFinishedInventory(latestBackpackState, _uiState.value.activeAccountKey)
        val source = CraftQueueStore.prepareWishImport(
            accountId = curAcct,
            currentQueue = currentQueue,
            entries = craftEntries,
            backpack = finished,
        )
        val draft = CraftImportDraft(
            source = source,
            deductStock = deductStock && source.missing != null,
        )
        _uiState.update { it.copy(wishImportDraft = draft) }
        confirmWishImport(replace = replace)
    }

    // ---------- Tab 3: 背包与 104 种手工材料库存 ----------

    fun selectStockSubMode(mode: LivingStockSubMode) {
        if (_uiState.value.stockSubMode == mode) return
        _uiState.update { it.copy(stockSubMode = mode) }
    }

    fun updateStockQuery(query: String) {
        if (_uiState.value.stockQuery == query) return
        _uiState.update { it.copy(stockQuery = query) }
        scheduleRebuild(loading = false)
    }

    fun selectStockCategory(category: MaterialCategory?) {
        _uiState.update { cur ->
            val next = if (cur.stockCategory == category) null else category
            cur.copy(stockCategory = next)
        }
        scheduleRebuild(loading = false)
    }

    fun toggleStockMissingOnly() {
        _uiState.update { it.copy(stockMissingOnly = !it.stockMissingOnly) }
        scheduleRebuild(loading = false)
    }

    fun toggleStockStockedOnly() {
        _uiState.update { it.copy(stockStockedOnly = !it.stockStockedOnly) }
        scheduleRebuild(loading = false)
    }

    fun selectBagSection(section: BagSectionId) {
        if (_uiState.value.selectedBagSection == section) return
        _uiState.update { it.copy(selectedBagSection = section) }
        scheduleRebuild(loading = false)
    }

    /**
     * 手动微调 104 种手工材料数量：
     * 按 `CraftMaterialCatalog.materialShelf` 精确路由至 `CookingBackpackStore` 或 `BackpackInventoryStore`；
     * 传 0 表示确认用完（`HeldCount(0, 0)`），绝不误留未知上界。
     */
    fun editMaterialCount(materialId: String, nextCount: Int) {
        val safeCount = nextCount.coerceIn(0, BackpackInventoryStore.MAX_COUNT)
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                when (catalogs.craftCatalog.materialShelf(materialId)) {
                    MaterialShelf.INGREDIENTS -> {
                        val spec = catalogs.craftCatalog.materialSpec(materialId)
                        if (spec?.isStarred == true) {
                            val readings = if (safeCount == 0) {
                                mapOf(1 to 0, 2 to 0, 3 to 0)
                            } else {
                                mapOf(1 to safeCount, 2 to 0, 3 to 0)
                            }
                            cookingStore.mergeInventoryLevels(mapOf(materialId to readings)).isSuccess
                        } else {
                            cookingStore.setIngredientCount(
                                materialId = materialId,
                                starLevel = NO_STAR_LEVEL,
                                count = safeCount,
                                starred = false,
                            ).isSuccess
                        }
                    }

                    MaterialShelf.CREATURES -> backpackStore.editSingleItem(
                        section = BagSectionId.CREATURES,
                        itemId = materialId,
                        count = safeCount.takeIf { it > 0 },
                    ).isSuccess

                    MaterialShelf.PLANTING -> backpackStore.editSingleItem(
                        section = BagSectionId.PLANTING,
                        itemId = materialId,
                        count = safeCount.takeIf { it > 0 },
                    ).isSuccess
                }
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestBackpackState = backpackStore.state.value
            latestCookingState = cookingStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    /** 手动微调 6 页签背包中单个物品数量（传 0 表示确认移除）。 */
    fun editBackpackItemCount(section: BagSectionId, itemId: String, nextCount: Int) {
        val safeCount = nextCount.coerceIn(0, BackpackInventoryStore.MAX_COUNT)
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                backpackStore.editSingleItem(
                    section = section,
                    itemId = itemId,
                    count = safeCount.takeIf { it > 0 },
                ).isSuccess
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestBackpackState = backpackStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    // ---------- Tab 4: 手工制造队列与收益 ----------

    fun updateCraftAddQuery(query: String) {
        if (_uiState.value.craftAddQuery == query) return
        _uiState.update { it.copy(craftAddQuery = query) }
        scheduleRebuild(loading = false)
    }

    fun updateProfitRankQuery(query: String) {
        if (_uiState.value.profitRankQuery == query) return
        _uiState.update { it.copy(profitRankQuery = query) }
        scheduleRebuild(loading = false)
    }

    fun enqueueCraftItem(itemId: String, minCount: Int = 1) {
        val targetCount = clampUiCraftCount(minCount)
        val itemName = catalogs.craftCatalog.itemById(itemId)?.name
            ?: catalogs.furnitureCatalog.byId[itemId]?.name
            ?: itemId
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                val res = craftRuntimeStore.atLeastCrafts(itemId, targetCount)
                if (res.isSuccess) {
                    mirrorRuntimeQueueToPresetStore(res.getOrThrow().entries)
                }
                res.isSuccess
            }
            if (ok) {
                latestCraftRuntimeState = craftRuntimeStore.state.value
                postNotice(R.string.living_craft_enqueued_toast_fmt, itemName)
            } else {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            scheduleRebuild(loading = false)
        }
    }

    fun setCraftItemCount(itemId: String, count: Int) {
        val safeCount = clampUiCraftCount(count)
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                val res = craftRuntimeStore.setCraftCount(itemId, safeCount)
                if (res.isSuccess) {
                    mirrorRuntimeQueueToPresetStore(res.getOrThrow().entries)
                }
                res.isSuccess
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestCraftRuntimeState = craftRuntimeStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    fun moveCraftItem(itemId: String, delta: Int) {
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                val res = craftRuntimeStore.moveCraft(itemId, delta)
                if (res.isSuccess) {
                    mirrorRuntimeQueueToPresetStore(res.getOrThrow().entries)
                }
                res.isSuccess
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestCraftRuntimeState = craftRuntimeStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    fun removeCraftItem(itemId: String) {
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                val res = craftRuntimeStore.removeCraft(itemId)
                if (res.isSuccess) {
                    mirrorRuntimeQueueToPresetStore(res.getOrThrow().entries)
                }
                res.isSuccess
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestCraftRuntimeState = craftRuntimeStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    fun clearCraftQueue() {
        viewModelScope.launch {
            val ok = withContext(ioDispatcher) {
                val res = craftRuntimeStore.clear()
                if (res.isSuccess) {
                    mirrorRuntimeQueueToPresetStore(emptyList())
                }
                res.isSuccess
            }
            if (!ok) {
                postNotice(R.string.living_craft_storage_error_banner)
            }
            latestCraftRuntimeState = craftRuntimeStore.state.value
            scheduleRebuild(loading = false)
        }
    }

    fun saveCurrentQueueAsPreset(presetName: String) {
        val cleanName = presetName.trim()
        val entries = latestCraftRuntimeState.entries.map { CraftEntry(it.id, clampUiCraftCount(it.count)) }
        if (cleanName.isEmpty() || entries.isEmpty()) {
            postNotice(R.string.living_craft_preset_failed)
            return
        }
        viewModelScope.launch {
            val res = withContext(ioDispatcher) {
                val existing = craftQueueStore.getPreset(cleanName)
                craftQueueStore.editPreset(name = cleanName, before = existing, next = entries)
            }
            if (res.status == PresetEditStatus.SAVED) {
                cachedPresets = res.presets
                postNotice(R.string.living_craft_preset_saved_fmt, cleanName)
            } else {
                postNotice(R.string.living_craft_preset_failed)
            }
            scheduleRebuild(loading = false)
        }
    }

    fun loadPresetIntoQueue(presetName: String, replace: Boolean = false) {
        val cleanName = presetName.trim()
        viewModelScope.launch {
            val presetEntries = withContext(ioDispatcher) { craftQueueStore.getPreset(cleanName) }
            if (presetEntries.isNullOrEmpty()) {
                postNotice(R.string.living_craft_preset_failed)
                return@launch
            }
            val currentEntries = latestCraftRuntimeState.entries.map { CraftEntry(it.id, it.count) }
            val nextEntries = if (replace) {
                presetEntries.map { CraftEntry(it.id, clampUiCraftCount(it.count)) }
            } else {
                CraftQueueStore.atLeastCrafts(
                    existing = currentEntries,
                    wanted = presetEntries.map { CraftEntry(it.id, clampUiCraftCount(it.count)) },
                    maxDistinct = MAX_CRAFT_KINDS,
                )
            }
            val persisted = withContext(ioDispatcher) { applyFullQueueToStores(nextEntries) }
            if (persisted) {
                postNotice(R.string.living_craft_preset_loaded_fmt, cleanName)
            } else {
                postNotice(R.string.living_craft_preset_failed)
            }
            scheduleRebuild(loading = false)
        }
    }

    fun deletePreset(presetName: String) {
        val cleanName = presetName.trim()
        viewModelScope.launch {
            val res = withContext(ioDispatcher) {
                val existing = craftQueueStore.getPreset(cleanName)
                craftQueueStore.editPreset(name = cleanName, before = existing, next = null)
            }
            if (res.status == PresetEditStatus.SAVED) {
                cachedPresets = res.presets
            } else {
                postNotice(R.string.living_craft_preset_failed)
            }
            scheduleRebuild(loading = false)
        }
    }

    /** 构造用于启动 `PetitCraftQueue` 任务的标准 JSON 载荷；队列为空时返回 `null`。 */
    fun buildCraftQueuePayloadJson(): String? {
        val entries = latestCraftRuntimeState.entries
        if (entries.isEmpty()) return null
        val sessionId = "craft_${clock()}_${sessionSeq.getAndIncrement()}"
        val activeAccount = latestRegistry.activeAccountKey.trim()
        val wireAccountKey = if (activeAccount.equals(AccountScopedStats.DEFAULT_ACCOUNT_KEY, ignoreCase = true)) {
            ""
        } else {
            activeAccount
        }
        return buildCraftQueueLaunchJson(
            session = sessionId,
            accountKey = wireAccountKey,
            entries = entries,
            resolveFurnitureName = { id ->
                catalogs.craftCatalog.itemById(id)?.name ?: catalogs.furnitureCatalog.byId[id]?.name
            },
        )
    }

    // ---------- 内部派生计算 ----------

    private fun applyFullQueueToStores(entries: List<CraftEntry>): Boolean {
        val runtimeEntries = entries.map { CraftQueueEntry(it.id, clampUiCraftCount(it.count)) }
        val applied = craftRuntimeStore.replaceEntries(runtimeEntries)
        if (applied.isFailure) return false
        latestCraftRuntimeState = applied.getOrThrow()
        mirrorRuntimeQueueToPresetStore(latestCraftRuntimeState.entries)
        return true
    }

    private fun mirrorRuntimeQueueToPresetStore(entries: List<CraftQueueEntry>) {
        if (!craftQueueStore.isQueuePersistBlocked) {
            craftQueueStore.saveQueue(entries.map { CraftEntry(it.id, clampUiCraftCount(it.count)) })
        }
    }

    private data class DerivedUiData(
        val activeAccountKey: String,
        val accounts: List<AccountProfileEntry>,
        val storageBlocked: Boolean,
        val furnitureTotal: Int,
        val clothingTotal: Int,
        val furnitureCollectedCount: Int,
        val clothingCollectedCount: Int,
        val kindOptions: List<LivingFilterOption>,
        val setOptions: List<LivingFilterOption>,
        val wayOptions: List<LivingWayOption>,
        val qualityOptions: List<LivingFilterOption>,
        val styleOptions: List<LivingFilterOption>,
        val colorOptions: List<LivingFilterOption>,
        val materialOptions: List<LivingFilterOption>,
        val neighborOptions: List<Pair<String, String>>,
        val activeAllItemIds: List<String>,
        val activeCollectedIds: Set<String>,
        val progressKindGroups: List<HandbookProgressGroup>,
        val progressSetGroups: List<HandbookProgressGroup>,
        val progressNoSetItemIds: List<String>,
        val filteredCatalogRows: List<LivingCatalogRowUi>,
        val wishTotalDistinct: Int,
        val wishGroups: List<WishSourceGroup>,
        val wishCurrencyTotals: List<WishPrice>,
        val wishCraftMaterials: List<WishMaterialNeed>,
        val craftableWishCount: Int,
        val finishedInventory: FinishedInventory,
        val materialStockRows: List<LivingMaterialStockRowUi>,
        val totalCraftMaterials: Int,
        val heldCraftMaterials: Int,
        val shortCraftMaterials: Int,
        val bagSectionStates: Map<BagSectionId, BagSectionState>,
        val bagSectionRows: List<LivingBagItemRowUi>,
        val craftQueueRows: List<LivingCraftQueueRowUi>,
        val craftEstimate: CraftEstimate,
        val craftEarnings: CraftEarnings,
        val craftAddSuggestions: List<CraftableFurnitureItem>,
        val profitRankingRows: List<LivingProfitRankRowUi>,
        val presets: Map<String, List<CraftEntry>>,
    )

    private fun scheduleRebuild(loading: Boolean) {
        rebuildJob?.cancel()
        rebuildJob = viewModelScope.launch {
            rebuildState(loading = loading)
        }
    }

    private suspend fun rebuildState(loading: Boolean) {
        val seq = rebuildSeq.incrementAndGet()
        val cur = _uiState.value
        val bundle = catalogs
        val wishes = if (wishlistState.accountId == cur.wishlistAccountId) {
            wishlistState.wishes
        } else {
            emptyMap()
        }
        val bagState = latestBackpackState
        val cookingState = latestCookingState
        val runtimeState = latestCraftRuntimeState
        val album = latestAlbumSnapshot
        val registrySnapshot = latestRegistry
        val presets = cachedPresets
        val profitBase = allProfitRanking
        val livingColState = if (livingCollectionState.accountId == cur.activeAccountKey) {
            livingCollectionState
        } else {
            AccountLivingCollectionState(cur.activeAccountKey)
        }

        val computed = withContext(computeDispatcher) {
            val shelves = bagState.toBagShelves(cookingState)
            val finished = buildFinishedInventory(bagState, cur.activeAccountKey)

            // 1. 图鉴收集态集合（合并万象扫描底表 + 账号隔离手动批操作覆写）
            val furnitureBaseCollected = baseAlbumCollectedIds(album, bundle.furnitureCatalog)
            val clothingBaseCollected = baseAlbumCollectedIds(album, bundle.clothingCatalog)
            val furnitureEffectiveCollected = livingColState.resolveCollected(
                LivingCatalogId.FURNITURE,
                furnitureBaseCollected,
            )
            val clothingEffectiveCollected = livingColState.resolveCollected(
                LivingCatalogId.CLOTHING,
                clothingBaseCollected,
            )

            val furnitureCollected = bundle.furnitureCatalog.items.count { it.itemId in furnitureEffectiveCollected }
            val clothingCollected = bundle.clothingCatalog.items.count { it.itemId in clothingEffectiveCollected }

            // Tab 1 当前图鉴筛选
            val activeCatalog = if (cur.activeCatalogId == LivingCatalogId.FURNITURE) {
                bundle.furnitureCatalog
            } else {
                bundle.clothingCatalog
            }
            val activeEffectiveCollected = if (cur.activeCatalogId == LivingCatalogId.FURNITURE) {
                furnitureEffectiveCollected
            } else {
                clothingEffectiveCollected
            }
            val bagSectionForCatalog = if (cur.activeCatalogId == LivingCatalogId.FURNITURE) {
                BagSectionId.FURNITURE
            } else {
                BagSectionId.CLOTHING
            }
            val catalogBagShelf = shelves.section(bagSectionForCatalog)
            val unitProfitById = profitBase.associate { (item, p) -> item.id to p.profit }

            val kindCounts = LinkedHashMap<String, Int>()
            val setCounts = LinkedHashMap<String, Int>()
            val qualityCounts = LinkedHashMap<Int, Int>()
            val styleCounts = LinkedHashMap<String, Int>()
            val colorCounts = LinkedHashMap<String, Int>()
            val materialCounts = LinkedHashMap<String, Int>()
            val idsByKind = LinkedHashMap<String, MutableList<String>>()
            val idsBySet = LinkedHashMap<String, MutableList<String>>()
            val noSetIds = ArrayList<String>()
            for (item in activeCatalog.items) {
                kindCounts[item.kind] = (kindCounts[item.kind] ?: 0) + 1
                idsByKind.getOrPut(item.kind) { ArrayList() }.add(item.itemId)
                qualityCounts[item.quality] = (qualityCounts[item.quality] ?: 0) + 1
                val cleanSet = item.set?.trim()?.takeIf { it.isNotEmpty() }
                if (cleanSet != null) {
                    setCounts[cleanSet] = (setCounts[cleanSet] ?: 0) + 1
                    idsBySet.getOrPut(cleanSet) { ArrayList() }.add(item.itemId)
                } else {
                    noSetIds.add(item.itemId)
                }
                for (s in item.styles) if (s.isNotBlank()) styleCounts[s] = (styleCounts[s] ?: 0) + 1
                for (c in item.colors) if (c.isNotBlank()) colorCounts[c] = (colorCounts[c] ?: 0) + 1
                for (m in item.materials) if (m.isNotBlank()) materialCounts[m] = (materialCounts[m] ?: 0) + 1
            }
            val kindOptions = kindCounts.entries
                .sortedByDescending { it.value }
                .map { (k, c) -> LivingFilterOption(k, activeCatalog.kindName(k), c) }
            val setOptions = activeCatalog.sets
                .mapNotNull { s -> setCounts[s]?.let { c -> LivingFilterOption(s, s, c) } }
            val qualityOptions = qualityCounts.entries
                .sortedByDescending { it.key }
                .map { (q, c) -> LivingFilterOption(q.toString(), q.toString(), c) }
            val styleOptions = styleCounts.entries
                .sortedByDescending { it.value }
                .map { (k, c) -> LivingFilterOption(k, k, c) }
            val colorOptions = colorCounts.entries
                .sortedByDescending { it.value }
                .map { (k, c) -> LivingFilterOption(k, k, c) }
            val materialOptions = materialCounts.entries
                .sortedByDescending { it.value }
                .map { (k, c) -> LivingFilterOption(k, k, c) }
            val wayOptions = activeCatalog.wayOptions()
            val neighborOptions = bundle.neighborCatalog?.neighbors
                ?.map { nb -> nb.id to nb.names.zhCn }
                .orEmpty()

            val progressKindGroups = kindOptions.map { opt ->
                HandbookProgressGroup(
                    id = opt.key,
                    sectionKey = "kind",
                    title = opt.label,
                    itemIds = idsByKind[opt.key].orEmpty(),
                )
            }
            val progressSetGroups = setOptions.map { opt ->
                HandbookProgressGroup(
                    id = opt.key,
                    sectionKey = "set",
                    title = opt.label,
                    itemIds = idsBySet[opt.key].orEmpty(),
                )
            }

            val f = cur.catalogFilter
            val effectiveKinds = f.effectiveKinds
            val effectiveSets = f.effectiveSets
            val effectiveWayGroups = f.effectiveWayGroups
            val effectiveSubWays = f.effectiveSubWays
            val neighborCatalog = bundle.neighborCatalog

            val filteredRows = activeCatalog.items.mapNotNull { item ->
                if (!f.qualities.matches(item.quality)) return@mapNotNull null
                if (!effectiveKinds.matches(item.kind)) return@mapNotNull null
                if (!effectiveSets.isEmpty) {
                    val itemSets = listOfNotNull(item.set?.trim()?.takeIf { it.isNotEmpty() })
                    if (!effectiveSets.matchesAny(itemSets)) return@mapNotNull null
                }
                if (f.craftableOnly && !item.canCraft) return@mapNotNull null
                val ways = item.ways
                if (!effectiveWayGroups.isEmpty) {
                    val groups = ways.map { w -> LivingCatalog.livingWayGroup(activeCatalog.id, w) }.distinct()
                    if (!effectiveWayGroups.matchesAny(groups)) return@mapNotNull null
                }
                if (!effectiveSubWays.isEmpty && !effectiveSubWays.matchesAny(ways)) return@mapNotNull null
                if (!f.styleSelection.isEmpty && !f.styleSelection.matchesAny(item.styles)) return@mapNotNull null
                if (!f.colorSelection.isEmpty && !f.colorSelection.matchesAny(item.colors)) return@mapNotNull null
                if (!f.materialSelection.isEmpty && !f.materialSelection.matchesAny(item.materials)) return@mapNotNull null
                if (f.neighborGiftFilter.isActive && neighborCatalog != null) {
                    val entry = neighborCatalog.livingByName[item.name]
                    val matchesGift = matchesLivingMultiNeighborFilter(
                        filter = f.neighborGiftFilter,
                        reactionsOf = { nbId ->
                            if (entry == null) emptySet()
                            else neighborCatalog.livingGiftReactions(entry, nbId).toSet()
                        },
                    )
                    if (!matchesGift) return@mapNotNull null
                }
                val collected = item.itemId in activeEffectiveCollected
                when (f.collection) {
                    LivingCollectionFilter.COLLECTED -> if (!collected) return@mapNotNull null
                    LivingCollectionFilter.UNCOLLECTED -> if (collected) return@mapNotNull null
                    LivingCollectionFilter.ALL -> Unit
                }
                val kindName = activeCatalog.kindName(item.kind)
                if (f.query.isNotBlank()) {
                    val matched = PinyinSearch.matchesAllTokens(
                        f.query,
                        item.name,
                        kindName,
                        item.set,
                        item.sub,
                        item.itemId,
                        item.sources.joinToString(" "),
                    )
                    if (!matched) return@mapNotNull null
                }
                val bagEntry = catalogBagShelf?.entry(item.itemId)?.takeIf { !it.old }
                val craftMap = item.craft
                LivingCatalogRowUi(
                    item = item,
                    kindName = kindName,
                    collected = collected,
                    inBackpackCount = bagEntry?.count,
                    wishCount = wishes[item.itemId]?.count ?: 0,
                    unitProfit = if (item.catalogId == LivingCatalogId.FURNITURE) unitProfitById[item.itemId] else null,
                    isGiftBoxItem = item.sources.any(LivingCatalog::isGiftBoxWay),
                    craftSummary = if (craftMap.isNullOrEmpty()) {
                        ""
                    } else {
                        formatCraftRecipeLine(craftMap, 1) { matId ->
                            bundle.craftCatalog.materialName(matId)
                        }
                    },
                )
            }

            // Tab 2: 愿望单（合并家具与服饰两个图鉴的心愿并按来源 + 币种统计）
            val furnWishGrouped = WishlistStore.groupWishes(bundle.furnitureCatalog, wishes)
            val clothWishGrouped = WishlistStore.groupWishes(bundle.clothingCatalog, wishes)
            val furnWishGroups = WishlistStore.wishGroups(bundle.furnitureCatalog, furnWishGrouped)
            val clothWishGroups = WishlistStore.wishGroups(bundle.clothingCatalog, clothWishGrouped)
            val mergedWishGroups = mergeWishSourceGroups(furnWishGroups, clothWishGroups)
            val currencyTotals = aggregateWishCurrencies(mergedWishGroups)
            val wishMaterials = WishlistStore.wishMaterials(bundle.furnitureCatalog, furnWishGrouped.craft)
                .map { need ->
                    // 优先采用 CraftMaterialCatalog 的游戏内真实材料名（如 30128 -> 碎石）
                    need.copy(name = bundle.craftCatalog.materialName(need.materialId))
                }
            val wishTotalDistinct = mergedWishGroups.sumOf { it.rows.size }

            // Tab 4: 制造队列估算与收益（Tab 3 缺料高亮同步依赖此结果）
            val queueEntries = runtimeState.entries.map {
                CraftQueueEntry(it.id, clampUiCraftCount(it.count))
            }
            val craftEstimate = bundle.craftCatalog.estimateCrafts(queueEntries, shelves)
            val craftEarnings = CraftProfitCalculator.craftEarnings(bundle.craftCatalog, queueEntries)
            val furnBagShelf = shelves.section(BagSectionId.FURNITURE)
            val queueCountById = queueEntries.associate { it.id to it.count }

            val queueRows = queueEntries.map { entry ->
                val craftItem = bundle.craftCatalog.itemById(entry.id)
                val livingItem = bundle.furnitureCatalog.byId[entry.id]
                val name = craftItem?.name ?: livingItem?.name ?: entry.id
                val unitProfit = craftEarnings.profits[entry.id]
                val recipe = craftItem?.craft ?: livingItem?.craft.orEmpty()
                LivingCraftQueueRowUi(
                    entry = entry,
                    name = name,
                    quality = craftItem?.quality ?: livingItem?.quality ?: 1,
                    materialsSummary = formatCraftRecipeLine(recipe, entry.count, bundle.craftCatalog::materialName),
                    unitProfit = unitProfit,
                    subtotalProfit = unitProfit?.let { it * entry.count },
                    possibleCount = craftEstimate.possible[entry.id],
                    inBackpackCount = furnBagShelf?.entry(entry.id)?.takeIf { !it.old }?.count,
                )
            }

            // Tab 4 添加家具搜索建议（支持拼音）
            val addSuggestions = if (cur.craftAddQuery.isBlank()) {
                emptyList()
            } else {
                bundle.craftCatalog.items
                    .asSequence()
                    .filter { it.canCraft && it.id !in queueCountById }
                    .filter { item -> PinyinSearch.matchesAllTokens(cur.craftAddQuery, item.name, item.id) }
                    .take(12)
                    .toList()
            }

            // Tab 4 收益榜（支持拼音搜索）
            val profitRows = profitBase
                .asSequence()
                .filter { (item, _) ->
                    cur.profitRankQuery.isBlank() ||
                        PinyinSearch.matchesAllTokens(cur.profitRankQuery, item.name, item.id)
                }
                .map { (item, profit) ->
                    LivingProfitRankRowUi(
                        item = item,
                        profit = profit,
                        inQueueCount = queueCountById[item.id] ?: 0,
                        materialsSummary = formatCraftRecipeLine(item.craft, 1, bundle.craftCatalog::materialName),
                    )
                }
                .toList()

            // Tab 3: 104 种手工材料库存 + 队列缺口联动
            val queueNeedByMatId = craftEstimate.materials.associateBy { it.materialId }
            val allMaterials = bundle.craftCatalog.craftMaterials
            val allMaterialRows = allMaterials.map { mat ->
                val held = bundle.craftCatalog.heldCount(shelves, mat.id)
                val queueNeed = queueNeedByMatId[mat.id]?.need ?: 0
                val shortBy = if (queueNeed > 0) CraftMaterialCatalog.shortBy(queueNeed, held) else null
                val isShort = (shortBy ?: 0) > 0
                LivingMaterialStockRowUi(
                    material = mat,
                    shelf = bundle.craftCatalog.materialShelf(mat.id),
                    held = held,
                    queueNeed = queueNeed,
                    shortBy = shortBy,
                    isShort = isShort,
                    isStarred = bundle.craftCatalog.materialSpec(mat.id)?.isStarred == true,
                )
            }
            val heldMaterialCount = allMaterialRows.count { it.held.known > 0 }
            val shortMaterialCount = allMaterialRows.count { it.isShort }

            val visibleMaterialRows = allMaterialRows
                .filter { row ->
                    if (cur.stockCategory != null && row.material.category != cur.stockCategory) return@filter false
                    if (cur.stockMissingOnly && !row.isShort) return@filter false
                    if (cur.stockStockedOnly && row.held.known <= 0) return@filter false
                    if (cur.stockQuery.isNotBlank()) {
                        val matched = PinyinSearch.matchesAllTokens(
                            cur.stockQuery,
                            row.material.name,
                            row.material.id,
                        )
                        if (!matched) return@filter false
                    }
                    true
                }
                .sortedWith(
                    compareByDescending<LivingMaterialStockRowUi> { it.isShort }
                        .thenByDescending { it.shortBy ?: 0 }
                        .thenBy { MATERIAL_CATEGORY_SORT_ORDER[it.material.category] ?: 99 }
                        .thenByDescending { it.material.quality }
                        .thenBy { it.material.id },
                )

            // Tab 3: 6 页签背包视图
            val sectionStates = BagSectionId.entries.mapNotNull { sec ->
                bagState.section(sec)?.let { sec to it }
            }.toMap()
            val selectedBagState = sectionStates[cur.selectedBagSection]
            val bagRows = buildBagSectionRows(
                state = selectedBagState,
                query = cur.stockQuery,
                bundle = bundle,
            )

            DerivedUiData(
                activeAccountKey = registrySnapshot.activeAccountKey,
                accounts = registrySnapshot.accounts,
                storageBlocked = wishlistStore.isPersistBlocked ||
                    backpackStore.isPersistBlocked ||
                    cookingStore.isPersistBlocked ||
                    craftRuntimeStore.isPersistBlocked ||
                    craftQueueStore.isPersistBlocked ||
                    livingCollectionStore.isPersistBlocked,
                furnitureTotal = bundle.furnitureCatalog.items.size,
                clothingTotal = bundle.clothingCatalog.items.size,
                furnitureCollectedCount = furnitureCollected,
                clothingCollectedCount = clothingCollected,
                kindOptions = kindOptions,
                setOptions = setOptions,
                wayOptions = wayOptions,
                qualityOptions = qualityOptions,
                styleOptions = styleOptions,
                colorOptions = colorOptions,
                materialOptions = materialOptions,
                neighborOptions = neighborOptions,
                activeAllItemIds = activeCatalog.items.map { it.itemId },
                activeCollectedIds = activeEffectiveCollected,
                progressKindGroups = progressKindGroups,
                progressSetGroups = progressSetGroups,
                progressNoSetItemIds = noSetIds,
                filteredCatalogRows = filteredRows,
                wishTotalDistinct = wishTotalDistinct,
                wishGroups = mergedWishGroups,
                wishCurrencyTotals = currencyTotals,
                wishCraftMaterials = wishMaterials,
                craftableWishCount = furnWishGrouped.craft.size,
                finishedInventory = finished,
                materialStockRows = visibleMaterialRows,
                totalCraftMaterials = allMaterialRows.size,
                heldCraftMaterials = heldMaterialCount,
                shortCraftMaterials = shortMaterialCount,
                bagSectionStates = sectionStates,
                bagSectionRows = bagRows,
                craftQueueRows = queueRows,
                craftEstimate = craftEstimate,
                craftEarnings = craftEarnings,
                craftAddSuggestions = addSuggestions,
                profitRankingRows = profitRows,
                presets = presets,
            )
        }
        if (seq != rebuildSeq.get()) return
        _uiState.update { latest ->
            latest.copy(
                loading = loading,
                activeAccountKey = computed.activeAccountKey,
                accounts = computed.accounts,
                storageBlocked = computed.storageBlocked,
                furnitureTotal = computed.furnitureTotal,
                clothingTotal = computed.clothingTotal,
                furnitureCollectedCount = computed.furnitureCollectedCount,
                clothingCollectedCount = computed.clothingCollectedCount,
                kindOptions = computed.kindOptions,
                setOptions = computed.setOptions,
                wayOptions = computed.wayOptions,
                qualityOptions = computed.qualityOptions,
                styleOptions = computed.styleOptions,
                colorOptions = computed.colorOptions,
                materialOptions = computed.materialOptions,
                neighborOptions = computed.neighborOptions,
                activeAllItemIds = computed.activeAllItemIds,
                activeCollectedIds = computed.activeCollectedIds,
                progressKindGroups = computed.progressKindGroups,
                progressSetGroups = computed.progressSetGroups,
                progressNoSetItemIds = computed.progressNoSetItemIds,
                activeProgressUndoState = progressUndoByScope[latest.activeAccountKey to latest.activeCatalogId]
                    ?: HandbookProgressUndoState.EMPTY,
                filteredCatalogRows = computed.filteredCatalogRows,
                wishTotalDistinct = computed.wishTotalDistinct,
                wishGroups = computed.wishGroups,
                wishCurrencyTotals = computed.wishCurrencyTotals,
                wishCraftMaterials = computed.wishCraftMaterials,
                craftableWishCount = computed.craftableWishCount,
                finishedInventory = computed.finishedInventory,
                materialStockRows = computed.materialStockRows,
                totalCraftMaterials = computed.totalCraftMaterials,
                heldCraftMaterials = computed.heldCraftMaterials,
                shortCraftMaterials = computed.shortCraftMaterials,
                bagSectionStates = computed.bagSectionStates,
                bagSectionRows = computed.bagSectionRows,
                craftQueueRows = computed.craftQueueRows,
                craftEstimate = computed.craftEstimate,
                craftEarnings = computed.craftEarnings,
                craftAddSuggestions = computed.craftAddSuggestions,
                profitRankingRows = computed.profitRankingRows,
                presets = computed.presets,
            )
        }
    }

    private fun buildBagSectionRows(
        state: BagSectionState?,
        query: String,
        bundle: LivingWorkbenchCatalogBundle,
    ): List<LivingBagItemRowUi> {
        if (state == null) return emptyList()
        val cookingLookup: (String) -> String? = { id -> bundle.cookingCatalog.itemById(id)?.name }
        val rows = ArrayList<LivingBagItemRowUi>(state.items.size + state.carried.size)
        for ((itemId, count) in state.items) {
            val name = resolveInventoryItemDisplayName(
                itemId = itemId,
                craftCatalog = bundle.craftCatalog,
                furnitureCatalog = bundle.furnitureCatalog,
                clothingCatalog = bundle.clothingCatalog,
                cookingNameLookup = cookingLookup,
            )
            if (query.isBlank() || PinyinSearch.matchesAllTokens(query, name, itemId)) {
                rows.add(
                    LivingBagItemRowUi(
                        itemId = itemId,
                        displayName = name,
                        count = count,
                        carried = false,
                        edited = itemId in state.edited,
                    ),
                )
            }
        }
        for ((itemId, count) in state.carried) {
            if (itemId in state.items) continue
            val name = resolveInventoryItemDisplayName(
                itemId = itemId,
                craftCatalog = bundle.craftCatalog,
                furnitureCatalog = bundle.furnitureCatalog,
                clothingCatalog = bundle.clothingCatalog,
                cookingNameLookup = cookingLookup,
            )
            if (query.isBlank() || PinyinSearch.matchesAllTokens(query, name, itemId)) {
                rows.add(
                    LivingBagItemRowUi(
                        itemId = itemId,
                        displayName = name,
                        count = count,
                        carried = true,
                        edited = false,
                    ),
                )
            }
        }
        return rows.sortedWith(
            compareBy<LivingBagItemRowUi> { it.carried }
                .thenByDescending { it.count ?: -1 }
                .thenBy { it.itemId },
        )
    }

    companion object {
        private val MATERIAL_CATEGORY_SORT_ORDER: Map<MaterialCategory, Int> = mapOf(
            MaterialCategory.MATERIAL to 0,
            MaterialCategory.FORAGE to 1,
            MaterialCategory.CROP to 2,
            MaterialCategory.FLOWER to 3,
            MaterialCategory.TERRESTRIAL to 4,
            MaterialCategory.AQUATIC to 5,
            MaterialCategory.COASTAL to 6,
            MaterialCategory.ENV_PLANT to 7,
        )

        fun clampUiCraftCount(count: Int): Int =
            count.coerceIn(LIVING_CRAFT_MIN_COUNT, LIVING_CRAFT_MAX_COUNT)

        internal fun computeAllProfitRankings(
            catalog: CraftMaterialCatalog,
        ): List<Pair<CraftableFurnitureItem, CraftProfit>> {
            return catalog.items
                .mapNotNull { item ->
                    val profit = CraftProfitCalculator.craftProfit(item, catalog) ?: return@mapNotNull null
                    item to profit
                }
                .sortedWith(
                    compareByDescending<Pair<CraftableFurnitureItem, CraftProfit>> { it.second.profit }
                        .thenByDescending { it.second.sell }
                        .thenBy { it.first.id },
                )
        }

        const val CHIP_QUERY: String = "query"
        const val CHIP_COLLECTION: String = "collection"
        const val CHIP_CRAFTABLE: String = "craftable"
        const val CHIP_QUALITY: String = "quality"
        const val CHIP_KIND: String = "kind"
        const val CHIP_SET: String = "set"
        const val CHIP_WAY_GROUP: String = "wayGroup"
        const val CHIP_SUB_WAY: String = "subWay"
        const val CHIP_STYLE: String = "style"
        const val CHIP_COLOR: String = "color"
        const val CHIP_MATERIAL: String = "material"
        const val CHIP_NEIGHBOR: String = "neighbor"

        internal fun matchesLivingMultiNeighborFilter(
            filter: MultiNeighborGiftFilter,
            reactionsOf: (neighborId: String) -> Set<GiftReaction>,
        ): Boolean {
            if (!filter.isActive) return true
            val active = filter.activeCriteria
            for (criterion in active) {
                if (criterion.excludeReactions.isNotEmpty()) {
                    val reactions = reactionsOf(criterion.neighborId)
                    if (reactions.any { it in criterion.excludeReactions }) return false
                }
            }
            val includeCriteria = active.filter { it.includeReactions.isNotEmpty() }
            if (includeCriteria.isEmpty()) return true
            return when (filter.combinator) {
                MultiNeighborCombinator.ANY -> includeCriteria.any { criterion ->
                    val reactions = reactionsOf(criterion.neighborId)
                    reactions.any { it in criterion.includeReactions }
                }
                MultiNeighborCombinator.ALL -> includeCriteria.all { criterion ->
                    val reactions = reactionsOf(criterion.neighborId)
                    reactions.any { it in criterion.includeReactions }
                }
            }
        }

        internal fun baseAlbumCollectedIds(
            album: AlbumProgressSnapshot,
            catalog: LivingCatalog,
        ): Set<String> {
            val names = unlockedNamesOf(album, catalog.id)
            val result = LinkedHashSet<String>()
            for (item in catalog.items) {
                if (item.name in names ||
                    item.itemId in album.collectedIds ||
                    "${catalog.id.wireId}:${item.itemId}" in album.collectedIds
                ) {
                    result.add(item.itemId)
                }
            }
            return result
        }

        internal fun unlockedNamesOf(
            album: AlbumProgressSnapshot,
            catalogId: LivingCatalogId,
        ): Set<String> = album.extendedCategories[catalogId.wireId]
            ?.allUnlockedNames()
            ?.toHashSet()
            .orEmpty()

        internal fun buildFinishedInventory(
            bagState: BackpackInventoryState,
            accountId: String,
        ): FinishedInventory {
            val entries = LinkedHashMap<String, FinishedStockEntry>()
            for (sectionId in listOf(BagSectionId.FURNITURE, BagSectionId.CLOTHING)) {
                val sec = bagState.section(sectionId) ?: continue
                for ((itemId, count) in sec.items) {
                    entries[itemId] = if (count != null) {
                        FinishedStockEntry.confirmed(count)
                    } else {
                        FinishedStockEntry.uncertain()
                    }
                }
                for ((itemId, count) in sec.carried) {
                    if (itemId !in entries) {
                        entries[itemId] = FinishedStockEntry.stale(count ?: 0)
                    }
                }
            }
            return FinishedInventory(accountId = accountId, entries = entries)
        }

        internal fun mergeWishSourceGroups(
            furnitureGroups: List<WishSourceGroup>,
            clothingGroups: List<WishSourceGroup>,
        ): List<WishSourceGroup> {
            val byKey = LinkedHashMap<Pair<WishSection, String>, MutableList<com.aliothmoon.maafw.living.WishRow>>()
            for (group in furnitureGroups + clothingGroups) {
                byKey.getOrPut(group.section to group.source) { ArrayList() }.addAll(group.rows)
            }
            return byKey.entries
                .sortedBy { (key, _) ->
                    when (key.first) {
                        WishSection.CRAFT -> 0
                        WishSection.GLENN -> 1
                        WishSection.OTHER -> when (key.second) {
                            WishlistStore.OTHER_SOURCE_GROUP -> 3
                            LivingCatalog.UNKNOWN_WAY -> 4
                            else -> 2
                        }
                    }
                }
                .map { (key, rows) ->
                    WishSourceGroup(
                        section = key.first,
                        source = key.second,
                        rows = rows,
                        subtotals = WishlistStore.wishPrices(key.first, rows),
                    )
                }
        }

        internal fun aggregateWishCurrencies(groups: List<WishSourceGroup>): List<WishPrice> {
            val totals = LinkedHashMap<String, Int>()
            for (group in groups) {
                for (price in group.subtotals) {
                    totals[price.currency] = (totals[price.currency] ?: 0) + price.amount
                }
            }
            return totals.entries.map { (currency, amount) -> WishPrice(currency = currency, amount = amount) }
        }

        /** 为 `LivingWorkbenchScreen` 提供默认 Android 工厂（直接复用进程级账号分账 Store）。 */
        fun defaultFactory(
            context: Context,
            initialTab: LivingWorkbenchTab = LivingWorkbenchTab.CATALOG,
        ): ViewModelProvider.Factory = object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T {
                val appContext = context.applicationContext
                val app = appContext as? MaaFwApp
                val fallbackDir = File(appContext.filesDir, "account_stats/backpack_default")
                val backpackStore = app?.getOrCreateBackpackInventoryStore(deferInitialLoad = true)
                    ?: BackpackInventoryStore(fallbackDir, deferInitialLoad = true)
                val cookingStore = app?.getOrCreateCookingBackpackStore(deferInitialLoad = true)
                    ?: CookingBackpackStore(fallbackDir, deferInitialLoad = true)
                val craftRuntimeStore = app?.getOrCreateCraftQueueRuntimeStore(deferInitialLoad = true)
                    ?: CraftQueueRuntimeStore(fallbackDir, deferInitialLoad = true)
                val wishlistStore = WishlistStore(appContext)
                val craftQueueStore = CraftQueueStore(appContext)
                val livingCollectionStore = LivingCollectionStore(appContext)
                return LivingWorkbenchViewModel(
                    catalogLoader = { LivingWorkbenchCatalogBundle.fromAssets(appContext) },
                    wishlistStore = wishlistStore,
                    backpackStore = backpackStore,
                    cookingStore = cookingStore,
                    craftQueueStore = craftQueueStore,
                    craftRuntimeStore = craftRuntimeStore,
                    initialTab = initialTab,
                    livingCollectionStore = livingCollectionStore,
                ) as T
            }
        }
    }
}
