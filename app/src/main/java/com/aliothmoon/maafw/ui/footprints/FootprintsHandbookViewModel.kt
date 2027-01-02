package com.aliothmoon.maafw.ui.footprints

import android.content.Context
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.footprints.AccountFootprintsBook
import com.aliothmoon.maafw.footprints.FootprintBrowseFilter
import com.aliothmoon.maafw.footprints.FootprintBrowseResult
import com.aliothmoon.maafw.footprints.FootprintCardRecord
import com.aliothmoon.maafw.footprints.FootprintCardState
import com.aliothmoon.maafw.footprints.FootprintCatalogOrder
import com.aliothmoon.maafw.footprints.FootprintJournal
import com.aliothmoon.maafw.footprints.FootprintRewardSummary
import com.aliothmoon.maafw.footprints.FootprintRow
import com.aliothmoon.maafw.footprints.FootprintRowStatus
import com.aliothmoon.maafw.footprints.FootprintSortOrder
import com.aliothmoon.maafw.footprints.FootprintVisibility
import com.aliothmoon.maafw.footprints.FootprintsCatalog
import com.aliothmoon.maafw.footprints.FootprintsProgressStore
import com.aliothmoon.maafw.footprints.FootprintsRecommendationEngine
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.ui.handbook.ClearableFilterSnapshot
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 常驻足迹图鉴浏览视图布局。 */
enum class FootprintsViewMode {
    CARDS,
    LIST,
    GROUPS,
}

/** 一次性提示横幅事件（严格走 `UiText`，杜绝 ViewModel 提前解析字符串资源）。 */
data class FootprintsUiNotice(
    val message: UiText,
    val token: Long,
)

/** 常驻足迹图鉴页面不可变 UI 状态快照。 */
data class FootprintsHandbookUiState(
    val isLoading: Boolean = true,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    val storageBlocked: Boolean = false,
    val catalog: FootprintsCatalog = FootprintsCatalog.EMPTY,
    val book: AccountFootprintsBook = AccountFootprintsBook(),
    val journal: FootprintJournal = FootprintJournal(
        rows = emptyList(),
        groups = emptyList(),
        visibleDoneStages = null,
        visibleTotalStages = null,
        stampedKeys = emptySet(),
        statusCounts = emptyMap(),
    ),
    val filterSnapshot: ClearableFilterSnapshot<FootprintBrowseFilter> =
        ClearableFilterSnapshot(FootprintBrowseFilter.DEFAULT),
    val browseResult: FootprintBrowseResult = FootprintBrowseResult(
        items = emptyList(),
        isRecommendationMode = false,
        nextStageRewards = null,
        totalCatalogRewards = FootprintRewardSummary.ZERO,
        foldedHiddenCount = 0,
        canRevealHidden = false,
        statusCounts = emptyMap(),
        roadCounts = emptyMap(),
        groupCounts = emptyMap(),
        availableStatuses = emptyList(),
    ),
    val globalRecommendationCount: Int = 0,
    val globalNextStageRewards: FootprintRewardSummary = FootprintRewardSummary.ZERO,
    val viewMode: FootprintsViewMode = FootprintsViewMode.CARDS,
    val inspectedKey: String? = null,
    val notice: FootprintsUiNotice? = null,
) {
    val filter: FootprintBrowseFilter get() = filterSnapshot.current
    val canUndoClearFilters: Boolean get() = filterSnapshot.canUndoClear
    val inspectedRow: FootprintRow?
        get() = inspectedKey?.let { key -> journal.rows.firstOrNull { it.item.key == key } }
    val stampedCount: Int get() = journal.count(FootprintRowStatus.STAMPED)
    val activeProgressCount: Int get() = journal.count(FootprintRowStatus.PROGRESS)
    val readyCount: Int get() = journal.count(FootprintRowStatus.READY)
    val reviewCount: Int get() = journal.count(FootprintRowStatus.REVIEW)
    val hiddenCount: Int get() = journal.count(FootprintRowStatus.HIDDEN)
    val totalClearedStages: Int
        get() = book.cards.values.sumOf { it.cleared }
    val hasAnyRecord: Boolean
        get() = book.scan != null || book.cards.isNotEmpty()
}

/**
 * 常驻足迹图鉴与下一档推荐 ViewModel（对齐上游 PR #1947）：
 * - 负责离线加载 16 组 78 项 254 档真源目录、按账号读写 [FootprintsProgressStore]；
 * - 维护路线/分组联动多选与反选、搜索、可见性筛选、隐藏成就折叠、清空原位撤销；
 * - 同步持久化账号级下一档推荐排序偏好（`ratio | gap | luca`）并支持移动端离线手动记录进度。
 */
