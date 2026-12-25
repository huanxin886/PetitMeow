package com.aliothmoon.maafw.ui.bazaar

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.bazaar.BazaarActivityCategory
import com.aliothmoon.maafw.bazaar.BazaarActivitySchedule
import com.aliothmoon.maafw.bazaar.BazaarDaySchedule
import com.aliothmoon.maafw.bazaar.BazaarItemCategory
import com.aliothmoon.maafw.bazaar.BazaarMarketEngine
import com.aliothmoon.maafw.bazaar.BazaarMarketFilter
import com.aliothmoon.maafw.bazaar.BazaarMarketItem
import com.aliothmoon.maafw.bazaar.BazaarMarketSortMode
import com.aliothmoon.maafw.bazaar.BazaarProfitSummary
import com.aliothmoon.maafw.bazaar.BazaarRotationCalendarEngine
import com.aliothmoon.maafw.bazaar.BazaarScheduleStatus
import com.aliothmoon.maafw.bazaar.SelectedStory
import com.aliothmoon.maafw.bazaar.StoryAuctionEngine
import com.aliothmoon.maafw.bazaar.StoryAuctionState
import com.aliothmoon.maafw.bazaar.StorySelectionAction
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.time.ZoneId

enum class BazaarSectionTab {
    ROTATION_CALENDAR,
    STORY_AUCTION,
    MARKET_PROFIT,
}

data class BazaarAssistantUiState(
    val activeTab: BazaarSectionTab = BazaarSectionTab.ROTATION_CALENDAR,
    val nowMs: Long = 0L,
    val selectedActivityCategory: BazaarActivityCategory? = null,
    val selectedActivityStatus: BazaarScheduleStatus? = null,
    val schedules: List<BazaarActivitySchedule> = emptyList(),
    val upcomingCalendar: List<BazaarDaySchedule> = emptyList(),
    val storyState: StoryAuctionState = StoryAuctionState(),
    val marketFilter: BazaarMarketFilter = BazaarMarketFilter(),
    val filteredItems: List<BazaarMarketItem> = BazaarMarketEngine.DEFAULT_CATALOG,
    val basketQuantities: Map<String, Int> = emptyMap(),
    val profitSummary: BazaarProfitSummary = BazaarProfitSummary(),
)

/**
 * 星空街市轮换日历 + 梗力收购助手 ViewModel（零静默联网、纯本地离线推算与会话级故事管理）。
 */
