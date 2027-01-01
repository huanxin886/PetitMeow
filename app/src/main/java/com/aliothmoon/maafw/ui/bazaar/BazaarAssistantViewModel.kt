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
import com.aliothmoon.maafw.bazaar.MAX_ROIS
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.bazaar.MarketImageIssue
import com.aliothmoon.maafw.bazaar.MarketImportPayload
import com.aliothmoon.maafw.bazaar.MarketImportVegRow
import com.aliothmoon.maafw.bazaar.MarketVegetableOwner
import com.aliothmoon.maafw.bazaar.SelectedStory
import com.aliothmoon.maafw.bazaar.StoryAuctionEngine
import com.aliothmoon.maafw.bazaar.StoryAuctionState
import com.aliothmoon.maafw.bazaar.StorySelectionAction
import com.aliothmoon.maafw.bazaar.buildVegetableOwner
import com.aliothmoon.maafw.bazaar.computeSlotRois
import com.aliothmoon.maafw.bazaar.encodeMarketImportPayload
import com.aliothmoon.maafw.bazaar.isStaleRequest
import com.aliothmoon.maafw.bazaar.parseMarketImage
import com.aliothmoon.maafw.bazaar.shopNamesFromPayload
import com.aliothmoon.maafw.bazaar.shouldRunRefinement
import com.aliothmoon.maafw.bazaar.vegetableRowsFromPayload
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import java.io.File
import java.time.ZoneId
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

enum class BazaarSectionTab {
    ROTATION_CALENDAR,
    STORY_AUCTION,
    MARKET_PROFIT,
}