class FootprintsHandbookViewModel(
    private val catalogLoader: suspend () -> FootprintsCatalog,
    private val progressStore: FootprintsProgressStore,
    private val accountRegistryFlow: StateFlow<AccountRegistrySnapshot> = AccountScopedStatsBus.registryState,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val clock: () -> Long = System::currentTimeMillis,
) : ViewModel() {

    private val noticeSeq = AtomicLong(1L)
    private val accountLoadSeq = AtomicLong(0L)
    private val ioMutex = Mutex()

    private val _uiState = MutableStateFlow(
        FootprintsHandbookUiState(
            activeAccountKey = accountRegistryFlow.value.activeAccountKey.ifBlank {
                AccountScopedStats.DEFAULT_ACCOUNT_KEY
            },
            accounts = accountRegistryFlow.value.accounts,
        ),
    )
    val uiState: StateFlow<FootprintsHandbookUiState> = _uiState.asStateFlow()

    init {
        initialize()
    }

    private fun initialize() {
        viewModelScope.launch {
            val loadedCatalog = try {
                withContext(ioDispatcher) { catalogLoader() }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.e(e, "FootprintsHandbookViewModel: failed to load footprints catalog")
                FootprintsCatalog.EMPTY
            }
            _uiState.update { it.copy(catalog = loadedCatalog) }
            val activeKey = _uiState.value.activeAccountKey
            loadAccountBook(activeKey, accountLoadSeq.incrementAndGet())

            launch {
                accountRegistryFlow.collectLatest { registry ->
                    val nextKey = registry.activeAccountKey.ifBlank { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
                    val prevKey = _uiState.value.activeAccountKey
                    _uiState.update { it.copy(accounts = registry.accounts) }
                    if (nextKey != prevKey) {
                        selectAccount(nextKey)
                    }
                }
            }
        }
    }

    private suspend fun loadAccountBook(accountKey: String, seq: Long) {
        ioMutex.withLock {
            if (seq != accountLoadSeq.get() || accountKey != _uiState.value.activeAccountKey) return
            val (book, blocked) = try {
                withContext(ioDispatcher) {
                    progressStore.load(accountKey) to progressStore.isPersistBlocked(accountKey)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.e(e, "FootprintsHandbookViewModel: failed to load footprints book")
                AccountFootprintsBook(accountId = accountKey) to progressStore.isPersistBlocked(accountKey)
            }
            if (seq != accountLoadSeq.get() || accountKey != _uiState.value.activeAccountKey) return
            _uiState.update { cur ->
                val savedOrder = book.sort ?: cur.filter.recommendationOrder
                val nextFilter = cur.filter.copy(recommendationOrder = savedOrder)
                recompute(
                    cur.copy(
                        isLoading = false,
                        activeAccountKey = accountKey,
                        book = book,
                        storageBlocked = blocked,
                        filterSnapshot = ClearableFilterSnapshot(nextFilter),
                    ),
                )
            }
        }
    }

    fun selectAccount(accountKey: String) {
        val clean = accountKey.trim().ifEmpty { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
        if (clean == _uiState.value.activeAccountKey) return
        val seq = accountLoadSeq.incrementAndGet()
        _uiState.update { it.copy(activeAccountKey = clean, inspectedKey = null) }
        viewModelScope.launch {
            loadAccountBook(clean, seq)
        }
    }

    fun clearNotice() {
        if (_uiState.value.notice != null) {
            _uiState.update { it.copy(notice = null) }
        }
    }

    private fun postNotice(message: UiText) {
        _uiState.update {
            it.copy(notice = FootprintsUiNotice(message = message, token = noticeSeq.getAndIncrement()))
        }
    }

    fun selectViewMode(mode: FootprintsViewMode) {
        _uiState.update { it.copy(viewMode = mode) }
    }

    fun inspectAchievement(key: String?) {
        _uiState.update { it.copy(inspectedKey = key) }
    }

    // ---------- 筛选、搜索、路线/分组联动与推荐切换 ----------

    private fun mutateFilter(transform: (FootprintBrowseFilter) -> FootprintBrowseFilter) {
        _uiState.update { cur ->
            val next = transform(cur.filter)
            recompute(cur.copy(filterSnapshot = cur.filterSnapshot.mutate(next)))
        }
    }

    fun updateSearchQuery(query: String) {
        mutateFilter { it.copy(query = query) }
    }

    fun updateRoadSelection(selection: HandbookMultiSelection<String>) {
        mutateFilter { cur ->
            FootprintsRecommendationEngine.pruneGroupsForRoads(
                catalog = _uiState.value.catalog,
                filter = cur.copy(roads = selection),
            )
        }
    }

    fun updateGroupSelection(selection: HandbookMultiSelection<Int>) {
        mutateFilter { it.copy(groups = selection) }
    }

    fun updateStatusSelection(selection: HandbookMultiSelection<FootprintRowStatus>) {
        mutateFilter { it.copy(statuses = selection) }
    }

    fun updateVisibilitySelection(selection: HandbookMultiSelection<FootprintVisibility>) {
        mutateFilter { it.copy(visibilities = selection) }
    }

    fun updateStepCountSelection(selection: HandbookMultiSelection<Int>) {
        mutateFilter { it.copy(stepCounts = selection) }
    }

    /** 快捷切换「进行中下一档推荐」与「全图鉴」视图，保留搜索词、路线与分组选择。 */
    fun toggleRecommendationMode(enable: Boolean) {
        mutateFilter { cur ->
            val nextStatus = if (enable) {
                HandbookMultiSelection(included = linkedSetOf(FootprintRowStatus.PROGRESS))
            } else {
                HandbookMultiSelection.empty()
            }
            cur.copy(statuses = nextStatus)
        }
    }

    fun toggleRevealHidden() {
        mutateFilter { it.copy(revealHidden = !it.revealHidden) }
    }

    fun selectCatalogOrder(order: FootprintCatalogOrder) {
        mutateFilter { it.copy(catalogOrder = order) }
    }

    /** 更新并按账号持久化「进行中」推荐排序（`ratio | gap | luca`）。 */
    fun selectRecommendationOrder(order: FootprintSortOrder) {
        val acct = _uiState.value.activeAccountKey
        mutateFilter { it.copy(recommendationOrder = order) }
        viewModelScope.launch {
            ioMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) { progressStore.setSortOrder(acct, order) }
                if (acct == _uiState.value.activeAccountKey && res.applied) {
                    _uiState.update { it.copy(book = res.book, storageBlocked = progressStore.isPersistBlocked(acct)) }
                }
            }
        }
    }

    /** 移除单颗已生效条件芯片（#1897 一致体验）。 */
    fun removeActiveFilterChip(chip: HandbookActiveFilterChip) {
        mutateFilter { cur ->
            when (chip.groupKey) {
                CHIP_QUERY -> cur.copy(query = "")
                CHIP_ROAD -> FootprintsRecommendationEngine.pruneGroupsForRoads(
                    catalog = _uiState.value.catalog,
                    filter = cur.copy(roads = cur.roads.remove(chip.itemKey)),
                )
                CHIP_GROUP -> chip.itemKey.toIntOrNull()?.let { grpNo ->
                    cur.copy(groups = cur.groups.remove(grpNo))
                } ?: cur
                CHIP_STATUS -> FootprintRowStatus.entries.firstOrNull { it.wire == chip.itemKey }?.let { st ->
                    cur.copy(statuses = cur.statuses.remove(st))
                } ?: cur
                CHIP_VISIBILITY -> FootprintVisibility.entries.firstOrNull { it.name == chip.itemKey }?.let { vis ->
                    cur.copy(visibilities = cur.visibilities.remove(vis))
                } ?: cur
                CHIP_STEPS -> chip.itemKey.toIntOrNull()?.let { cnt ->
                    cur.copy(stepCounts = cur.stepCounts.remove(cnt))
                } ?: cur
                CHIP_ORDER -> cur.copy(catalogOrder = FootprintCatalogOrder.DEFAULT)
                else -> cur
            }
        }
    }

    fun clearAllFilters() {
        _uiState.update { cur ->
            val reset = FootprintBrowseFilter.DEFAULT.copy(
                recommendationOrder = cur.filter.recommendationOrder,
                revealHidden = cur.filter.revealHidden,
            )
            recompute(cur.copy(filterSnapshot = cur.filterSnapshot.clearAll(reset)))
        }
    }

    fun undoClearFilters() {
        _uiState.update { cur ->
            recompute(cur.copy(filterSnapshot = cur.filterSnapshot.undoClear()))
        }
    }

    // ---------- 移动端手动记录进度与坏档重置 ----------

    fun saveManualProgress(key: String, stage: Int, current: Long) {
        val acct = _uiState.value.activeAccountKey
        val catalog = _uiState.value.catalog
        val goal = catalog.byKey[key] ?: return
        val tier = goal.tier(stage)
        if (tier == null || current < 0L || current >= tier.target) {
            postNotice(uiTextOf(R.string.fp_manual_invalid_value))
            return
        }
        val atIso = FootprintsProgressStore.formatUtcIso(clock())
        val record = FootprintCardRecord(
            state = FootprintCardState.PROGRESS,
            cleared = stage - 1,
            stage = stage,
            current = current,
            stamp = null,
            at = atIso,
        )
        commitManualRecord(acct, key, record, catalog, atIso)
    }

    fun markManualReady(key: String, stage: Int) {
        val acct = _uiState.value.activeAccountKey
        val catalog = _uiState.value.catalog
        val goal = catalog.byKey[key] ?: return
        if (goal.tier(stage) == null) return
        val atIso = FootprintsProgressStore.formatUtcIso(clock())
        val record = FootprintCardRecord(
            state = FootprintCardState.READY,
            cleared = stage - 1,
            stage = stage,
            current = null,
            stamp = null,
            at = atIso,
        )
        commitManualRecord(acct, key, record, catalog, atIso)
    }

    fun markManualStamped(key: String, stampDate: String = FootprintsProgressStore.todayStampDate(clock())) {
        val acct = _uiState.value.activeAccountKey
        val catalog = _uiState.value.catalog
        val goal = catalog.byKey[key] ?: return
        val atIso = FootprintsProgressStore.formatUtcIso(clock())
        val record = FootprintCardRecord(
            state = FootprintCardState.STAMPED,
            cleared = goal.tiers.size,
            stage = null,
            current = null,
            stamp = stampDate,
            at = atIso,
        )
        commitManualRecord(acct, key, record, catalog, atIso)
    }

    fun clearManualCard(key: String) {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            ioMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) { progressStore.clearCard(acct, key) }
                if (acct != _uiState.value.activeAccountKey) return@withLock
                _uiState.update { cur ->
                    recompute(
                        cur.copy(
                            book = res.book,
                            storageBlocked = progressStore.isPersistBlocked(acct),
                        ),
                    )
                }
                if (res.applied) {
                    postNotice(uiTextOf(R.string.fp_manual_saved))
                }
            }
        }
    }

    fun resetAndUnblockStorage() {
        val acct = _uiState.value.activeAccountKey
        viewModelScope.launch {
            ioMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val writeRes = withContext(ioDispatcher) { progressStore.clearAndUnblock(acct) }
                if (acct != _uiState.value.activeAccountKey) return@withLock
                if (writeRes.ok) {
                    val fresh = withContext(ioDispatcher) { progressStore.load(acct) }
                    _uiState.update { cur ->
                        recompute(
                            cur.copy(
                                book = fresh,
                                storageBlocked = false,
                            ),
                        )
                    }
                    postNotice(uiTextOf(R.string.fp_storage_reset_done))
                }
            }
        }
    }

    private fun commitManualRecord(
        acct: String,
        key: String,
        record: FootprintCardRecord,
        catalog: FootprintsCatalog,
        atIso: String,
    ) {
        viewModelScope.launch {
            ioMutex.withLock {
                if (acct != _uiState.value.activeAccountKey) return@withLock
                val res = withContext(ioDispatcher) {
                    progressStore.recordManualCard(
                        accountId = acct,
                        key = key,
                        record = record,
                        catalog = catalog,
                        atIso = atIso,
                    )
                }
                if (acct != _uiState.value.activeAccountKey) return@withLock
                _uiState.update { cur ->
                    recompute(
                        cur.copy(
                            book = res.book,
                            storageBlocked = progressStore.isPersistBlocked(acct),
                        ),
                    )
                }
                if (res.applied) {
                    postNotice(uiTextOf(R.string.fp_manual_saved))
                } else {
                    postNotice(uiTextOf(R.string.fp_manual_invalid_value))
                }
            }
        }
    }

    private fun recompute(state: FootprintsHandbookUiState): FootprintsHandbookUiState {
        val journal = FootprintsRecommendationEngine.buildJournal(state.catalog, state.book)
        val browse = FootprintsRecommendationEngine.browse(journal, state.filter)
        val globalRec = FootprintsRecommendationEngine.recommend(journal.rows, state.filter.recommendationOrder)
        return state.copy(
            journal = journal,
            browseResult = browse,
            globalRecommendationCount = globalRec.items.size,
            globalNextStageRewards = globalRec.nextStageRewards,
        )
    }

    companion object {
        const val CHIP_QUERY: String = "query"
        const val CHIP_ROAD: String = "road"
        const val CHIP_GROUP: String = "group"
        const val CHIP_STATUS: String = "status"
        const val CHIP_VISIBILITY: String = "visibility"
        const val CHIP_STEPS: String = "steps"
        const val CHIP_ORDER: String = "order"

        fun defaultFactory(context: Context): ViewModelProvider.Factory = object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T {
                val appContext = context.applicationContext
                return FootprintsHandbookViewModel(
                    catalogLoader = { FootprintsCatalog.fromAssets(appContext) },
                    progressStore = FootprintsProgressStore(appContext),
                ) as T
            }
        }
    }
}