class BazaarAssistantViewModel(
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val localizedItemNameOf: (BazaarMarketItem) -> String = { it.id },
    private val catalog: List<BazaarMarketItem> = BazaarMarketEngine.DEFAULT_CATALOG,
    private val tickIntervalMs: Long = 60_000L,
    autoTick: Boolean = true,
) : ViewModel() {

    private val _uiState = MutableStateFlow(buildInitialState())
    val uiState: StateFlow<BazaarAssistantUiState> = _uiState.asStateFlow()

    init {
        if (autoTick && tickIntervalMs > 0L) {
            viewModelScope.launch {
                while (isActive) {
                    delay(tickIntervalMs)
                    refreshCalendar()
                }
            }
        }
    }

    private fun buildInitialState(): BazaarAssistantUiState {
        val now = clock()
        val schedules = BazaarRotationCalendarEngine.evaluateAll(now, zoneId)
        val calendar = BazaarRotationCalendarEngine.buildUpcomingCalendar(now, horizonDays = 14, zoneId = zoneId)
        val filter = BazaarMarketFilter()
        val items = BazaarMarketEngine.filterAndSort(catalog, filter, localizedItemNameOf)
        return BazaarAssistantUiState(
            nowMs = now,
            schedules = schedules,
            upcomingCalendar = calendar,
            marketFilter = filter,
            filteredItems = items,
        )
    }

    fun selectTab(tab: BazaarSectionTab) {
        _uiState.update { it.copy(activeTab = tab) }
    }

    fun refreshCalendar() {
        val now = clock()
        _uiState.update { prev ->
            val all = BazaarRotationCalendarEngine.evaluateAll(now, zoneId)
            prev.copy(
                nowMs = now,
                schedules = BazaarRotationCalendarEngine.filterSchedules(
                    schedules = all,
                    category = prev.selectedActivityCategory,
                    status = prev.selectedActivityStatus,
                ),
                upcomingCalendar = BazaarRotationCalendarEngine.buildUpcomingCalendar(
                    nowMs = now,
                    horizonDays = 14,
                    zoneId = zoneId,
                ),
            )
        }
    }

    fun selectActivityCategory(category: BazaarActivityCategory?) {
        _uiState.update { prev ->
            val nextCat = if (prev.selectedActivityCategory == category) null else category
            val all = BazaarRotationCalendarEngine.evaluateAll(prev.nowMs, zoneId)
            prev.copy(
                selectedActivityCategory = nextCat,
                schedules = BazaarRotationCalendarEngine.filterSchedules(
                    schedules = all,
                    category = nextCat,
                    status = prev.selectedActivityStatus,
                ),
            )
        }
    }

    fun selectActivityStatus(status: BazaarScheduleStatus?) {
        _uiState.update { prev ->
            val nextStatus = if (prev.selectedActivityStatus == status) null else status
            val all = BazaarRotationCalendarEngine.evaluateAll(prev.nowMs, zoneId)
            prev.copy(
                selectedActivityStatus = nextStatus,
                schedules = BazaarRotationCalendarEngine.filterSchedules(
                    schedules = all,
                    category = prev.selectedActivityCategory,
                    status = nextStatus,
                ),
            )
        }
    }

    // ---- 梗力收购故事队列（#1523） ----

    fun editStoryDraft(draft: String) {
        _uiState.update { prev ->
            prev.copy(storyState = StoryAuctionEngine.editDraft(prev.storyState, draft))
        }
    }

    fun startStorySession() {
        _uiState.update { prev ->
            prev.copy(storyState = StoryAuctionEngine.start(prev.storyState))
        }
    }

    fun pauseStorySession() {
        _uiState.update { prev ->
            prev.copy(storyState = StoryAuctionEngine.pause(prev.storyState))
        }
    }

    fun clearStorySession() {
        _uiState.update { prev ->
            prev.copy(storyState = StoryAuctionEngine.resetAndClear())
        }
    }

    /** 推进或回退故事游标并返回待写入剪贴板的故事条目。 */
    fun consumeStory(action: StorySelectionAction): SelectedStory? {
        var result: SelectedStory? = null
        _uiState.update { prev ->
            val (nextState, picked) = StoryAuctionEngine.applyCopied(prev.storyState, action)
            result = picked
            prev.copy(storyState = nextState)
        }
        return result
    }

    // ---- 集市商品筛选与收益辅助 ----

    fun updateMarketCategory(category: BazaarItemCategory?) {
        updateMarketFilter { prev ->
            prev.copy(category = if (prev.category == category) null else category)
        }
    }

    fun updateMarketQuery(query: String) {
        updateMarketFilter { it.copy(query = query) }
    }

    fun updatePriceBounds(minPrice: Int?, maxPrice: Int?) {
        updateMarketFilter { it.copy(minPrice = minPrice, maxPrice = maxPrice) }
    }

    fun toggleProfitableOnly() {
        updateMarketFilter { it.copy(profitableOnly = !it.profitableOnly) }
    }

    fun updateMarketSort(sortMode: BazaarMarketSortMode) {
        updateMarketFilter { it.copy(sortMode = sortMode) }
    }

    fun updateAuctionMultiplier(multiplierPct: Int) {
        val clamped = multiplierPct.coerceIn(50, 300)
        _uiState.update { prev ->
            val nextFilter = prev.marketFilter.copy(auctionMultiplierPct = clamped)
            prev.copy(
                marketFilter = nextFilter,
                filteredItems = BazaarMarketEngine.filterAndSort(catalog, nextFilter, localizedItemNameOf),
                profitSummary = BazaarMarketEngine.summarizeBasket(catalog, prev.basketQuantities, clamped),
            )
        }
    }

    fun adjustBasketQuantity(itemId: String, delta: Int) {
        _uiState.update { prev ->
            val nextMap = LinkedHashMap(prev.basketQuantities)
            val nextQty = ((nextMap[itemId] ?: 0) + delta).coerceIn(0, 999)
            if (nextQty <= 0) {
                nextMap.remove(itemId)
            } else {
                nextMap[itemId] = nextQty
            }
            prev.copy(
                basketQuantities = nextMap,
                profitSummary = BazaarMarketEngine.summarizeBasket(
                    catalog = catalog,
                    quantitiesById = nextMap,
                    auctionMultiplierPct = prev.marketFilter.auctionMultiplierPct,
                ),
            )
        }
    }

    fun clearBasket() {
        _uiState.update { prev ->
            prev.copy(
                basketQuantities = emptyMap(),
                profitSummary = BazaarProfitSummary(),
            )
        }
    }

    private fun updateMarketFilter(transform: (BazaarMarketFilter) -> BazaarMarketFilter) {
        _uiState.update { prev ->
            val nextFilter = transform(prev.marketFilter)
            prev.copy(
                marketFilter = nextFilter,
                filteredItems = BazaarMarketEngine.filterAndSort(catalog, nextFilter, localizedItemNameOf),
            )
        }
    }
}