/** 市集分享图离线 OCR 两阶段解析 UI 状态（对齐上游 PR #1758）。 */
data class MarketOcrImportState(
    val channel: MarketChannel = MarketChannel.VEGETABLE_PRICE,
    val parsing: Boolean = false,
    val payload: MarketImportPayload? = null,
    val issues: List<MarketImageIssue> = emptyList(),
    val owner: MarketVegetableOwner = MarketVegetableOwner(),
    val vegetableRows: List<MarketImportVegRow> = emptyList(),
    val shopNames: List<String> = emptyList(),
    val rejectedCount: Int = 0,
    val engineError: String? = null,
) {
    val hasResult: Boolean
        get() = payload != null || issues.isNotEmpty() || !engineError.isNullOrBlank()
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
    val ocrImport: MarketOcrImportState = MarketOcrImportState(),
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
    private val ocrGeneration = AtomicInteger(0)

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

    // ---- 分享图离线 OCR 导入（PR #1758） ----

    fun selectOcrChannel(channel: MarketChannel) {
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(
                ocrImport = MarketOcrImportState(channel = channel),
            )
        }
    }

    fun clearOcrImport() {
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(
                ocrImport = MarketOcrImportState(channel = prev.ocrImport.channel),
            )
        }
    }

    fun setOcrEngineError(message: String) {
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(
                ocrImport = prev.ocrImport.copy(
                    parsing = false,
                    payload = null,
                    issues = emptyList(),
                    vegetableRows = emptyList(),
                    shopNames = emptyList(),
                    rejectedCount = 0,
                    engineError = message,
                ),
            )
        }
    }

    /**
     * 在单一 `viewModelScope` IO 协程中串行执行 SAF 临时图拷贝与两阶段离线 OCR，
     * 并在 `finally` 中强制删除临时文件，杜绝界面作用域取消或异常导致的孤儿缓存泄漏。
     */
    fun runMarketShareImageOcr(
        copyImage: () -> Pair<File, Int>?,
        imageReadErrorMessage: String,
        ocrEngine: OfflineOcrEngine,
    ) {
        val startGen = ocrGeneration.incrementAndGet()
        val channel = _uiState.value.ocrImport.channel
        _uiState.update { prev ->
            prev.copy(
                ocrImport = MarketOcrImportState(
                    channel = channel,
                    parsing = true,
                ),
            )
        }
        viewModelScope.launch(Dispatchers.IO) {
            var tempFile: File? = null
            try {
                val copied = try {
                    copyImage()
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "BazaarAssistantViewModel: failed to copy share image")
                    null
                }
                if (copied == null) {
                    if (!isStaleRequest(startGen, ocrGeneration.get())) {
                        _uiState.update { prev ->
                            prev.copy(
                                ocrImport = MarketOcrImportState(
                                    channel = channel,
                                    parsing = false,
                                    engineError = imageReadErrorMessage,
                                ),
                            )
                        }
                    }
                    return@launch
                }
                tempFile = copied.first
                executeMarketImageOcrOnIo(
                    startGen = startGen,
                    channel = channel,
                    imageFile = copied.first,
                    imageWidth = copied.second,
                    ocrEngine = ocrEngine,
                )
            } finally {
                tempFile?.let { f -> runCatching { f.delete() } }
            }
        }
    }

    /**
     * 对本机市集分享图执行两阶段离线 OCR（全图定位槽位 + 逐槽位 ROI 补检）并经 [MarketImportKernel] 校验。
     * 通过 [isStaleRequest] 拦截在途过期回调；临时文件清理交由调用方负责或在此结束后删除。
     */
    fun runMarketImageOcr(
        imageFile: File,
        imageWidth: Int,
        ocrEngine: OfflineOcrEngine,
        deleteAfterDone: Boolean = true,
    ) {
        val startGen = ocrGeneration.incrementAndGet()
        val channel = _uiState.value.ocrImport.channel
        _uiState.update { prev ->
            prev.copy(
                ocrImport = MarketOcrImportState(
                    channel = channel,
                    parsing = true,
                ),
            )
        }
        viewModelScope.launch(Dispatchers.IO) {
            try {
                executeMarketImageOcrOnIo(
                    startGen = startGen,
                    channel = channel,
                    imageFile = imageFile,
                    imageWidth = imageWidth,
                    ocrEngine = ocrEngine,
                )
            } finally {
                if (deleteAfterDone) {
                    runCatching { imageFile.delete() }
                }
            }
        }
    }

    private suspend fun executeMarketImageOcrOnIo(
        startGen: Int,
        channel: MarketChannel,
        imageFile: File,
        imageWidth: Int,
        ocrEngine: OfflineOcrEngine,
    ) {
        val (parsedResult, errorMsg) = try {
            val fullBoxes = ocrEngine.recognizeRawBoxes(
                imagePath = imageFile.absolutePath,
                rois = null,
            ).firstOrNull().orEmpty()
            val nowMs = clock()
            val stage1 = parseMarketImage(
                full = fullBoxes,
                slots = emptyList(),
                channel = channel,
                width = imageWidth,
                nowMs = nowMs,
            )
            val finalRes = if (shouldRunRefinement(stage1.issues)) {
                val rois = computeSlotRois(fullBoxes, channel, imageWidth)
                if (rois.isNotEmpty() && rois.size <= MAX_ROIS) {
                    val slotBoxes = ocrEngine.recognizeRawBoxes(
                        imagePath = imageFile.absolutePath,
                        rois = rois.map { it.toIntList() },
                    )
                    parseMarketImage(
                        full = fullBoxes,
                        slots = slotBoxes,
                        channel = channel,
                        width = imageWidth,
                        nowMs = nowMs,
                    )
                } else {
                    stage1
                }
            } else {
                stage1
            }
            finalRes to null
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            null to (e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName)
        }

        if (isStaleRequest(startGen, ocrGeneration.get())) return

        if (errorMsg != null || parsedResult == null) {
            _uiState.update { prev ->
                prev.copy(
                    ocrImport = MarketOcrImportState(
                        channel = channel,
                        parsing = false,
                        engineError = errorMsg ?: "OCR execution failed",
                    ),
                )
            }
            return
        }

        val payload = parsedResult.payload
        val owner = payload?.let { buildVegetableOwner(it.identity) } ?: MarketVegetableOwner()
        val vegExtraction = if (payload != null && channel == MarketChannel.VEGETABLE_PRICE) {
            vegetableRowsFromPayload(payload)
        } else {
            null
        }
        val shopExtraction = if (payload != null && channel == MarketChannel.SHOP) {
            shopNamesFromPayload(payload)
        } else {
            null
        }
        val rejectedCount = (vegExtraction?.rejected?.size ?: 0) + (shopExtraction?.rejected?.size ?: 0)

        _uiState.update { prev ->
            prev.copy(
                ocrImport = MarketOcrImportState(
                    channel = channel,
                    parsing = false,
                    payload = payload,
                    issues = parsedResult.issues,
                    owner = owner,
                    vegetableRows = vegExtraction?.rows.orEmpty(),
                    shopNames = shopExtraction?.names.orEmpty(),
                    rejectedCount = rejectedCount,
                    engineError = null,
                ),
            )
        }
    }

    /** 导出当前 OCR 识别结果为 schema-v1 标准导入 JSON 字符串。 */
    fun encodeCurrentOcrPayloadJson(): String? =
        _uiState.value.ocrImport.payload?.let(::encodeMarketImportPayload)

    /** 导出当前 OCR 识别清单的纯文本摘要（方便直接粘贴分享或校验）。 */
    fun formatCurrentOcrSummaryText(): String? {
        val state = _uiState.value.ocrImport
        val payload = state.payload ?: return null
        return buildString {
            if (state.owner.starCode.isNotBlank()) {
                append(state.owner.starCode)
                if (state.owner.authorName.isNotBlank()) {
                    append(" · ")
                    append(state.owner.authorName)
                }
                append('\n')
            }
            if (state.channel == MarketChannel.VEGETABLE_PRICE) {
                state.vegetableRows.forEach { row ->
                    append(row.cropName)
                    append(": ")
                    append(row.price)
                    append('\n')
                }
            } else {
                state.shopNames.forEach { name ->
                    append(name)
                    append('\n')
                }
            }
            if (isEmpty()) {
                append(encodeMarketImportPayload(payload))
            }
        }.trim()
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
