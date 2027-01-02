package com.aliothmoon.maafw.ui.aggregator

import android.content.Context
import androidx.annotation.StringRes
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.aggregator.AccountPriceAlertState
import com.aliothmoon.maafw.aggregator.AccountShoppingListState
import com.aliothmoon.maafw.aggregator.AggregatorChannel
import com.aliothmoon.maafw.aggregator.AggregatorClient
import com.aliothmoon.maafw.aggregator.AggregatorClock
import com.aliothmoon.maafw.aggregator.AggregatorDataCatalog
import com.aliothmoon.maafw.aggregator.AggregatorEndpoint
import com.aliothmoon.maafw.aggregator.AggregatorError
import com.aliothmoon.maafw.aggregator.AggregatorErrorCode
import com.aliothmoon.maafw.aggregator.AggregatorFeedQuery
import com.aliothmoon.maafw.aggregator.AggregatorFeedResult
import com.aliothmoon.maafw.aggregator.AggregatorFormatting
import com.aliothmoon.maafw.aggregator.AggregatorIdentitiesState
import com.aliothmoon.maafw.aggregator.AggregatorIdentityProfile
import com.aliothmoon.maafw.aggregator.AggregatorIdentityStore
import com.aliothmoon.maafw.aggregator.AggregatorListingItem
import com.aliothmoon.maafw.aggregator.AggregatorMutationResult
import com.aliothmoon.maafw.aggregator.AggregatorMyPost
import com.aliothmoon.maafw.aggregator.AggregatorPublishDraft
import com.aliothmoon.maafw.aggregator.AggregatorPublishIdentity
import com.aliothmoon.maafw.aggregator.AggregatorShopCatalog
import com.aliothmoon.maafw.aggregator.AggregatorShopFacets
import com.aliothmoon.maafw.aggregator.AggregatorShopFilters
import com.aliothmoon.maafw.aggregator.AggregatorShopScanBridge
import com.aliothmoon.maafw.aggregator.AggregatorSource
import com.aliothmoon.maafw.aggregator.AggregatorSyncSource
import com.aliothmoon.maafw.aggregator.ConsignmentDraftRow
import com.aliothmoon.maafw.aggregator.ConsignmentItemPublishInput
import com.aliothmoon.maafw.aggregator.DAILY_VISIT_PURCHASES
import com.aliothmoon.maafw.aggregator.FeaturedFlowerDraftRow
import com.aliothmoon.maafw.aggregator.FeaturedFlowerPublishInput
import com.aliothmoon.maafw.aggregator.OwnedPostTokenEntry
import com.aliothmoon.maafw.aggregator.PrebuiltShopCollectionIndex
import com.aliothmoon.maafw.aggregator.PriceAlertEvaluation
import com.aliothmoon.maafw.aggregator.PriceAlertHit
import com.aliothmoon.maafw.aggregator.PriceAlertStore
import com.aliothmoon.maafw.aggregator.ShopCatalogItem
import com.aliothmoon.maafw.aggregator.ShopCollectionBadgeState
import com.aliothmoon.maafw.aggregator.ShopFilterGroup
import com.aliothmoon.maafw.aggregator.ShopItemScanResult
import com.aliothmoon.maafw.aggregator.ShopOffersService
import com.aliothmoon.maafw.aggregator.ShopOffersTodayResult
import com.aliothmoon.maafw.aggregator.ShopPurchaseQuotaSnapshot
import com.aliothmoon.maafw.aggregator.ShopPurchaseQuotaStore
import com.aliothmoon.maafw.aggregator.ShopQueryMode
import com.aliothmoon.maafw.aggregator.ShopSellerPageResult
import com.aliothmoon.maafw.aggregator.ShopStop
import com.aliothmoon.maafw.aggregator.ShoppingListItem
import com.aliothmoon.maafw.aggregator.ShoppingListStore
import com.aliothmoon.maafw.aggregator.ShoppingPlanResult
import com.aliothmoon.maafw.aggregator.ShoppingStopReceipt
import com.aliothmoon.maafw.aggregator.ShoppingStopsPlanner
import com.aliothmoon.maafw.aggregator.VegetablePriceDraftRow
import com.aliothmoon.maafw.aggregator.VegetablePricePublishInput
import com.aliothmoon.maafw.bazaar.MAX_ROIS
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.bazaar.MarketImageIssue
import com.aliothmoon.maafw.bazaar.MarketImportPayload
import com.aliothmoon.maafw.bazaar.MarketImportVegRow
import com.aliothmoon.maafw.bazaar.MarketVegetableOwner
import com.aliothmoon.maafw.bazaar.buildVegetableOwner
import com.aliothmoon.maafw.bazaar.computeSlotRois
import com.aliothmoon.maafw.bazaar.isStaleRequest
import com.aliothmoon.maafw.bazaar.parseMarketImage
import com.aliothmoon.maafw.bazaar.planShopFill
import com.aliothmoon.maafw.bazaar.shopNamesFromPayload
import com.aliothmoon.maafw.bazaar.shouldRunRefinement
import com.aliothmoon.maafw.bazaar.splitShopItemNames
import com.aliothmoon.maafw.bazaar.vegetableRowsFromPayload
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.PinyinSearch
import java.io.File
import java.util.UUID
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import okhttp3.OkHttpClient
import org.koin.core.context.GlobalContext
import timber.log.Timber

/** 聚合站页面顶层分栏：5 个频道 + 2 个本地联动工具面板。 */
enum class AggregatorTopSection {
    SHOP,
    VEGETABLE_PRICE,
    FEATURED_FLOWER,
    CONSIGNMENT,
    WANTED,
    SHOPPING_LIST,
    PRICE_ALERTS,
    ;

    fun toChannelOrNull(): AggregatorChannel? = when (this) {
        SHOP -> AggregatorChannel.SHOP
        VEGETABLE_PRICE -> AggregatorChannel.VEGETABLE_PRICE
        FEATURED_FLOWER -> AggregatorChannel.FEATURED_FLOWER
        CONSIGNMENT -> AggregatorChannel.CONSIGNMENT
        WANTED -> AggregatorChannel.WANTED
        SHOPPING_LIST, PRICE_ALERTS -> null
    }

    companion object {
        fun fromChannel(channel: AggregatorChannel): AggregatorTopSection = when (channel) {
            AggregatorChannel.SHOP -> SHOP
            AggregatorChannel.VEGETABLE_PRICE -> VEGETABLE_PRICE
            AggregatorChannel.FEATURED_FLOWER -> FEATURED_FLOWER
            AggregatorChannel.CONSIGNMENT -> CONSIGNMENT
            AggregatorChannel.WANTED -> WANTED
        }
    }
}

/** 今日菜价排序模式。 */
enum class VegetableSortMode(val sortField: String, val order: String) {
    PRICE_DESC("price", "desc"),
    PRICE_ASC("price", "asc"),
    LATEST("created_at", "desc"),
}

/** 一次性 Snackbar 提示事件。 */
data class AggregatorNotice(
    @param:StringRes val messageRes: Int,
    val formatArgs: List<Any> = emptyList(),
    val token: Long,
)

/** 分享图离线 OCR 导入弹窗状态。 */
data class AggregatorOcrImportState(
    val channel: MarketChannel = MarketChannel.SHOP,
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

    val canApplyToDraft: Boolean
        get() = !parsing && payload != null &&
            ((channel == MarketChannel.SHOP && shopNames.isNotEmpty()) ||
                (channel == MarketChannel.VEGETABLE_PRICE && vegetableRows.isNotEmpty()))
}

/** 商店分组单品卖家列表弹窗状态。 */
data class AggregatorShopSellersState(
    val itemName: String = "",
    val sellers: List<AggregatorListingItem> = emptyList(),
    val total: Int = 0,
    val nextOffset: Int? = null,
    val loading: Boolean = false,
    val error: AggregatorError? = null,
)

/** 我的发布弹窗状态。 */
data class AggregatorMyPostsState(
    val open: Boolean = false,
    val loading: Boolean = false,
    val posts: List<AggregatorMyPost> = emptyList(),
    val errorMessage: String? = null,
    val busyKeys: Set<String> = emptySet(),
)

/** 购物清单、今日在售反查与选店路线规划 UI 状态（PR #1933）。 */
data class AggregatorShoppingListUiState(
    val accountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val state: AccountShoppingListState = AccountShoppingListState(),
    val addQuery: String = "",
    val suggestions: List<ShopCatalogItem> = emptyList(),
    val checkingOffers: Boolean = false,
    val progressDone: Int = 0,
    val progressTotal: Int = 0,
    val offersResult: ShopOffersTodayResult? = null,
    val routeExpanded: Boolean = false,
    val routeDayKey: String = "",
    val quotaLeft: Int = DAILY_VISIT_PURCHASES,
    val quotaSnapshot: ShopPurchaseQuotaSnapshot? = null,
    val skippedStarCodes: Set<String> = emptySet(),
    val routePlan: ShoppingPlanResult? = null,
    val lastReceipt: ShoppingStopReceipt? = null,
    val routeConflict: Boolean = false,
)

/** 菜价目标提醒 UI 状态（总开关默认关闭）。 */
data class AggregatorPriceAlertsUiState(
    val accountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val state: AccountPriceAlertState = AccountPriceAlertState(enabled = false),
    val checking: Boolean = false,
    val lastHits: List<PriceAlertHit> = emptyList(),
    val lastCheckedAtMs: Long = 0L,
    val checkedWithMasterOff: Boolean = false,
)

/** 发布弹窗状态（严禁静默提交，始终由用户人工确认）。 */
data class AggregatorPublishUiState(
    val open: Boolean = false,
    val channel: AggregatorChannel = AggregatorChannel.SHOP,
    val submitting: Boolean = false,
    val restoredFromDraft: Boolean = false,
    val errorText: String? = null,
    @param:StringRes val validationErrorRes: Int? = null,
    val identity: AggregatorPublishIdentity = AggregatorPublishIdentity(),
    val shopNamesText: String = "",
    val vegetableRows: List<VegetablePriceDraftRow> = emptyList(),
    val flowerRows: List<FeaturedFlowerDraftRow> = emptyList(),
    val consignmentRows: List<ConsignmentDraftRow> = emptyList(),
    val wantedItemName: String = "",
    val wantedItemCount: String = "1",
    val wantedPostUrl: String = "",
)

/** 聚合站广场总不可变 UI 状态。 */
data class AggregatorUiState(
    val source: AggregatorSource = AggregatorSource.CN,
    val activeSection: AggregatorTopSection = AggregatorTopSection.SHOP,
    val activeChannel: AggregatorChannel = AggregatorChannel.SHOP,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    // 频道列表拉取与分页状态
    val loading: Boolean = false,
    val loadingMore: Boolean = false,
    val rawItems: List<AggregatorListingItem> = emptyList(),
    val displayItems: List<AggregatorListingItem> = emptyList(),
    val total: Int = 0,
    val page: Int = 1,
    val hasMore: Boolean = false,
    val nextCursor: String? = null,
    val syncSource: AggregatorSyncSource? = null,
    val fromCache: Boolean = false,
    val stale: Boolean = false,
    val degradedReason: String? = null,
    val fetchedAtMs: Long = 0L,
    val cooldownUntilMs: Long = 0L,
    val nextResetAtMs: Long? = null,
    val feedError: AggregatorError? = null,
    // 频道筛选状态
    val searchQuery: String = "",
    val shopFilters: AggregatorShopFilters = AggregatorShopFilters(),
    val shopFacets: AggregatorShopFacets = AggregatorShopFacets(),
    val shopFilterDrawerExpanded: Boolean = false,
    val shopUncollectedOnly: Boolean = false,
    val collectedNames: Set<String> = emptySet(),
    val shopCollectionStates: Map<String, ShopCollectionBadgeState> = emptyMap(),
    val selectedCropFilter: String = "",
    val vegetableSort: VegetableSortMode = VegetableSortMode.PRICE_DESC,
    val selectedFlowerFilter: String = "",
    val tradeOpenOnly: Boolean = false,
    // 互动 / 身份 / 草稿 / 弹窗
    val busyActionKeys: Set<String> = emptySet(),
    val likedKeys: Set<String> = emptySet(),
    val identitiesState: AggregatorIdentitiesState = AggregatorIdentitiesState(),
    val publishState: AggregatorPublishUiState = AggregatorPublishUiState(),
    val myPostsState: AggregatorMyPostsState = AggregatorMyPostsState(),
    val sellersDialog: AggregatorShopSellersState? = null,
    val identityDialogOpen: Boolean = false,
    val ocrDialogOpen: Boolean = false,
    val ocrState: AggregatorOcrImportState = AggregatorOcrImportState(),
    val pendingScanResult: ShopItemScanResult? = null,
    val shoppingList: AggregatorShoppingListUiState = AggregatorShoppingListUiState(),
    val priceAlerts: AggregatorPriceAlertsUiState = AggregatorPriceAlertsUiState(),
    val notice: AggregatorNotice? = null,
) {
    fun cooldownRemainingSeconds(nowMs: Long): Int {
        val remain = cooldownUntilMs - nowMs
        return if (remain <= 0L) 0 else ((remain + 999L) / 1000L).toInt()
    }
}

/**
 * 聚合站核心依赖网关接口：隔离网络客户端、商店目录与持久化存储，
 * 使生产环境 100% 透传 `com.aliothmoon.maafw.aggregator` 实装且单元测试可完全确定性注入并发竞态。
 */
interface AggregatorGateway {
    val identitiesFlow: StateFlow<AggregatorIdentitiesState>
    val likesFlow: StateFlow<Set<String>>
    val draftsFlow: StateFlow<Map<AggregatorChannel, AggregatorPublishDraft>>
    val latestScanFlow: StateFlow<ShopItemScanResult?>
    val pendingScanDraftFlow: SharedFlow<AggregatorPublishDraft.Shop>

    suspend fun loadShopCatalog(): AggregatorShopCatalog
    fun ensureIdentityStoreLoaded() {}
    suspend fun fetchFeed(query: AggregatorFeedQuery): AggregatorFeedResult
    suspend fun fetchShopSellers(
        itemName: String,
        offset: Int,
        limit: Int,
        source: AggregatorSource,
        forceRefresh: Boolean,
    ): ShopSellerPageResult

    suspend fun fetchMyPosts(
        ownerTokens: Map<AggregatorChannel, Map<String, String>>,
        source: AggregatorSource,
    ): Result<List<AggregatorMyPost>>

    suspend fun publishShopItems(
        identity: AggregatorPublishIdentity,
        itemNames: List<String>,
        clientToken: String,
    ): AggregatorMutationResult

    suspend fun publishVegetablePrice(
        input: VegetablePricePublishInput,
        clientToken: String,
    ): AggregatorMutationResult

    suspend fun publishFeaturedFlowers(items: List<FeaturedFlowerPublishInput>): AggregatorMutationResult

    suspend fun publishConsignmentItems(
        identity: AggregatorPublishIdentity,
        items: List<ConsignmentItemPublishInput>,
        clientToken: String,
    ): AggregatorMutationResult

    suspend fun publishWantedItem(
        identity: AggregatorPublishIdentity,
        itemName: String,
        itemCount: Int,
        miyoushePost: String,
        clientToken: String,
    ): AggregatorMutationResult

    suspend fun delistPost(
        channel: AggregatorChannel,
        postId: String,
        ownerToken: String,
    ): AggregatorMutationResult

    suspend fun markConsignmentSoldOut(itemId: String, clientToken: String): AggregatorMutationResult
    suspend fun likeItem(
        channel: AggregatorChannel,
        itemId: String,
        likerToken: String,
    ): AggregatorMutationResult

    suspend fun offersToday(
        itemNames: List<String>,
        source: AggregatorSource,
        onProgress: (done: Int, total: Int) -> Unit,
    ): ShopOffersTodayResult

    suspend fun offersTodayForShopping(
        namesById: Map<String, String>,
        source: AggregatorSource,
        onProgress: (done: Int, total: Int) -> Unit,
    ): ShopOffersTodayResult = offersToday(namesById.values.toList(), source, onProgress)

    fun getOrCreateClientToken(): String
    fun defaultPublishIdentity(): AggregatorPublishIdentity
    fun upsertIdentity(profile: AggregatorIdentityProfile, setAsDefault: Boolean): Boolean
    fun removeIdentity(profileId: String): Boolean
    fun setDefaultIdentity(profileId: String?): Boolean
    fun recordOwnerTokens(channel: AggregatorChannel, entries: List<OwnedPostTokenEntry>, nowMs: Long): Boolean
    fun removeOwnerToken(channel: AggregatorChannel, postId: String): Boolean
    fun getAllOwnerTokens(nowMs: Long): Map<AggregatorChannel, Map<String, String>>
    fun isLiked(channel: AggregatorChannel, itemId: String): Boolean
    fun setLiked(channel: AggregatorChannel, itemId: String, liked: Boolean): Boolean
    fun saveDraft(channel: AggregatorChannel, draft: AggregatorPublishDraft?): Boolean
    fun clearDraft(channel: AggregatorChannel): Boolean

    fun loadShoppingList(accountKey: String): AccountShoppingListState
    fun addOrIncrementShoppingItem(
        accountKey: String,
        itemName: String,
        delta: Int,
        catalogCategory: String,
        catalogQuality: String,
    ): AccountShoppingListState

    fun setShoppingItemQuantity(
        accountKey: String,
        itemName: String,
        quantity: Int,
        catalogCategory: String,
        catalogQuality: String,
    ): AccountShoppingListState

    fun removeShoppingItem(accountKey: String, itemName: String): AccountShoppingListState
    fun clearShoppingList(accountKey: String): Boolean

    fun replaceShoppingBatch(
        accountKey: String,
        expected: List<ShoppingListItem>,
        next: List<ShoppingListItem>,
    ): Boolean = false

    fun loadShopPurchaseQuota(accountKey: String, dayKey: String): ShopPurchaseQuotaSnapshot =
        ShopPurchaseQuotaSnapshot(accountKey, dayKey, DAILY_VISIT_PURCHASES, 0L)

    fun setShopPurchaseQuota(accountKey: String, dayKey: String, remaining: Int): ShopPurchaseQuotaSnapshot =
        ShopPurchaseQuotaSnapshot(accountKey, dayKey, remaining.coerceIn(0, DAILY_VISIT_PURCHASES), 0L)

    fun deductShopPurchaseQuota(accountKey: String, dayKey: String, amount: Int): ShopPurchaseQuotaSnapshot? = null

    fun restoreShopPurchaseQuota(expected: ShopPurchaseQuotaSnapshot, addBack: Int): Boolean = false

    fun loadPriceAlerts(accountKey: String): AccountPriceAlertState
    fun setPriceAlertsMasterEnabled(accountKey: String, enabled: Boolean): AccountPriceAlertState
    fun upsertPriceAlertRule(
        accountKey: String,
        crop: String,
        targetPrice: Int,
        ruleEnabled: Boolean,
    ): AccountPriceAlertState

    fun removePriceAlertRule(accountKey: String, crop: String): AccountPriceAlertState
    fun markPriceAlertsNotified(accountKey: String, dedupKeys: Collection<String>): AccountPriceAlertState
    fun evaluatePriceAlerts(
        accountKey: String,
        listings: List<AggregatorListingItem>,
        windowKey: String,
        respectMasterSwitch: Boolean,
        nowMs: Long,
    ): PriceAlertEvaluation

    fun consumeLatestScan(): ShopItemScanResult?
    fun buildScanDraft(
        result: ShopItemScanResult,
        identity: AggregatorPublishIdentity?,
        excludeSoldOut: Boolean,
        existingNamesRaw: String,
    ): AggregatorPublishDraft.Shop
}

/** 生产默认实现：直连 `com.aliothmoon.maafw.aggregator` 引擎与分账存储。 */
class DefaultAggregatorGateway(
    private val client: AggregatorClient,
    private val shopOffersService: ShopOffersService,
    private val identityStore: AggregatorIdentityStore,
    private val shoppingListStore: ShoppingListStore,
    private val priceAlertStore: PriceAlertStore,
    private val catalogLoader: () -> AggregatorShopCatalog,
    private val purchaseQuotaStore: ShopPurchaseQuotaStore = ShopPurchaseQuotaStore(),
) : AggregatorGateway {
    override val identitiesFlow: StateFlow<AggregatorIdentitiesState> get() = identityStore.identities
    override val likesFlow: StateFlow<Set<String>> get() = identityStore.likes
    override val draftsFlow: StateFlow<Map<AggregatorChannel, AggregatorPublishDraft>> get() = identityStore.drafts
    override val latestScanFlow: StateFlow<ShopItemScanResult?> get() = AggregatorShopScanBridge.latestScan
    override val pendingScanDraftFlow: SharedFlow<AggregatorPublishDraft.Shop>
        get() = AggregatorShopScanBridge.pendingDraftEvents

    override suspend fun loadShopCatalog(): AggregatorShopCatalog = catalogLoader()

    override fun ensureIdentityStoreLoaded() {
        identityStore.ensureLoaded()
    }

    override suspend fun fetchFeed(query: AggregatorFeedQuery): AggregatorFeedResult =
        client.fetchFeed(query)

    override suspend fun fetchShopSellers(
        itemName: String,
        offset: Int,
        limit: Int,
        source: AggregatorSource,
        forceRefresh: Boolean,
    ): ShopSellerPageResult = client.fetchShopSellers(
        itemName = itemName,
        offset = offset,
        limit = limit,
        source = source,
        forceRefresh = forceRefresh,
    )

    override suspend fun fetchMyPosts(
        ownerTokens: Map<AggregatorChannel, Map<String, String>>,
        source: AggregatorSource,
    ): Result<List<AggregatorMyPost>> = client.fetchMyPosts(ownerTokens = ownerTokens, source = source)

    override suspend fun publishShopItems(
        identity: AggregatorPublishIdentity,
        itemNames: List<String>,
        clientToken: String,
    ): AggregatorMutationResult = client.publishShopItems(
        identity = identity,
        itemNames = itemNames,
        clientToken = clientToken,
    )

    override suspend fun publishVegetablePrice(
        input: VegetablePricePublishInput,
        clientToken: String,
    ): AggregatorMutationResult = client.publishVegetablePrice(input = input, clientToken = clientToken)

    override suspend fun publishFeaturedFlowers(
        items: List<FeaturedFlowerPublishInput>,
    ): AggregatorMutationResult = client.publishFeaturedFlowers(items = items)

    override suspend fun publishConsignmentItems(
        identity: AggregatorPublishIdentity,
        items: List<ConsignmentItemPublishInput>,
        clientToken: String,
    ): AggregatorMutationResult = client.publishConsignmentItems(
        identity = identity,
        items = items,
        clientToken = clientToken,
    )

    override suspend fun publishWantedItem(
        identity: AggregatorPublishIdentity,
        itemName: String,
        itemCount: Int,
        miyoushePost: String,
        clientToken: String,
    ): AggregatorMutationResult = client.publishWantedItem(
        identity = identity,
        itemName = itemName,
        itemCount = itemCount,
        miyoushePost = miyoushePost,
        clientToken = clientToken,
    )

    override suspend fun delistPost(
        channel: AggregatorChannel,
        postId: String,
        ownerToken: String,
    ): AggregatorMutationResult = client.delistPost(channel = channel, postId = postId, ownerToken = ownerToken)

    override suspend fun markConsignmentSoldOut(
        itemId: String,
        clientToken: String,
    ): AggregatorMutationResult = client.markConsignmentSoldOut(itemId = itemId, clientToken = clientToken)

    override suspend fun likeItem(
        channel: AggregatorChannel,
        itemId: String,
        likerToken: String,
    ): AggregatorMutationResult = client.likeItem(channel = channel, itemId = itemId, likerToken = likerToken)

    override suspend fun offersToday(
        itemNames: List<String>,
        source: AggregatorSource,
        onProgress: (done: Int, total: Int) -> Unit,
    ): ShopOffersTodayResult = shopOffersService.offersToday(
        itemNames = itemNames,
        source = source,
        onProgress = onProgress,
    )

    override suspend fun offersTodayForShopping(
        namesById: Map<String, String>,
        source: AggregatorSource,
        onProgress: (done: Int, total: Int) -> Unit,
    ): ShopOffersTodayResult = shopOffersService.offersTodayForShopping(
        namesById = namesById,
        source = source,
        onProgress = onProgress,
    )

    override fun getOrCreateClientToken(): String = identityStore.getOrCreateClientToken()
    override fun defaultPublishIdentity(): AggregatorPublishIdentity = identityStore.defaultPublishIdentity()

    override fun upsertIdentity(profile: AggregatorIdentityProfile, setAsDefault: Boolean): Boolean =
        identityStore.upsertIdentity(profile, setAsDefault)

    override fun removeIdentity(profileId: String): Boolean = identityStore.removeIdentity(profileId)
    override fun setDefaultIdentity(profileId: String?): Boolean = identityStore.setDefaultIdentity(profileId)

    override fun recordOwnerTokens(
        channel: AggregatorChannel,
        entries: List<OwnedPostTokenEntry>,
        nowMs: Long,
    ): Boolean = identityStore.recordOwnerTokens(channel, entries, nowMs)

    override fun removeOwnerToken(channel: AggregatorChannel, postId: String): Boolean =
        identityStore.removeOwnerToken(channel, postId)

    override fun getAllOwnerTokens(nowMs: Long): Map<AggregatorChannel, Map<String, String>> =
        identityStore.getAllOwnerTokens(nowMs)

    override fun isLiked(channel: AggregatorChannel, itemId: String): Boolean =
        identityStore.isLiked(channel, itemId)

    override fun setLiked(channel: AggregatorChannel, itemId: String, liked: Boolean): Boolean =
        identityStore.setLiked(channel, itemId, liked)

    override fun saveDraft(channel: AggregatorChannel, draft: AggregatorPublishDraft?): Boolean =
        identityStore.saveDraft(channel, draft)

    override fun clearDraft(channel: AggregatorChannel): Boolean = identityStore.clearDraft(channel)

    override fun loadShoppingList(accountKey: String): AccountShoppingListState =
        shoppingListStore.load(accountKey)

    override fun addOrIncrementShoppingItem(
        accountKey: String,
        itemName: String,
        delta: Int,
        catalogCategory: String,
        catalogQuality: String,
    ): AccountShoppingListState = shoppingListStore.addOrIncrement(
        accountKey = accountKey,
        itemName = itemName,
        delta = delta,
        catalogCategory = catalogCategory,
        catalogQuality = catalogQuality,
    )

    override fun setShoppingItemQuantity(
        accountKey: String,
        itemName: String,
        quantity: Int,
        catalogCategory: String,
        catalogQuality: String,
    ): AccountShoppingListState = shoppingListStore.setQuantity(
        accountKey = accountKey,
        itemName = itemName,
        quantity = quantity,
        catalogCategory = catalogCategory,
        catalogQuality = catalogQuality,
    )

    override fun removeShoppingItem(accountKey: String, itemName: String): AccountShoppingListState =
        shoppingListStore.remove(accountKey, itemName)

    override fun clearShoppingList(accountKey: String): Boolean = shoppingListStore.clear(accountKey)

    override fun replaceShoppingBatch(
        accountKey: String,
        expected: List<ShoppingListItem>,
        next: List<ShoppingListItem>,
    ): Boolean = shoppingListStore.replaceBatch(accountKey, expected, next)

    override fun loadShopPurchaseQuota(accountKey: String, dayKey: String): ShopPurchaseQuotaSnapshot =
        purchaseQuotaStore.snapshot(accountKey, dayKey)

    override fun setShopPurchaseQuota(accountKey: String, dayKey: String, remaining: Int): ShopPurchaseQuotaSnapshot =
        purchaseQuotaStore.setRemaining(accountKey, dayKey, remaining)

    override fun deductShopPurchaseQuota(accountKey: String, dayKey: String, amount: Int): ShopPurchaseQuotaSnapshot? =
        purchaseQuotaStore.deduct(accountKey, dayKey, amount)

    override fun restoreShopPurchaseQuota(expected: ShopPurchaseQuotaSnapshot, addBack: Int): Boolean =
        purchaseQuotaStore.restoreIfMatches(expected, addBack)

    override fun loadPriceAlerts(accountKey: String): AccountPriceAlertState = priceAlertStore.load(accountKey)

    override fun setPriceAlertsMasterEnabled(accountKey: String, enabled: Boolean): AccountPriceAlertState =
        priceAlertStore.setMasterEnabled(accountKey, enabled)

    override fun upsertPriceAlertRule(
        accountKey: String,
        crop: String,
        targetPrice: Int,
        ruleEnabled: Boolean,
    ): AccountPriceAlertState = priceAlertStore.upsertRule(accountKey, crop, targetPrice, ruleEnabled)

    override fun removePriceAlertRule(accountKey: String, crop: String): AccountPriceAlertState =
        priceAlertStore.removeRule(accountKey, crop)

    override fun markPriceAlertsNotified(
        accountKey: String,
        dedupKeys: Collection<String>,
    ): AccountPriceAlertState = priceAlertStore.markNotified(accountKey, dedupKeys)

    override fun evaluatePriceAlerts(
        accountKey: String,
        listings: List<AggregatorListingItem>,
        windowKey: String,
        respectMasterSwitch: Boolean,
        nowMs: Long,
    ): PriceAlertEvaluation = priceAlertStore.evaluatePriceAlerts(
        accountKey = accountKey,
        listings = listings,
        windowKey = windowKey,
        respectMasterSwitch = respectMasterSwitch,
        nowMs = nowMs,
    )

    override fun consumeLatestScan(): ShopItemScanResult? = AggregatorShopScanBridge.consumeLatestScan()

    override fun buildScanDraft(
        result: ShopItemScanResult,
        identity: AggregatorPublishIdentity?,
        excludeSoldOut: Boolean,
        existingNamesRaw: String,
    ): AggregatorPublishDraft.Shop = AggregatorShopScanBridge.buildShopDraft(
        result = result,
        identity = identity,
        excludeSoldOut = excludeSoldOut,
        existingNamesRaw = existingNamesRaw,
    )
}

/**
 * 线上聚合站五频道广场 ViewModel。
 *
 * 并发与状态安全约束：
 * 1. 所有列表拉取/分页/筛选重建/账号切换/卖家反查/OCR 均采用 `Job` 取消旧请求 + 单调序列号校验 + `_uiState.update` 原子合并，
 *    杜绝乱序回调覆盖最新 UI 状态；
 * 2. 购物清单与菜价提醒按 `accountKey` 隔离持久化，所有异步写回前严格核对 `accountKey == _uiState.value.activeAccountKey`；
 * 3. 网络与磁盘 IO 全部切 `ioDispatcher`，严禁阻塞主线程；
 * 4. 任何 OCR 或 `PetitShopItemScan` 扫描结果仅预填草稿，严禁自动静默联网发布。
 */
class AggregatorViewModel(
    private val gateway: AggregatorGateway,
    initialSource: AggregatorSource = AggregatorSource.CN,
    initialChannel: AggregatorChannel = AggregatorChannel.SHOP,
    private val accountRegistryFlow: StateFlow<AccountRegistrySnapshot> = AccountScopedStatsBus.registryState,
    private val albumStateFlow: StateFlow<AlbumProgressSnapshot> = AlbumProgressBus.state,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val computeDispatcher: CoroutineDispatcher = Dispatchers.Default,
    private val clock: () -> Long = System::currentTimeMillis,
    autoLoadInitialFeed: Boolean = true,
) : ViewModel() {

    private val effectiveInitialChannel = if (initialSource.supportsChannel(initialChannel)) {
        initialChannel
    } else {
        initialSource.supportedChannels.firstOrNull() ?: AggregatorChannel.SHOP
    }

    private val initialAccountKey = accountRegistryFlow.value.activeAccountKey

    private val _uiState = MutableStateFlow(
        AggregatorUiState(
            source = initialSource,
            activeSection = AggregatorTopSection.fromChannel(effectiveInitialChannel),
            activeChannel = effectiveInitialChannel,
            activeAccountKey = initialAccountKey,
            accounts = accountRegistryFlow.value.accounts,
            identitiesState = gateway.identitiesFlow.value,
            likedKeys = gateway.likesFlow.value,
            collectedNames = emptySet(),
            pendingScanResult = gateway.latestScanFlow.value?.takeIf(AggregatorShopScanBridge::hasPublishableItems),
            shoppingList = AggregatorShoppingListUiState(accountKey = initialAccountKey),
            priceAlerts = AggregatorPriceAlertsUiState(accountKey = initialAccountKey),
        ),
    )
    val uiState: StateFlow<AggregatorUiState> = _uiState.asStateFlow()

    @Volatile
    private var shopCatalog: AggregatorShopCatalog = AggregatorShopCatalog.EMPTY

    @Volatile
    private var latestAlbumSnapshot: AlbumProgressSnapshot = albumStateFlow.value

    @Volatile
    private var collectedIndex: PrebuiltShopCollectionIndex = PrebuiltShopCollectionIndex.EMPTY

    private val noticeSeq = AtomicLong(1L)
    private val feedLoadSeq = AtomicLong(0L)
    private val filterRebuildSeq = AtomicLong(0L)
    private val accountLoadSeq = AtomicLong(0L)
    private val sellersSeq = AtomicLong(0L)
    private val offersSeq = AtomicLong(0L)
    private val myPostsSeq = AtomicLong(0L)
    private val priceCheckSeq = AtomicLong(0L)
    private val ocrGeneration = AtomicInteger(0)
    private val shoppingMutationMutex = Mutex()
    private val shoppingStopOpInFlight = AtomicBoolean(false)

    private var feedLoadJob: Job? = null
    private var loadMoreJob: Job? = null
    private var filterRebuildJob: Job? = null
    private var accountLoadJob: Job? = null
    private var sellersJob: Job? = null
    private var offersJob: Job? = null
    private var myPostsJob: Job? = null
    private var priceCheckJob: Job? = null
    private var ocrJob: Job? = null

    init {
        viewModelScope.launch(ioDispatcher) {
            try {
                gateway.ensureIdentityStoreLoaded()
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to ensure identity store loaded")
            }
        }

        viewModelScope.launch(ioDispatcher) {
            val loaded = try {
                gateway.loadShopCatalog()
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to load shop catalog")
                AggregatorShopCatalog.EMPTY
            }
            shopCatalog = loaded
            scheduleFilterRebuild()
            refreshShoppingSuggestions()
            recomputeCurrentRoutePlan()
        }

        viewModelScope.launch {
            gateway.identitiesFlow.collect { state ->
                _uiState.update { it.copy(identitiesState = state) }
            }
        }
        viewModelScope.launch {
            gateway.likesFlow.collect { likes ->
                _uiState.update { it.copy(likedKeys = likes) }
            }
        }
        viewModelScope.launch {
            accountRegistryFlow.collect { registry ->
                val targetAccount = registry.activeAccountKey
                val changed = _uiState.value.activeAccountKey != targetAccount
                _uiState.update { prev ->
                    prev.copy(
                        activeAccountKey = targetAccount,
                        accounts = registry.accounts,
                    )
                }
                if (changed) {
                    loadAccountScopedData(targetAccount)
                }
            }
        }
        viewModelScope.launch(computeDispatcher) {
            albumStateFlow.collectLatest { snapshot ->
                latestAlbumSnapshot = snapshot
                val index = PrebuiltShopCollectionIndex.fromAlbumSnapshot(snapshot)
                collectedIndex = index
                val names = extractUnlockedNames(snapshot)
                _uiState.update { it.copy(collectedNames = names) }
                scheduleFilterRebuild()
            }
        }
        viewModelScope.launch {
            gateway.latestScanFlow.collect { scan ->
                if (scan != null && AggregatorShopScanBridge.hasPublishableItems(scan)) {
                    _uiState.update { it.copy(pendingScanResult = scan) }
                }
            }
        }
        viewModelScope.launch {
            gateway.pendingScanDraftFlow.collect { draft ->
                if (draft.names.isNotBlank()) {
                    // 仅将扫描草稿落盘并提示用户预览，绝不静默联网发布
                    val latest = gateway.latestScanFlow.value?.takeIf(AggregatorShopScanBridge::hasPublishableItems)
                    _uiState.update { prev ->
                        prev.copy(pendingScanResult = latest ?: prev.pendingScanResult)
                    }
                }
            }
        }

        loadAccountScopedData(initialAccountKey)
        if (autoLoadInitialFeed) {
            loadActiveChannelFeed(forceRefresh = false)
        }
    }

    // ---- 区服 / 分栏 / 频道切换与列表拉取 ----

    fun switchSource(nextSource: AggregatorSource) {
        val current = _uiState.value
        if (current.source == nextSource) return
        offersJob?.cancel()
        offersSeq.incrementAndGet()
        priceCheckJob?.cancel()
        priceCheckSeq.incrementAndGet()
        sellersJob?.cancel()
        sellersSeq.incrementAndGet()
        val nextChannel = if (nextSource.supportsChannel(current.activeChannel)) {
            current.activeChannel
        } else {
            nextSource.supportedChannels.firstOrNull() ?: AggregatorChannel.SHOP
        }
        val nextSection = if (current.activeSection.toChannelOrNull() != null) {
            AggregatorTopSection.fromChannel(nextChannel)
        } else {
            current.activeSection
        }
        _uiState.update { prev ->
            prev.copy(
                source = nextSource,
                activeChannel = nextChannel,
                activeSection = nextSection,
                rawItems = emptyList(),
                displayItems = emptyList(),
                shopCollectionStates = emptyMap(),
                total = 0,
                page = 1,
                hasMore = false,
                nextCursor = null,
                feedError = null,
                sellersDialog = null,
                shoppingList = prev.shoppingList.copy(
                    checkingOffers = false,
                    offersResult = null,
                    routeExpanded = false,
                    routeDayKey = currentShopDayKey(nextSource),
                    skippedStarCodes = emptySet(),
                    routePlan = null,
                    lastReceipt = null,
                    routeConflict = false,
                ),
                priceAlerts = prev.priceAlerts.copy(checking = false, lastHits = emptyList()),
            )
        }
        refreshShopQuotaForCurrentContext()
        if (nextSection.toChannelOrNull() != null) {
            loadActiveChannelFeed(forceRefresh = false)
        }
    }

    fun selectSection(section: AggregatorTopSection) {
        val current = _uiState.value
        if (current.activeSection == section) return
        val leavingShoppingList = current.activeSection == AggregatorTopSection.SHOPPING_LIST
        val channel = section.toChannelOrNull()
        if (channel != null) {
            _uiState.update { prev ->
                prev.copy(
                    activeSection = section,
                    activeChannel = channel,
                    rawItems = emptyList(),
                    displayItems = emptyList(),
                    total = 0,
                    page = 1,
                    hasMore = false,
                    nextCursor = null,
                    feedError = null,
                    shoppingList = if (leavingShoppingList) {
                        prev.shoppingList.copy(lastReceipt = null, routeConflict = false)
                    } else {
                        prev.shoppingList
                    },
                )
            }
            if (current.source.supportsChannel(channel)) {
                loadActiveChannelFeed(forceRefresh = false)
            }
        } else {
            feedLoadJob?.cancel()
            loadMoreJob?.cancel()
            _uiState.update { prev ->
                prev.copy(
                    activeSection = section,
                    loading = false,
                    loadingMore = false,
                    shoppingList = if (leavingShoppingList) {
                        prev.shoppingList.copy(lastReceipt = null, routeConflict = false)
                    } else {
                        prev.shoppingList
                    },
                )
            }
            if (section == AggregatorTopSection.SHOPPING_LIST) {
                refreshShoppingSuggestions()
                refreshShopQuotaForCurrentContext()
            }
        }
    }

    fun refreshFeed(forceRefresh: Boolean = true) {
        val current = _uiState.value
        val nowMs = clock()
        if (forceRefresh && current.cooldownRemainingSeconds(nowMs) > 0) {
            postNotice(R.string.agg_banner_cooldown_fmt, listOf(current.cooldownRemainingSeconds(nowMs)))
            return
        }
        loadActiveChannelFeed(forceRefresh = forceRefresh)
    }

    fun loadActiveChannelFeed(forceRefresh: Boolean = false) {
        val snapshot = _uiState.value
        val source = snapshot.source
        val channel = snapshot.activeChannel
        if (!source.supportsChannel(channel)) {
            feedLoadJob?.cancel()
            loadMoreJob?.cancel()
            _uiState.update { prev ->
                prev.copy(
                    loading = false,
                    loadingMore = false,
                    rawItems = emptyList(),
                    displayItems = emptyList(),
                    total = 0,
                    hasMore = false,
                    feedError = null,
                )
            }
            return
        }

        feedLoadJob?.cancel()
        loadMoreJob?.cancel()
        val seq = feedLoadSeq.incrementAndGet()
        val query = buildFeedQuery(snapshot, page = 1, cursor = null, forceRefresh = forceRefresh)
        _uiState.update { prev ->
            prev.copy(
                loading = true,
                loadingMore = false,
                feedError = null,
            )
        }
        feedLoadJob = viewModelScope.launch(ioDispatcher) {
            val result = try {
                gateway.fetchFeed(query)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: fetchFeed failed for %s/%s", source.wireId, channel.wireId)
                AggregatorFeedResult(
                    channel = channel,
                    source = source,
                    error = AggregatorError(
                        code = AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
                        message = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
                    ),
                )
            }
            if (seq != feedLoadSeq.get()) return@launch
            filterRebuildJob?.cancel()
            filterRebuildSeq.incrementAndGet()
            val nowMs = clock()
            val enriched = if (channel == AggregatorChannel.SHOP) {
                result.items.map { shopCatalog.enrichListing(it) }
            } else {
                result.items
            }
            val nextReset = channel.nextResetAtMs(nowMs = nowMs, source = source)
            val currentAfter = _uiState.value
            val derived = computeDerivedDisplay(
                channel = channel,
                rawItems = enriched,
                searchQuery = currentAfter.searchQuery,
                shopFilters = currentAfter.shopFilters,
                shopUncollectedOnly = currentAfter.shopUncollectedOnly,
                collectionIndex = collectedIndex,
                selectedCropFilter = currentAfter.selectedCropFilter,
                vegetableSort = currentAfter.vegetableSort,
                selectedFlowerFilter = currentAfter.selectedFlowerFilter,
                tradeOpenOnly = currentAfter.tradeOpenOnly,
            )
            if (seq != feedLoadSeq.get()) return@launch
            _uiState.update { latest ->
                if (latest.source != source || latest.activeChannel != channel) {
                    latest
                } else {
                    latest.copy(
                        loading = false,
                        loadingMore = false,
                        rawItems = enriched,
                        displayItems = derived.items,
                        shopFacets = if (channel == AggregatorChannel.SHOP) derived.facets else latest.shopFacets,
                        shopCollectionStates = if (channel == AggregatorChannel.SHOP) {
                            derived.collectionStates
                        } else {
                            latest.shopCollectionStates
                        },
                        total = result.total,
                        page = result.page,
                        hasMore = result.hasMore,
                        nextCursor = result.nextCursor,
                        syncSource = result.syncSource,
                        fromCache = result.fromCache,
                        stale = result.stale,
                        degradedReason = result.degradedReason,
                        fetchedAtMs = result.fetchedAtMs,
                        cooldownUntilMs = result.cooldownUntilMs,
                        nextResetAtMs = nextReset,
                        feedError = result.error,
                    )
                }
            }
            if (channel == AggregatorChannel.VEGETABLE_PRICE && enriched.isNotEmpty()) {
                maybeEvaluateAlertsAfterVegetableFeed(
                    listings = enriched,
                    source = source,
                    nowMs = nowMs,
                )
            }
        }
    }

    fun loadMoreFeedPage() {
        val snapshot = _uiState.value
        if (snapshot.loading || snapshot.loadingMore || !snapshot.hasMore) return
        val source = snapshot.source
        val channel = snapshot.activeChannel
        if (!source.supportsChannel(channel)) return

        val baseSeq = feedLoadSeq.get()
        loadMoreJob?.cancel()
        val nextPage = snapshot.page + 1
        val query = buildFeedQuery(
            state = snapshot,
            page = nextPage,
            cursor = snapshot.nextCursor,
            forceRefresh = false,
        )
        _uiState.update { it.copy(loadingMore = true) }
        loadMoreJob = viewModelScope.launch(ioDispatcher) {
            val result = try {
                gateway.fetchFeed(query)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: loadMore failed for %s page=%d", channel.wireId, nextPage)
                AggregatorFeedResult(
                    channel = channel,
                    source = source,
                    page = nextPage,
                    error = AggregatorError(
                        code = AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
                        message = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
                    ),
                )
            }
            if (baseSeq != feedLoadSeq.get()) return@launch
            if (result.error != null) {
                _uiState.update { latest ->
                    latest.copy(loadingMore = false, feedError = result.error)
                }
                return@launch
            }
            filterRebuildJob?.cancel()
            filterRebuildSeq.incrementAndGet()
            val incoming = if (channel == AggregatorChannel.SHOP) {
                result.items.map { shopCatalog.enrichListing(it) }
            } else {
                result.items
            }
            val currentAfter = _uiState.value
            val merged = mergeUniqueListings(currentAfter.rawItems, incoming)
            val derived = computeDerivedDisplay(
                channel = channel,
                rawItems = merged,
                searchQuery = currentAfter.searchQuery,
                shopFilters = currentAfter.shopFilters,
                shopUncollectedOnly = currentAfter.shopUncollectedOnly,
                collectionIndex = collectedIndex,
                selectedCropFilter = currentAfter.selectedCropFilter,
                vegetableSort = currentAfter.vegetableSort,
                selectedFlowerFilter = currentAfter.selectedFlowerFilter,
                tradeOpenOnly = currentAfter.tradeOpenOnly,
            )
            if (baseSeq != feedLoadSeq.get()) return@launch
            _uiState.update { latest ->
                if (latest.source != source || latest.activeChannel != channel) {
                    latest
                } else {
                    latest.copy(
                        loadingMore = false,
                        rawItems = merged,
                        displayItems = derived.items,
                        shopFacets = if (channel == AggregatorChannel.SHOP) derived.facets else latest.shopFacets,
                        shopCollectionStates = if (channel == AggregatorChannel.SHOP) {
                            derived.collectionStates
                        } else {
                            latest.shopCollectionStates
                        },
                        total = maxOf(result.total, merged.size),
                        page = result.page,
                        hasMore = result.hasMore,
                        nextCursor = result.nextCursor,
                        feedError = null,
                    )
                }
            }
        }
    }

    // ---- 频道内检索与筛选 ----

    fun updateSearchQuery(query: String) {
        _uiState.update { it.copy(searchQuery = query) }
        scheduleFilterRebuild()
    }

    fun submitServerSearch() {
        loadActiveChannelFeed(forceRefresh = false)
    }

    fun toggleShopFilterTag(group: ShopFilterGroup, value: String) {
        _uiState.update { prev ->
            prev.copy(shopFilters = prev.shopFilters.toggle(group, value, prev.rawItems))
        }
        scheduleFilterRebuild()
    }

    fun clearShopFilterGroup(group: ShopFilterGroup) {
        _uiState.update { prev ->
            prev.copy(shopFilters = prev.shopFilters.clearGroup(group, prev.rawItems))
        }
        scheduleFilterRebuild()
    }

    fun toggleShopFilterDrawer() {
        _uiState.update { it.copy(shopFilterDrawerExpanded = !it.shopFilterDrawerExpanded) }
    }

    fun toggleShopUncollectedOnly() {
        _uiState.update { it.copy(shopUncollectedOnly = !it.shopUncollectedOnly) }
        scheduleFilterRebuild()
    }

    fun selectCropFilter(crop: String) {
        _uiState.update { prev ->
            val next = if (prev.selectedCropFilter == crop) "" else crop
            prev.copy(selectedCropFilter = next)
        }
        scheduleFilterRebuild()
    }

    fun selectVegetableSort(sortMode: VegetableSortMode) {
        if (_uiState.value.vegetableSort == sortMode) return
        _uiState.update { it.copy(vegetableSort = sortMode) }
        scheduleFilterRebuild()
    }

    fun selectFlowerFilter(flower: String) {
        _uiState.update { prev ->
            val next = if (prev.selectedFlowerFilter == flower) "" else flower
            prev.copy(selectedFlowerFilter = next)
        }
        scheduleFilterRebuild()
    }

    fun toggleTradeOpenOnly() {
        _uiState.update { it.copy(tradeOpenOnly = !it.tradeOpenOnly) }
        scheduleFilterRebuild()
    }

    fun resetChannelFilters() {
        _uiState.update { prev ->
            prev.copy(
                searchQuery = "",
                shopFilters = AggregatorShopFilters(),
                shopUncollectedOnly = false,
                selectedCropFilter = "",
                selectedFlowerFilter = "",
                tradeOpenOnly = false,
            )
        }
        scheduleFilterRebuild()
    }

    /** 组合期 O(1) 三态图鉴收集状态查询（优先命中后台预计算表，未命中时复用预构建索引直查）。 */
    fun shopItemCollectionState(itemName: String): ShopCollectionBadgeState =
        _uiState.value.shopCollectionStates[itemName]
            ?: shopCatalog.collectionState(itemName = itemName, index = collectedIndex)

    fun isShopItemCollected(itemName: String): Boolean =
        shopItemCollectionState(itemName) == ShopCollectionBadgeState.COLLECTED

    private fun scheduleFilterRebuild() {
        filterRebuildJob?.cancel()
        val seq = filterRebuildSeq.incrementAndGet()
        filterRebuildJob = viewModelScope.launch(computeDispatcher) {
            if (seq != filterRebuildSeq.get()) return@launch
            val snapshot = _uiState.value
            val derived = computeDerivedDisplay(
                channel = snapshot.activeChannel,
                rawItems = snapshot.rawItems,
                searchQuery = snapshot.searchQuery,
                shopFilters = snapshot.shopFilters,
                shopUncollectedOnly = snapshot.shopUncollectedOnly,
                collectionIndex = collectedIndex,
                selectedCropFilter = snapshot.selectedCropFilter,
                vegetableSort = snapshot.vegetableSort,
                selectedFlowerFilter = snapshot.selectedFlowerFilter,
                tradeOpenOnly = snapshot.tradeOpenOnly,
            )
            if (seq != filterRebuildSeq.get()) return@launch
            _uiState.update { latest ->
                if (latest.activeChannel != snapshot.activeChannel || latest.rawItems !== snapshot.rawItems) {
                    latest
                } else {
                    latest.copy(
                        displayItems = derived.items,
                        shopFacets = if (snapshot.activeChannel == AggregatorChannel.SHOP) {
                            derived.facets
                        } else {
                            latest.shopFacets
                        },
                        shopCollectionStates = if (snapshot.activeChannel == AggregatorChannel.SHOP) {
                            derived.collectionStates
                        } else {
                            latest.shopCollectionStates
                        },
                    )
                }
            }
        }
    }

    // ---- 卖家展开弹窗 ----

    fun openShopSellers(item: AggregatorListingItem) {
        val name = item.itemName.ifBlank { item.title }.trim()
        if (name.isEmpty()) return
        sellersJob?.cancel()
        val seq = sellersSeq.incrementAndGet()
        val source = _uiState.value.source
        _uiState.update { prev ->
            prev.copy(
                sellersDialog = AggregatorShopSellersState(
                    itemName = name,
                    sellers = item.sellerPreviews,
                    total = item.effectiveSellerCount,
                    nextOffset = 0,
                    loading = true,
                    error = null,
                ),
            )
        }
        sellersJob = viewModelScope.launch(ioDispatcher) {
            val res = try {
                gateway.fetchShopSellers(
                    itemName = name,
                    offset = 0,
                    limit = 20,
                    source = source,
                    forceRefresh = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: fetchShopSellers failed")
                ShopSellerPageResult(
                    itemName = name,
                    error = AggregatorError(
                        code = AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
                        message = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
                    ),
                )
            }
            if (seq != sellersSeq.get()) return@launch
            _uiState.update { latest ->
                val cur = latest.sellersDialog ?: return@update latest
                if (cur.itemName != name) return@update latest
                val merged = if (res.error == null) {
                    mergeUniqueListings(res.sellers, cur.sellers)
                } else {
                    cur.sellers
                }
                latest.copy(
                    sellersDialog = cur.copy(
                        sellers = merged,
                        total = maxOf(res.total, merged.size),
                        nextOffset = res.nextOffset,
                        loading = false,
                        error = res.error,
                    ),
                )
            }
        }
    }

    fun loadMoreShopSellers() {
        val dialog = _uiState.value.sellersDialog ?: return
        val nextOffset = dialog.nextOffset ?: return
        if (dialog.loading) return
        val name = dialog.itemName
        val source = _uiState.value.source
        sellersJob?.cancel()
        val seq = sellersSeq.incrementAndGet()
        _uiState.update { latest ->
            latest.copy(sellersDialog = latest.sellersDialog?.copy(loading = true, error = null))
        }
        sellersJob = viewModelScope.launch(ioDispatcher) {
            val res = try {
                gateway.fetchShopSellers(
                    itemName = name,
                    offset = nextOffset,
                    limit = 20,
                    source = source,
                    forceRefresh = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                ShopSellerPageResult(
                    itemName = name,
                    offset = nextOffset,
                    error = AggregatorError(
                        code = AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
                        message = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
                    ),
                )
            }
            if (seq != sellersSeq.get()) return@launch
            _uiState.update { latest ->
                val cur = latest.sellersDialog ?: return@update latest
                if (cur.itemName != name) return@update latest
                val merged = mergeUniqueListings(cur.sellers, res.sellers)
                latest.copy(
                    sellersDialog = cur.copy(
                        sellers = merged,
                        total = maxOf(res.total, merged.size),
                        nextOffset = res.nextOffset,
                        loading = false,
                        error = res.error,
                    ),
                )
            }
        }
    }

    fun dismissShopSellers() {
        sellersJob?.cancel()
        sellersSeq.incrementAndGet()
        _uiState.update { it.copy(sellersDialog = null) }
    }

    // ---- 点赞 / 标记售罄 ----

    fun toggleLike(item: AggregatorListingItem) {
        val current = _uiState.value
        if (!current.source.isWritable || !item.channel.supportsLike) return
        val actionKey = "like:${item.channel.wireId}:${item.id}"
        if (actionKey in current.busyActionKeys) return
        val wasLiked = item.likeKey in current.likedKeys
        _uiState.update { it.copy(busyActionKeys = it.busyActionKeys + actionKey) }
        viewModelScope.launch(ioDispatcher) {
            try {
                val token = gateway.getOrCreateClientToken()
                val res = gateway.likeItem(item.channel, item.id, token)
                if (res.ok) {
                    val nowLiked = !wasLiked
                    gateway.setLiked(item.channel, item.id, nowLiked)
                    val delta = if (nowLiked) 1 else -1
                    _uiState.update { latest ->
                        latest.copy(
                            rawItems = patchItemLikes(latest.rawItems, item.channel, item.id, delta),
                            displayItems = patchItemLikes(latest.displayItems, item.channel, item.id, delta),
                            sellersDialog = latest.sellersDialog?.let { dlg ->
                                dlg.copy(sellers = patchItemLikes(dlg.sellers, item.channel, item.id, delta))
                            },
                            likedKeys = if (nowLiked) {
                                latest.likedKeys + item.likeKey
                            } else {
                                latest.likedKeys - item.likeKey
                            },
                        )
                    }
                    postNotice(if (nowLiked) R.string.agg_liked_toast else R.string.agg_unliked_toast)
                } else {
                    postErrorNotice(res.error)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: likeItem failed")
                postNotice(R.string.agg_error_network)
            } finally {
                _uiState.update { it.copy(busyActionKeys = it.busyActionKeys - actionKey) }
            }
        }
    }

    fun markConsignmentSoldOut(item: AggregatorListingItem) {
        val current = _uiState.value
        if (!current.source.isWritable || item.channel != AggregatorChannel.CONSIGNMENT) return
        val actionKey = "sold_out:${item.id}"
        if (actionKey in current.busyActionKeys) return
        _uiState.update { it.copy(busyActionKeys = it.busyActionKeys + actionKey) }
        viewModelScope.launch(ioDispatcher) {
            try {
                val token = gateway.getOrCreateClientToken()
                val res = gateway.markConsignmentSoldOut(item.id, token)
                if (res.ok) {
                    _uiState.update { latest ->
                        latest.copy(
                            rawItems = latest.rawItems.map { row ->
                                if (row.id == item.id) row.copy(status = "sold_out") else row
                            },
                        )
                    }
                    scheduleFilterRebuild()
                    postNotice(R.string.agg_consignment_sold_out_done)
                } else {
                    postErrorNotice(res.error)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: markConsignmentSoldOut failed")
                postNotice(R.string.agg_error_network)
            } finally {
                _uiState.update { it.copy(busyActionKeys = it.busyActionKeys - actionKey) }
            }
        }
    }

    // ---- 账号切换与账号隔离存储 ----

    fun selectAccount(accountKey: String) {
        if (accountKey.isBlank() || accountKey == _uiState.value.activeAccountKey) return
        _uiState.update { prev ->
            prev.copy(
                activeAccountKey = accountKey,
                shoppingList = AggregatorShoppingListUiState(accountKey = accountKey),
                priceAlerts = AggregatorPriceAlertsUiState(accountKey = accountKey),
            )
        }
        loadAccountScopedData(accountKey)
    }

    private fun loadAccountScopedData(accountKey: String) {
        accountLoadJob?.cancel()
        offersJob?.cancel()
        offersSeq.incrementAndGet()
        priceCheckJob?.cancel()
        priceCheckSeq.incrementAndGet()
        val seq = accountLoadSeq.incrementAndGet()
        val sourceAtStart = _uiState.value.source
        val dayKey = currentShopDayKey(sourceAtStart)
        accountLoadJob = viewModelScope.launch(ioDispatcher) {
            val shopping = try {
                gateway.loadShoppingList(accountKey)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to load shopping list for account")
                AccountShoppingListState()
            }
            val quota = try {
                gateway.loadShopPurchaseQuota(accountKey, dayKey)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to load shop purchase quota")
                ShopPurchaseQuotaSnapshot(accountKey, dayKey, DAILY_VISIT_PURCHASES, 0L)
            }
            val alerts = try {
                gateway.loadPriceAlerts(accountKey)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to load price alerts for account")
                AccountPriceAlertState(enabled = false)
            }
            if (seq != accountLoadSeq.get()) return@launch
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    latest.copy(
                        shoppingList = latest.shoppingList.copy(
                            accountKey = accountKey,
                            state = shopping,
                            checkingOffers = false,
                            offersResult = null,
                            routeExpanded = false,
                            routeDayKey = dayKey,
                            quotaLeft = quota.left,
                            quotaSnapshot = quota,
                            skippedStarCodes = emptySet(),
                            routePlan = null,
                            lastReceipt = null,
                            routeConflict = false,
                        ),
                        priceAlerts = latest.priceAlerts.copy(
                            accountKey = accountKey,
                            state = alerts,
                            checking = false,
                            lastHits = emptyList(),
                        ),
                    )
                }
            }
        }
    }

    // ---- 购物清单、今日在售卖家反查与选店路线规划（PR #1933） ----

    private fun currentShopDayKey(source: AggregatorSource = _uiState.value.source): String =
        AggregatorClock.windowKey(AggregatorEndpoint.SHOP_ITEMS, clock(), source)

    private fun buildRoutePlan(
        items: List<ShoppingListItem>,
        offers: ShopOffersTodayResult?,
        skipped: Set<String>,
        quotaLeft: Int,
        dayKey: String,
    ): ShoppingPlanResult? {
        if (offers == null || offers.dayKey != dayKey) return null
        val wants = ShoppingStopsPlanner.shoppingWants(items)
        if (wants.isEmpty()) return null
        val search = ShoppingStopsPlanner.shoppingOffersFromResult(wants, offers)
        return ShoppingStopsPlanner.shoppingPlan(
            wants = wants,
            search = search,
            skipped = skipped,
            left = quotaLeft,
            catalog = shopCatalog,
        )
    }

    private fun recomputeCurrentRoutePlan() {
        _uiState.update { latest ->
            val dayKey = currentShopDayKey(latest.source)
            val sl = latest.shoppingList
            val plan = buildRoutePlan(sl.state.items, sl.offersResult, sl.skippedStarCodes, sl.quotaLeft, dayKey)
            latest.copy(shoppingList = sl.copy(routeDayKey = dayKey, routePlan = plan))
        }
    }

    private fun refreshShopQuotaForCurrentContext() {
        val snapshot = _uiState.value
        val accountKey = snapshot.activeAccountKey
        val source = snapshot.source
        val dayKey = currentShopDayKey(source)
        viewModelScope.launch(ioDispatcher) {
            val quota = try {
                gateway.loadShopPurchaseQuota(accountKey, dayKey)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: failed to refresh shop purchase quota")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey || latest.source != source) {
                    latest
                } else {
                    val sl = latest.shoppingList
                    val plan = buildRoutePlan(sl.state.items, sl.offersResult, sl.skippedStarCodes, quota.left, dayKey)
                    latest.copy(
                        shoppingList = sl.copy(
                            routeDayKey = dayKey,
                            quotaLeft = quota.left,
                            quotaSnapshot = quota,
                            routePlan = plan,
                        ),
                    )
                }
            }
        }
    }

    fun itemUsesVisitAllowance(item: ShoppingListItem): Boolean =
        shopCatalog.usesVisitAllowance(item.itemName, item.catalogCategory)

    fun toggleShoppingRoute() {
        val current = _uiState.value
        val dayKey = currentShopDayKey(current.source)
        val sl = current.shoppingList
        if (sl.checkingOffers) return
        if (sl.offersResult != null && sl.offersResult.dayKey == dayKey) {
            _uiState.update { latest ->
                latest.copy(
                    shoppingList = latest.shoppingList.copy(routeExpanded = !latest.shoppingList.routeExpanded),
                )
            }
        } else {
            checkShoppingOffersToday()
        }
    }

    fun setShopPurchaseQuotaLeft(remaining: Int) {
        val current = _uiState.value
        val accountKey = current.activeAccountKey
        val source = current.source
        val clamped = remaining.coerceIn(0, DAILY_VISIT_PURCHASES)
        viewModelScope.launch(ioDispatcher) {
            shoppingMutationMutex.withLock {
                val latestBefore = _uiState.value
                if (latestBefore.activeAccountKey != accountKey || latestBefore.source != source) {
                    return@withLock
                }
                val dayKey = currentShopDayKey(source)
                val updated = try {
                    gateway.setShopPurchaseQuota(accountKey, dayKey, clamped)
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "AggregatorViewModel: setShopPurchaseQuotaLeft failed")
                    return@withLock
                }
                _uiState.update { latest ->
                    if (latest.activeAccountKey != accountKey || latest.source != source) {
                        latest
                    } else {
                        val sl = latest.shoppingList
                        val plan = buildRoutePlan(sl.state.items, sl.offersResult, sl.skippedStarCodes, updated.left, dayKey)
                        latest.copy(
                            shoppingList = sl.copy(
                                routeDayKey = dayKey,
                                quotaLeft = updated.left,
                                quotaSnapshot = updated,
                                routePlan = plan,
                                lastReceipt = null,
                                routeConflict = false,
                            ),
                        )
                    }
                }
            }
        }
    }

    fun skipShoppingStop(starCode: String) {
        val clean = starCode.trim()
        if (clean.isEmpty()) return
        _uiState.update { latest ->
            val dayKey = currentShopDayKey(latest.source)
            val sl = latest.shoppingList
            val nextSkipped = sl.skippedStarCodes + clean
            val plan = buildRoutePlan(sl.state.items, sl.offersResult, nextSkipped, sl.quotaLeft, dayKey)
            latest.copy(
                shoppingList = sl.copy(
                    routeDayKey = dayKey,
                    skippedStarCodes = nextSkipped,
                    routePlan = plan,
                    routeConflict = false,
                ),
            )
        }
    }

    fun restoreSkippedShoppingStops() {
        _uiState.update { latest ->
            val dayKey = currentShopDayKey(latest.source)
            val sl = latest.shoppingList
            val plan = buildRoutePlan(sl.state.items, sl.offersResult, emptySet(), sl.quotaLeft, dayKey)
            latest.copy(
                shoppingList = sl.copy(
                    routeDayKey = dayKey,
                    skippedStarCodes = emptySet(),
                    routePlan = plan,
                    routeConflict = false,
                ),
            )
        }
    }

    fun buyShoppingStop(stop: ShopStop) {
        val snapshot = _uiState.value
        val accountKey = snapshot.activeAccountKey
        val source = snapshot.source
        val dayKey = currentShopDayKey(source)
        val before = snapshot.shoppingList.state.items
        val capturedQuota = snapshot.shoppingList.quotaSnapshot
        if (!shoppingStopOpInFlight.compareAndSet(false, true)) return
        viewModelScope.launch(ioDispatcher) {
            try {
                shoppingMutationMutex.withLock {
                    val latestSnap = _uiState.value
                    val currentDay = currentShopDayKey(latestSnap.source)
                    val currentQuota = try {
                        gateway.loadShopPurchaseQuota(latestSnap.activeAccountKey, currentDay)
                    } catch (e: CancellationException) {
                        throw e
                    } catch (e: Exception) {
                        Timber.w(e, "AggregatorViewModel: loadShopPurchaseQuota failed before buy")
                        null
                    }
                    val quotaBefore = capturedQuota
                        ?: if (latestSnap.activeAccountKey == accountKey && currentDay == dayKey) {
                            currentQuota
                        } else {
                            runCatching { gateway.loadShopPurchaseQuota(accountKey, dayKey) }.getOrNull()
                        }
                    val receipt = if (quotaBefore != null && currentQuota != null) {
                        ShoppingStopsPlanner.buyShoppingStop(
                            accountKey = accountKey,
                            source = source,
                            dayKey = dayKey,
                            currentAccountKey = latestSnap.activeAccountKey,
                            currentSource = latestSnap.source,
                            currentDayKey = currentDay,
                            quotaBefore = quotaBefore,
                            currentQuota = currentQuota,
                            before = before,
                            stop = stop,
                            catalog = shopCatalog,
                            replaceBatch = { expected, next ->
                                gateway.replaceShoppingBatch(accountKey, expected, next)
                            },
                            deductQuota = { amount ->
                                gateway.deductShopPurchaseQuota(accountKey, dayKey, amount)
                            },
                        )
                    } else {
                        null
                    }
                    if (receipt != null) {
                        _uiState.update { latest ->
                            if (latest.activeAccountKey != accountKey || latest.source != source) {
                                latest
                            } else {
                                val nextState = AccountShoppingListState(
                                    items = receipt.after,
                                    updatedAtMs = clock(),
                                )
                                val sl = latest.shoppingList
                                val plan = buildRoutePlan(
                                    items = receipt.after,
                                    offers = sl.offersResult,
                                    skipped = sl.skippedStarCodes,
                                    quotaLeft = receipt.quotaAfter.left,
                                    dayKey = currentShopDayKey(latest.source),
                                )
                                latest.copy(
                                    shoppingList = sl.copy(
                                        state = nextState,
                                        quotaLeft = receipt.quotaAfter.left,
                                        quotaSnapshot = receipt.quotaAfter,
                                        routePlan = plan,
                                        lastReceipt = receipt,
                                        routeConflict = false,
                                    ),
                                )
                            }
                        }
                    } else {
                        val afterFailSnap = _uiState.value
                        if (afterFailSnap.activeAccountKey != accountKey || afterFailSnap.source != source) {
                            return@withLock
                        }
                        val refreshedList = runCatching { gateway.loadShoppingList(accountKey) }.getOrNull()
                        val refreshedQuota = runCatching { gateway.loadShopPurchaseQuota(accountKey, currentDay) }.getOrNull()
                        _uiState.update { latest ->
                            if (latest.activeAccountKey != accountKey || latest.source != source) {
                                latest
                            } else {
                                val sl = latest.shoppingList
                                val itemsNow = refreshedList?.items ?: sl.state.items
                                val quotaNow = refreshedQuota?.left ?: sl.quotaLeft
                                val plan = buildRoutePlan(
                                    items = itemsNow,
                                    offers = sl.offersResult,
                                    skipped = sl.skippedStarCodes,
                                    quotaLeft = quotaNow,
                                    dayKey = currentDay,
                                )
                                latest.copy(
                                    shoppingList = sl.copy(
                                        state = refreshedList ?: sl.state,
                                        quotaLeft = quotaNow,
                                        quotaSnapshot = refreshedQuota ?: sl.quotaSnapshot,
                                        routePlan = plan,
                                        lastReceipt = null,
                                        routeConflict = true,
                                    ),
                                )
                            }
                        }
                    }
                }
            } finally {
                shoppingStopOpInFlight.set(false)
            }
        }
    }

    fun undoLastShoppingStop() {
        val snapshot = _uiState.value
        val receipt = snapshot.shoppingList.lastReceipt ?: return
        val currentAccount = snapshot.activeAccountKey
        val currentSource = snapshot.source
        if (!shoppingStopOpInFlight.compareAndSet(false, true)) return
        viewModelScope.launch(ioDispatcher) {
            try {
                shoppingMutationMutex.withLock {
                    val latestSnap = _uiState.value
                    val latestDay = currentShopDayKey(latestSnap.source)
                    if (latestSnap.activeAccountKey != receipt.accountKey || latestSnap.source != receipt.source) {
                        return@withLock
                    }
                    val currentQuota = try {
                        gateway.loadShopPurchaseQuota(latestSnap.activeAccountKey, latestDay)
                    } catch (e: CancellationException) {
                        throw e
                    } catch (e: Exception) {
                        Timber.w(e, "AggregatorViewModel: loadShopPurchaseQuota failed before undo")
                        null
                    }
                    val afterLoadSnap = _uiState.value
                    val afterLoadDay = currentShopDayKey(afterLoadSnap.source)
                    val undone = currentQuota != null && ShoppingStopsPlanner.undoShoppingStop(
                        currentAccountKey = afterLoadSnap.activeAccountKey,
                        currentSource = afterLoadSnap.source,
                        currentDayKey = afterLoadDay,
                        receipt = receipt,
                        currentQuota = currentQuota,
                        replaceBatch = { expected, next ->
                            gateway.replaceShoppingBatch(receipt.accountKey, expected, next)
                        },
                        restoreQuota = { expected, addBack ->
                            gateway.restoreShopPurchaseQuota(expected, addBack)
                        },
                    )
                    if (undone) {
                        // 还原后重新读取最新额度快照（修订号已单调递增），避免后续再次「买好了」误判冲突
                        val refreshedQuota = runCatching {
                            gateway.loadShopPurchaseQuota(receipt.accountKey, afterLoadDay)
                        }.getOrNull()
                        _uiState.update { latest ->
                            if (latest.activeAccountKey != receipt.accountKey || latest.source != receipt.source) {
                                latest
                            } else {
                                val restoredState = AccountShoppingListState(
                                    items = receipt.before,
                                    updatedAtMs = clock(),
                                )
                                val sl = latest.shoppingList
                                val quotaNow = refreshedQuota?.left ?: receipt.quotaBefore.left
                                val plan = buildRoutePlan(
                                    items = receipt.before,
                                    offers = sl.offersResult,
                                    skipped = sl.skippedStarCodes,
                                    quotaLeft = quotaNow,
                                    dayKey = afterLoadDay,
                                )
                                latest.copy(
                                    shoppingList = sl.copy(
                                        state = restoredState,
                                        quotaLeft = quotaNow,
                                        quotaSnapshot = refreshedQuota ?: sl.quotaSnapshot,
                                        routePlan = plan,
                                        lastReceipt = null,
                                        routeConflict = false,
                                    ),
                                )
                            }
                        }
                    } else {
                        val refreshedQuota = if (afterLoadSnap.activeAccountKey == currentAccount &&
                            afterLoadSnap.source == currentSource
                        ) {
                            runCatching {
                                gateway.loadShopPurchaseQuota(afterLoadSnap.activeAccountKey, afterLoadDay)
                            }.getOrNull()
                        } else {
                            null
                        }
                        _uiState.update { latest ->
                            if (latest.activeAccountKey != afterLoadSnap.activeAccountKey ||
                                latest.source != afterLoadSnap.source ||
                                latest.activeAccountKey != receipt.accountKey ||
                                latest.source != receipt.source
                            ) {
                                latest
                            } else {
                                latest.copy(
                                    shoppingList = latest.shoppingList.copy(
                                        quotaLeft = refreshedQuota?.left ?: latest.shoppingList.quotaLeft,
                                        quotaSnapshot = refreshedQuota ?: latest.shoppingList.quotaSnapshot,
                                        lastReceipt = null,
                                        routeConflict = true,
                                    ),
                                )
                            }
                        }
                    }
                }
            } finally {
                shoppingStopOpInFlight.set(false)
            }
        }
    }

    fun updateShoppingAddQuery(query: String) {
        _uiState.update { prev ->
            prev.copy(shoppingList = prev.shoppingList.copy(addQuery = query))
        }
        refreshShoppingSuggestions()
    }

    private fun refreshShoppingSuggestions() {
        val query = _uiState.value.shoppingList.addQuery.trim()
        val catalog = shopCatalog
        if (query.isEmpty() || catalog.allItems.isEmpty()) {
            _uiState.update { prev ->
                prev.copy(shoppingList = prev.shoppingList.copy(suggestions = emptyList()))
            }
            return
        }
        viewModelScope.launch(computeDispatcher) {
            val matched = catalog.allItems
                .asSequence()
                .filter { PinyinSearch.matches(it.name, query) }
                .take(8)
                .toList()
            _uiState.update { latest ->
                if (latest.shoppingList.addQuery.trim() != query) {
                    latest
                } else {
                    latest.copy(shoppingList = latest.shoppingList.copy(suggestions = matched))
                }
            }
        }
    }

    fun addItemToShoppingList(
        itemName: String,
        delta: Int = 1,
        catalogCategory: String = "",
        catalogQuality: String = "",
        showToast: Boolean = true,
    ) {
        val cleanName = itemName.trim()
        if (cleanName.isEmpty()) return
        val accountKey = _uiState.value.activeAccountKey
        val meta = shopCatalog.lookup(cleanName)
        val resolvedCat = catalogCategory.ifBlank { meta?.category.orEmpty() }
        val resolvedQuality = catalogQuality.ifBlank { meta?.quality.orEmpty() }
        viewModelScope.launch(ioDispatcher) {
            val next = try {
                gateway.addOrIncrementShoppingItem(
                    accountKey = accountKey,
                    itemName = cleanName,
                    delta = delta,
                    catalogCategory = resolvedCat,
                    catalogQuality = resolvedQuality,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: addItemToShoppingList failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    val sl = latest.shoppingList
                    val dayKey = currentShopDayKey(latest.source)
                    val plan = buildRoutePlan(next.items, sl.offersResult, sl.skippedStarCodes, sl.quotaLeft, dayKey)
                    latest.copy(
                        shoppingList = sl.copy(
                            accountKey = accountKey,
                            state = next,
                            routeDayKey = dayKey,
                            routePlan = plan,
                            lastReceipt = null,
                            routeConflict = false,
                            addQuery = if (sl.addQuery.trim() == cleanName) "" else sl.addQuery,
                            suggestions = if (sl.addQuery.trim() == cleanName) emptyList() else sl.suggestions,
                        ),
                    )
                }
            }
            if (showToast) {
                postNotice(R.string.agg_shop_added_to_list_fmt, listOf(cleanName))
            }
        }
    }

    fun setShoppingItemQuantity(
        itemName: String,
        quantity: Int,
        catalogCategory: String = "",
        catalogQuality: String = "",
    ) {
        val cleanName = itemName.trim()
        if (cleanName.isEmpty()) return
        val accountKey = _uiState.value.activeAccountKey
        viewModelScope.launch(ioDispatcher) {
            val next = try {
                if (quantity <= 0) {
                    gateway.removeShoppingItem(accountKey, cleanName)
                } else {
                    gateway.setShoppingItemQuantity(
                        accountKey = accountKey,
                        itemName = cleanName,
                        quantity = quantity,
                        catalogCategory = catalogCategory,
                        catalogQuality = catalogQuality,
                    )
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: setShoppingItemQuantity failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    val sl = latest.shoppingList
                    val dayKey = currentShopDayKey(latest.source)
                    val plan = buildRoutePlan(next.items, sl.offersResult, sl.skippedStarCodes, sl.quotaLeft, dayKey)
                    latest.copy(
                        shoppingList = sl.copy(
                            accountKey = accountKey,
                            state = next,
                            routeDayKey = dayKey,
                            routePlan = plan,
                            lastReceipt = null,
                            routeConflict = false,
                        ),
                    )
                }
            }
        }
    }

    fun clearShoppingList() {
        val accountKey = _uiState.value.activeAccountKey
        offersJob?.cancel()
        offersSeq.incrementAndGet()
        viewModelScope.launch(ioDispatcher) {
            try {
                gateway.clearShoppingList(accountKey)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: clearShoppingList failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    latest.copy(
                        shoppingList = latest.shoppingList.copy(
                            accountKey = accountKey,
                            state = AccountShoppingListState(),
                            checkingOffers = false,
                            offersResult = null,
                            routeExpanded = false,
                            skippedStarCodes = emptySet(),
                            routePlan = null,
                            lastReceipt = null,
                            routeConflict = false,
                        ),
                    )
                }
            }
        }
    }

    fun checkShoppingOffersToday() {
        val current = _uiState.value
        val accountKey = current.activeAccountKey
        val source = current.source
        val dayKey = currentShopDayKey(source)

        offersJob?.cancel()
        val seq = offersSeq.incrementAndGet()
        offersJob = viewModelScope.launch(ioDispatcher) {
            if (seq != offersSeq.get() ||
                _uiState.value.activeAccountKey != accountKey ||
                _uiState.value.source != source
            ) {
                return@launch
            }
            val currentItems = _uiState.value.shoppingList.state.items
                .ifEmpty {
                    try {
                        gateway.loadShoppingList(accountKey).items
                    } catch (e: CancellationException) {
                        throw e
                    } catch (e: Exception) {
                        Timber.w(e, "AggregatorViewModel: loadShoppingList fallback failed")
                        emptyList()
                    }
                }
            val wants = ShoppingStopsPlanner.shoppingWants(currentItems)
            val queryNames = ShoppingStopsPlanner.shoppingQuery(wants)
            if (queryNames.isEmpty() || seq != offersSeq.get()) return@launch
            _uiState.update { prev ->
                if (prev.activeAccountKey != accountKey || prev.source != source) {
                    prev
                } else {
                    prev.copy(
                        shoppingList = prev.shoppingList.copy(
                            checkingOffers = true,
                            progressDone = 0,
                            progressTotal = queryNames.size,
                            routeExpanded = true,
                            routeDayKey = dayKey,
                            skippedStarCodes = emptySet(),
                            offersResult = null,
                            routePlan = null,
                            routeConflict = false,
                        ),
                    )
                }
            }
            val result = try {
                gateway.offersTodayForShopping(
                    namesById = queryNames,
                    source = source,
                    onProgress = { done, total ->
                        if (seq == offersSeq.get()) {
                            _uiState.update { latest ->
                                if (latest.activeAccountKey != accountKey || latest.source != source) {
                                    latest
                                } else {
                                    latest.copy(
                                        shoppingList = latest.shoppingList.copy(
                                            progressDone = done,
                                            progressTotal = total,
                                        ),
                                    )
                                }
                            }
                        }
                    },
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: offersToday failed")
                null
            }
            if (seq != offersSeq.get()) return@launch
            val sameDay = currentShopDayKey(source) == dayKey
            var applied = false
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey || latest.source != source || !sameDay) {
                    applied = false
                    latest.copy(shoppingList = latest.shoppingList.copy(checkingOffers = false))
                } else {
                    applied = true
                    val sl = latest.shoppingList
                    val effectiveOffers = result ?: sl.offersResult
                    val plan = buildRoutePlan(
                        items = sl.state.items,
                        offers = effectiveOffers,
                        skipped = sl.skippedStarCodes,
                        quotaLeft = sl.quotaLeft,
                        dayKey = effectiveOffers?.dayKey ?: dayKey,
                    )
                    latest.copy(
                        shoppingList = sl.copy(
                            checkingOffers = false,
                            offersResult = effectiveOffers,
                            routeDayKey = effectiveOffers?.dayKey ?: dayKey,
                            routePlan = plan,
                        ),
                    )
                }
            }
            if (applied) {
                if (result != null) {
                    postNotice(
                        R.string.agg_shopping_offers_done_fmt,
                        listOf(result.offersByStarCode.size, result.failedItems.size),
                    )
                } else {
                    postNotice(R.string.agg_error_network)
                }
            }
        }
    }

    // ---- 菜价目标提醒（默认关闭） ----

    fun setPriceAlertsMasterEnabled(enabled: Boolean) {
        val accountKey = _uiState.value.activeAccountKey
        viewModelScope.launch(ioDispatcher) {
            val next = try {
                gateway.setPriceAlertsMasterEnabled(accountKey, enabled)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: setPriceAlertsMasterEnabled failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    latest.copy(
                        priceAlerts = latest.priceAlerts.copy(
                            accountKey = accountKey,
                            state = next,
                        ),
                    )
                }
            }
        }
    }

    fun upsertPriceAlertRule(crop: String, targetPrice: Int, ruleEnabled: Boolean = true, notifyToast: Boolean = false) {
        val range = AggregatorDataCatalog.CROP_PRICE_RANGES[crop] ?: return
        val clamped = targetPrice.coerceIn(range.first, range.last)
        val accountKey = _uiState.value.activeAccountKey
        viewModelScope.launch(ioDispatcher) {
            val next = try {
                gateway.upsertPriceAlertRule(accountKey, crop, clamped, ruleEnabled)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: upsertPriceAlertRule failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    latest.copy(
                        priceAlerts = latest.priceAlerts.copy(
                            accountKey = accountKey,
                            state = next,
                        ),
                    )
                }
            }
            if (notifyToast) {
                postNotice(R.string.agg_veg_alert_added_fmt, listOf(crop, clamped))
            }
        }
    }

    fun removePriceAlertRule(crop: String) {
        val accountKey = _uiState.value.activeAccountKey
        viewModelScope.launch(ioDispatcher) {
            val next = try {
                gateway.removePriceAlertRule(accountKey, crop)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: removePriceAlertRule failed")
                return@launch
            }
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey) {
                    latest
                } else {
                    latest.copy(
                        priceAlerts = latest.priceAlerts.copy(
                            accountKey = accountKey,
                            state = next,
                        ),
                    )
                }
            }
        }
    }

    /** 用户手动点击「立即检查当前菜价」：按需拉取菜价并比对本地规则，绝不后台静默轮询。 */
    fun checkPriceAlertsNow() {
        val current = _uiState.value
        val accountKey = current.activeAccountKey
        val activeRules = current.priceAlerts.state.rules.filter { it.enabled }
        if (activeRules.isEmpty()) {
            postNotice(R.string.agg_alerts_no_rules_hint)
            return
        }
        val source = current.source
        val masterEnabled = current.priceAlerts.state.enabled

        priceCheckJob?.cancel()
        val seq = priceCheckSeq.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(priceAlerts = prev.priceAlerts.copy(checking = true))
        }
        priceCheckJob = viewModelScope.launch(ioDispatcher) {
            val feedResult = try {
                gateway.fetchFeed(
                    AggregatorFeedQuery(
                        channel = AggregatorChannel.VEGETABLE_PRICE,
                        source = source,
                        page = 1,
                        limit = 60,
                        sort = "price",
                        order = "desc",
                        forceRefresh = false,
                    ),
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: checkPriceAlertsNow fetch failed")
                null
            }
            if (seq != priceCheckSeq.get()) return@launch
            if (feedResult == null || (feedResult.error != null && feedResult.items.isEmpty())) {
                var applied = false
                _uiState.update { latest ->
                    if (latest.activeAccountKey != accountKey || latest.source != source) {
                        applied = false
                        latest
                    } else {
                        applied = true
                        latest.copy(priceAlerts = latest.priceAlerts.copy(checking = false))
                    }
                }
                if (applied) {
                    postErrorNotice(feedResult?.error)
                }
                return@launch
            }
            val nowMs = clock()
            val windowKey = feedResult.windowKey.ifBlank {
                AggregatorChannel.VEGETABLE_PRICE.windowKey(nowMs = nowMs, source = source)
            }
            // 手动点击检查时无论总开关是否开启均展示比对命中，但仅在总开关开启时记录已通知去重键
            val evaluation = gateway.evaluatePriceAlerts(
                accountKey = accountKey,
                listings = feedResult.items,
                windowKey = windowKey,
                respectMasterSwitch = false,
                nowMs = nowMs,
            )
            val updatedStoreState = if (masterEnabled && evaluation.hits.isNotEmpty()) {
                gateway.markPriceAlertsNotified(accountKey, evaluation.hits.map { it.dedupKey })
            } else {
                gateway.loadPriceAlerts(accountKey)
            }
            if (seq != priceCheckSeq.get()) return@launch
            var applied = false
            _uiState.update { latest ->
                if (latest.activeAccountKey != accountKey || latest.source != source) {
                    applied = false
                    latest
                } else {
                    applied = true
                    latest.copy(
                        priceAlerts = latest.priceAlerts.copy(
                            accountKey = accountKey,
                            state = updatedStoreState,
                            checking = false,
                            lastHits = evaluation.hits,
                            lastCheckedAtMs = nowMs,
                            checkedWithMasterOff = !masterEnabled,
                        ),
                    )
                }
            }
            if (applied) {
                if (evaluation.hits.isNotEmpty()) {
                    postNotice(R.string.agg_alerts_check_hit_fmt, listOf(evaluation.hits.size))
                } else {
                    postNotice(R.string.agg_alerts_check_no_hit)
                }
            }
        }
    }

    private fun maybeEvaluateAlertsAfterVegetableFeed(
        listings: List<AggregatorListingItem>,
        source: AggregatorSource,
        nowMs: Long,
    ) {
        val snapshot = _uiState.value
        val accountKey = snapshot.activeAccountKey
        if (!snapshot.priceAlerts.state.enabled || snapshot.source != source) return
        val windowKey = AggregatorChannel.VEGETABLE_PRICE.windowKey(nowMs = nowMs, source = source)
        val evaluation = gateway.evaluatePriceAlerts(
            accountKey = accountKey,
            listings = listings,
            windowKey = windowKey,
            respectMasterSwitch = true,
            nowMs = nowMs,
        )
        if (evaluation.hits.isEmpty()) return
        val nextState = gateway.markPriceAlertsNotified(accountKey, evaluation.hits.map { it.dedupKey })
        var applied = false
        _uiState.update { latest ->
            if (latest.activeAccountKey != accountKey || latest.source != source) {
                applied = false
                latest
            } else {
                applied = true
                latest.copy(
                    priceAlerts = latest.priceAlerts.copy(
                        state = nextState,
                        lastHits = evaluation.hits,
                        lastCheckedAtMs = nowMs,
                        checkedWithMasterOff = false,
                    ),
                )
            }
        }
        if (applied) {
            postNotice(R.string.agg_alerts_check_hit_fmt, listOf(evaluation.hits.size))
        }
    }

    // ---- 发布弹窗 / 草稿 / 扫描与 OCR 预填（严格用户手动确认） ----

    fun openPublishDialog(channel: AggregatorChannel = _uiState.value.activeChannel) {
        if (!_uiState.value.source.isWritable) {
            postNotice(R.string.agg_source_readonly_hint)
            return
        }
        val defaultId = gateway.defaultPublishIdentity()
        val savedDraft = gateway.draftsFlow.value[channel]
        _uiState.update { prev ->
            prev.copy(publishState = buildPublishUiState(channel, defaultId, savedDraft))
        }
    }

    fun dismissPublishDialog() {
        val pub = _uiState.value.publishState
        if (pub.submitting) return
        persistCurrentPublishDraft(pub)
        _uiState.update { it.copy(publishState = it.publishState.copy(open = false, errorText = null, validationErrorRes = null)) }
    }

    fun updatePublishState(transform: (AggregatorPublishUiState) -> AggregatorPublishUiState) {
        _uiState.update { prev ->
            val nextPub = transform(prev.publishState).copy(errorText = null, validationErrorRes = null)
            prev.copy(publishState = nextPub)
        }
    }

    fun clearPublishDraft() {
        val channel = _uiState.value.publishState.channel
        val defaultId = gateway.defaultPublishIdentity()
        viewModelScope.launch(ioDispatcher) {
            gateway.clearDraft(channel)
        }
        _uiState.update { prev ->
            prev.copy(publishState = buildPublishUiState(channel, defaultId, null))
        }
    }

    /** 将 `PetitShopItemScan` 识别结果填入格连商店发布草稿并打开发布弹窗供用户人工核对，绝不自动提交。 */
    fun reviewPendingShopScanDraft() {
        val scan = _uiState.value.pendingScanResult ?: gateway.latestScanFlow.value ?: return
        val defaultId = gateway.defaultPublishIdentity()
        val existingShopNames = (gateway.draftsFlow.value[AggregatorChannel.SHOP] as? AggregatorPublishDraft.Shop)
            ?.names
            .orEmpty()
        val draft = gateway.buildScanDraft(
            result = scan,
            identity = defaultId,
            excludeSoldOut = true,
            existingNamesRaw = existingShopNames,
        )
        gateway.consumeLatestScan()
        viewModelScope.launch(ioDispatcher) {
            gateway.saveDraft(AggregatorChannel.SHOP, draft)
        }
        _uiState.update { prev ->
            prev.copy(
                pendingScanResult = null,
                publishState = buildPublishUiState(AggregatorChannel.SHOP, defaultId, draft),
            )
        }
    }

    fun dismissPendingShopScanDraft() {
        gateway.consumeLatestScan()
        _uiState.update { it.copy(pendingScanResult = null) }
    }

    fun submitPublish() {
        val current = _uiState.value
        val pub = current.publishState
        if (pub.submitting || !current.source.isWritable) return

        val normalizedId = AggregatorPublishIdentity(
            starCode = AggregatorFormatting.normalizeStarCode(pub.identity.starCode),
            authorName = pub.identity.authorName.trim(),
            authorUid = pub.identity.authorUid.trim(),
        )

        val validationError = validatePublishForm(pub, normalizedId)
        if (validationError != null) {
            _uiState.update { prev ->
                prev.copy(publishState = prev.publishState.copy(validationErrorRes = validationError))
            }
            return
        }

        _uiState.update { prev ->
            prev.copy(
                publishState = prev.publishState.copy(
                    submitting = true,
                    errorText = null,
                    validationErrorRes = null,
                ),
            )
        }

        viewModelScope.launch(ioDispatcher) {
            try {
                val clientToken = gateway.getOrCreateClientToken()
                when (pub.channel) {
                    AggregatorChannel.SHOP -> {
                        val names = splitShopItemNames(pub.shopNamesText).take(50)
                        val res = gateway.publishShopItems(normalizedId, names, clientToken)
                        handlePublishMutationResult(pub.channel, res)
                    }

                    AggregatorChannel.VEGETABLE_PRICE -> {
                        var succeeded = 0
                        var firstError: AggregatorError? = null
                        val remainingRows = ArrayList<VegetablePriceDraftRow>()
                        for (row in pub.vegetableRows) {
                            val rowStar = AggregatorFormatting.normalizeStarCode(row.starCode)
                            val rowPrice = row.price.trim().toIntOrNull() ?: 0
                            val res = gateway.publishVegetablePrice(
                                input = VegetablePricePublishInput(
                                    starCode = rowStar,
                                    authorName = row.authorName.trim(),
                                    gameUid = row.gameUid.trim(),
                                    cropName = row.cropName.trim(),
                                    price = rowPrice,
                                    note = row.note.trim(),
                                ),
                                clientToken = clientToken,
                            )
                            if (res.ok) {
                                succeeded += 1
                                recordMutationOwnerTokens(AggregatorChannel.VEGETABLE_PRICE, res)
                            } else {
                                if (firstError == null) firstError = res.error
                                remainingRows.add(row)
                            }
                        }
                        if (remainingRows.isEmpty()) {
                            gateway.clearDraft(AggregatorChannel.VEGETABLE_PRICE)
                            _uiState.update { prev ->
                                prev.copy(publishState = prev.publishState.copy(open = false, submitting = false))
                            }
                            postNotice(R.string.agg_publish_success)
                            if (_uiState.value.activeChannel == AggregatorChannel.VEGETABLE_PRICE) {
                                loadActiveChannelFeed(forceRefresh = true)
                            }
                        } else {
                            // 仅保留未成功的行，防止重试时重复提交已成功的菜价行
                            _uiState.update { prev ->
                                prev.copy(
                                    publishState = prev.publishState.copy(
                                        submitting = false,
                                        vegetableRows = remainingRows,
                                        errorText = firstError?.message ?: "Publish failed",
                                    ),
                                )
                            }
                            if (succeeded > 0) {
                                postNotice(
                                    R.string.agg_publish_partial_fmt,
                                    listOf(succeeded, firstError?.message ?: "error"),
                                )
                            }
                        }
                    }

                    AggregatorChannel.FEATURED_FLOWER -> {
                        val inputs = pub.flowerRows.map { row ->
                            FeaturedFlowerPublishInput(
                                flower = row.flower.trim(),
                                starCode = AggregatorFormatting.normalizeStarCode(row.starCode),
                            )
                        }
                        val res = gateway.publishFeaturedFlowers(inputs)
                        handlePublishMutationResult(pub.channel, res)
                    }

                    AggregatorChannel.CONSIGNMENT -> {
                        val inputs = pub.consignmentRows.map { row ->
                            ConsignmentItemPublishInput(
                                itemName = row.itemName.trim(),
                                itemCount = row.itemCount.trim().toIntOrNull()?.coerceAtLeast(1) ?: 1,
                            )
                        }
                        val res = gateway.publishConsignmentItems(normalizedId, inputs, clientToken)
                        handlePublishMutationResult(pub.channel, res)
                    }

                    AggregatorChannel.WANTED -> {
                        val count = pub.wantedItemCount.trim().toIntOrNull()?.coerceAtLeast(1) ?: 1
                        val res = gateway.publishWantedItem(
                            identity = normalizedId,
                            itemName = pub.wantedItemName.trim(),
                            itemCount = count,
                            miyoushePost = pub.wantedPostUrl.trim(),
                            clientToken = clientToken,
                        )
                        handlePublishMutationResult(pub.channel, res)
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: submitPublish failed")
                _uiState.update { prev ->
                    prev.copy(
                        publishState = prev.publishState.copy(
                            submitting = false,
                            errorText = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName,
                        ),
                    )
                }
            }
        }
    }

    private fun handlePublishMutationResult(channel: AggregatorChannel, res: AggregatorMutationResult) {
        if (res.ok) {
            recordMutationOwnerTokens(channel, res)
            gateway.clearDraft(channel)
            _uiState.update { prev ->
                prev.copy(publishState = prev.publishState.copy(open = false, submitting = false, errorText = null))
            }
            postNotice(R.string.agg_publish_success)
            if (_uiState.value.activeChannel == channel) {
                loadActiveChannelFeed(forceRefresh = true)
            }
        } else {
            _uiState.update { prev ->
                prev.copy(
                    publishState = prev.publishState.copy(
                        submitting = false,
                        errorText = res.error?.message ?: res.error?.code?.name ?: "Publish rejected",
                    ),
                )
            }
        }
    }

    private fun recordMutationOwnerTokens(channel: AggregatorChannel, res: AggregatorMutationResult) {
        val entries = if (res.createdOwnerEntries.isNotEmpty()) {
            res.createdOwnerEntries
        } else {
            val token = res.ownerToken?.takeIf { it.isNotBlank() }
            if (token != null) {
                res.createdIds.map { OwnedPostTokenEntry(id = it, ownerToken = token) }
            } else {
                emptyList()
            }
        }
        if (entries.isNotEmpty()) {
            gateway.recordOwnerTokens(channel, entries, clock())
        }
    }

    private fun persistCurrentPublishDraft(pub: AggregatorPublishUiState) {
        val draft: AggregatorPublishDraft? = when (pub.channel) {
            AggregatorChannel.SHOP ->
                if (pub.shopNamesText.isNotBlank()) AggregatorPublishDraft.Shop(pub.shopNamesText, pub.identity) else null

            AggregatorChannel.VEGETABLE_PRICE ->
                if (pub.vegetableRows.any { it.price.isNotBlank() || it.note.isNotBlank() }) {
                    AggregatorPublishDraft.VegetablePrice(pub.vegetableRows)
                } else {
                    null
                }

            AggregatorChannel.FEATURED_FLOWER ->
                if (pub.flowerRows.any { it.starCode.isNotBlank() }) {
                    AggregatorPublishDraft.FeaturedFlower(pub.flowerRows)
                } else {
                    null
                }

            AggregatorChannel.CONSIGNMENT ->
                if (pub.consignmentRows.any { it.itemName.isNotBlank() }) {
                    AggregatorPublishDraft.Consignment(pub.consignmentRows, pub.identity)
                } else {
                    null
                }

            AggregatorChannel.WANTED ->
                if (pub.wantedItemName.isNotBlank() || pub.wantedPostUrl.isNotBlank()) {
                    AggregatorPublishDraft.Wanted(pub.wantedItemName, pub.wantedItemCount, pub.wantedPostUrl, pub.identity)
                } else {
                    null
                }
        }
        viewModelScope.launch(ioDispatcher) {
            gateway.saveDraft(pub.channel, draft)
        }
    }

    // ---- 我的发布与身份管理 ----

    fun openMyPostsDialog() {
        _uiState.update { prev ->
            prev.copy(myPostsState = prev.myPostsState.copy(open = true, errorMessage = null))
        }
        refreshMyPosts()
    }

    fun dismissMyPostsDialog() {
        myPostsJob?.cancel()
        myPostsSeq.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(myPostsState = prev.myPostsState.copy(open = false, loading = false))
        }
    }

    fun refreshMyPosts() {
        myPostsJob?.cancel()
        val seq = myPostsSeq.incrementAndGet()
        val source = _uiState.value.source
        _uiState.update { prev ->
            prev.copy(myPostsState = prev.myPostsState.copy(loading = true, errorMessage = null))
        }
        myPostsJob = viewModelScope.launch(ioDispatcher) {
            val tokens = gateway.getAllOwnerTokens(clock())
            if (tokens.values.all { it.isEmpty() }) {
                if (seq != myPostsSeq.get()) return@launch
                _uiState.update { prev ->
                    prev.copy(myPostsState = prev.myPostsState.copy(loading = false, posts = emptyList(), errorMessage = null))
                }
                return@launch
            }
            val res = try {
                gateway.fetchMyPosts(tokens, source)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Result.failure(e)
            }
            if (seq != myPostsSeq.get()) return@launch
            res.fold(
                onSuccess = { list ->
                    _uiState.update { prev ->
                        prev.copy(myPostsState = prev.myPostsState.copy(loading = false, posts = list, errorMessage = null))
                    }
                },
                onFailure = { err ->
                    _uiState.update { prev ->
                        prev.copy(
                            myPostsState = prev.myPostsState.copy(
                                loading = false,
                                errorMessage = err.message?.takeIf { it.isNotBlank() } ?: err.javaClass.simpleName,
                            ),
                        )
                    }
                },
            )
        }
    }

    fun delistMyPost(post: AggregatorMyPost) {
        val token = post.ownerToken?.takeIf { it.isNotBlank() } ?: return
        if (post.key in _uiState.value.myPostsState.busyKeys) return
        _uiState.update { prev ->
            prev.copy(myPostsState = prev.myPostsState.copy(busyKeys = prev.myPostsState.busyKeys + post.key))
        }
        viewModelScope.launch(ioDispatcher) {
            try {
                val res = gateway.delistPost(post.channel, post.id, token)
                if (res.ok) {
                    gateway.removeOwnerToken(post.channel, post.id)
                    _uiState.update { prev ->
                        prev.copy(
                            myPostsState = prev.myPostsState.copy(
                                posts = prev.myPostsState.posts.filterNot { it.key == post.key },
                            ),
                        )
                    }
                    postNotice(R.string.agg_my_posts_delisted_fmt, listOf(post.name.ifBlank { post.id }))
                    if (_uiState.value.activeChannel == post.channel) {
                        loadActiveChannelFeed(forceRefresh = true)
                    }
                } else {
                    postErrorNotice(res.error)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "AggregatorViewModel: delistMyPost failed")
                postNotice(R.string.agg_error_network)
            } finally {
                _uiState.update { prev ->
                    prev.copy(myPostsState = prev.myPostsState.copy(busyKeys = prev.myPostsState.busyKeys - post.key))
                }
            }
        }
    }

    fun openIdentityDialog() {
        _uiState.update { it.copy(identityDialogOpen = true) }
    }

    fun dismissIdentityDialog() {
        _uiState.update { it.copy(identityDialogOpen = false) }
    }

    fun saveIdentityProfile(
        existingId: String?,
        label: String,
        starCode: String,
        authorName: String,
        authorUid: String,
        setAsDefault: Boolean,
    ): Int? {
        val normStar = AggregatorFormatting.normalizeStarCode(starCode)
        if (normStar.isNotEmpty() && !AggregatorFormatting.isValidStarCode(normStar)) {
            return R.string.agg_validate_star_code
        }
        val trimmedUid = authorUid.trim()
        if (trimmedUid.isNotEmpty() && !AggregatorFormatting.isValidGameUid(trimmedUid)) {
            return R.string.agg_validate_uid
        }
        val profile = AggregatorIdentityProfile(
            id = existingId?.takeIf { it.isNotBlank() } ?: UUID.randomUUID().toString(),
            label = label.trim().take(20),
            starCode = normStar,
            authorName = authorName.trim().take(30),
            authorUid = trimmedUid,
        )
        viewModelScope.launch(ioDispatcher) {
            gateway.upsertIdentity(profile, setAsDefault)
            postNotice(R.string.agg_identity_saved)
        }
        return null
    }

    fun removeIdentityProfile(profileId: String) {
        viewModelScope.launch(ioDispatcher) {
            gateway.removeIdentity(profileId)
        }
    }

    fun setDefaultIdentityProfile(profileId: String) {
        viewModelScope.launch(ioDispatcher) {
            gateway.setDefaultIdentity(profileId)
        }
    }

    // ---- 分享图离线 OCR 导入（复用 MarketImageParse + MarketImportKernel，仅预填草稿不自动发布） ----

    fun openOcrImportDialog(channel: MarketChannel? = null) {
        val resolved = channel ?: when (_uiState.value.activeChannel) {
            AggregatorChannel.VEGETABLE_PRICE -> MarketChannel.VEGETABLE_PRICE
            else -> MarketChannel.SHOP
        }
        ocrJob?.cancel()
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(
                ocrDialogOpen = true,
                ocrState = AggregatorOcrImportState(channel = resolved),
            )
        }
    }

    fun dismissOcrImportDialog() {
        ocrJob?.cancel()
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(
                ocrDialogOpen = false,
                ocrState = AggregatorOcrImportState(channel = prev.ocrState.channel),
            )
        }
    }

    fun selectOcrChannel(channel: MarketChannel) {
        ocrJob?.cancel()
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(ocrState = AggregatorOcrImportState(channel = channel))
        }
    }

    fun clearOcrImport() {
        ocrJob?.cancel()
        ocrGeneration.incrementAndGet()
        _uiState.update { prev ->
            prev.copy(ocrState = AggregatorOcrImportState(channel = prev.ocrState.channel))
        }
    }

    /**
     * 在单一 IO 协程内串行执行 SAF 临时文件拷贝与两阶段离线 OCR，并在 `finally` 强制删除临时文件。
     */
    fun runShareImageOcr(
        copyImage: () -> Pair<File, Int>?,
        imageReadErrorMessage: String,
        ocrEngine: OfflineOcrEngine,
    ) {
        ocrJob?.cancel()
        val startGen = ocrGeneration.incrementAndGet()
        val channel = _uiState.value.ocrState.channel
        _uiState.update { prev ->
            prev.copy(ocrState = AggregatorOcrImportState(channel = channel, parsing = true))
        }
        ocrJob = viewModelScope.launch(ioDispatcher) {
            var tempFile: File? = null
            try {
                val copied = try {
                    copyImage()
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    Timber.w(e, "AggregatorViewModel: failed to copy share image")
                    null
                }
                if (copied == null) {
                    if (!isStaleRequest(startGen, ocrGeneration.get())) {
                        _uiState.update { prev ->
                            prev.copy(
                                ocrState = AggregatorOcrImportState(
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
                executeOcrOnIo(
                    startGen = startGen,
                    channel = channel,
                    imageFile = copied.first,
                    imageWidth = copied.second,
                    ocrEngine = ocrEngine,
                )
            } finally {
                tempFile?.let { file -> runCatching { file.delete() } }
            }
        }
    }

    /** 将测试或外部解析好的 [MarketImportPayload] 应用至 OCR 结果态，便于无硬件单测覆盖草稿回填链路。 */
    internal fun applyParsedOcrPayloadForTest(channel: MarketChannel, payload: MarketImportPayload) {
        val owner = buildVegetableOwner(payload.identity)
        val veg = if (channel == MarketChannel.VEGETABLE_PRICE) vegetableRowsFromPayload(payload) else null
        val shop = if (channel == MarketChannel.SHOP) shopNamesFromPayload(payload) else null
        _uiState.update { prev ->
            prev.copy(
                ocrDialogOpen = true,
                ocrState = AggregatorOcrImportState(
                    channel = channel,
                    parsing = false,
                    payload = payload,
                    owner = owner,
                    vegetableRows = veg?.rows.orEmpty(),
                    shopNames = shop?.names.orEmpty(),
                    rejectedCount = (veg?.rejected?.size ?: 0) + (shop?.rejected?.size ?: 0),
                ),
            )
        }
    }

    /**
     * 将离线 OCR 结果预填进发布草稿并打开发布确认弹窗——严禁自动静默联网发布。
     */
    fun applyOcrResultToPublishDraft() {
        val ocr = _uiState.value.ocrState
        if (!ocr.canApplyToDraft) return
        val defaultId = gateway.defaultPublishIdentity()
        val resolvedIdentity = AggregatorPublishIdentity(
            starCode = ocr.owner.starCode.ifBlank { defaultId.starCode },
            authorName = ocr.owner.authorName.ifBlank { defaultId.authorName },
            authorUid = ocr.owner.gameUid.ifBlank { defaultId.authorUid },
        )

        val targetChannel: AggregatorChannel
        val draft: AggregatorPublishDraft
        if (ocr.channel == MarketChannel.SHOP) {
            targetChannel = AggregatorChannel.SHOP
            val existingRaw = (gateway.draftsFlow.value[AggregatorChannel.SHOP] as? AggregatorPublishDraft.Shop)
                ?.names
                .orEmpty()
            val merged = planShopFill(existingRaw, ocr.shopNames)
            draft = AggregatorPublishDraft.Shop(names = merged.next, identity = resolvedIdentity)
        } else {
            targetChannel = AggregatorChannel.VEGETABLE_PRICE
            val rows = ocr.vegetableRows.map { row ->
                VegetablePriceDraftRow(
                    starCode = resolvedIdentity.starCode,
                    authorName = resolvedIdentity.authorName,
                    gameUid = resolvedIdentity.authorUid,
                    cropName = row.cropName,
                    price = row.price,
                    note = "",
                )
            }
            draft = AggregatorPublishDraft.VegetablePrice(rows = rows)
        }

        viewModelScope.launch(ioDispatcher) {
            gateway.saveDraft(targetChannel, draft)
        }
        _uiState.update { prev ->
            prev.copy(
                ocrDialogOpen = false,
                publishState = buildPublishUiState(targetChannel, resolvedIdentity, draft),
            )
        }
        postNotice(R.string.agg_ocr_draft_applied)
    }

    private suspend fun executeOcrOnIo(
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
                    ocrState = AggregatorOcrImportState(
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
                ocrState = AggregatorOcrImportState(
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

    // ---- Notice 辅助 ----

    fun clearNotice() {
        _uiState.update { it.copy(notice = null) }
    }

    private fun postNotice(@StringRes resId: Int, args: List<Any> = emptyList()) {
        _uiState.update { prev ->
            prev.copy(
                notice = AggregatorNotice(
                    messageRes = resId,
                    formatArgs = args,
                    token = noticeSeq.incrementAndGet(),
                ),
            )
        }
    }

    private fun postErrorNotice(error: AggregatorError?) {
        if (error == null) {
            postNotice(R.string.agg_error_network)
            return
        }
        when (error.code) {
            AggregatorErrorCode.RATE_LIMITED -> {
                val sec = ((error.retryAfterMs + 999L) / 1000L).coerceAtLeast(1L).toInt()
                postNotice(R.string.agg_error_rate_limited_fmt, listOf(sec))
            }

            AggregatorErrorCode.NETWORK_TIMEOUT,
            AggregatorErrorCode.NETWORK_CONNECT,
            AggregatorErrorCode.NETWORK_DNS,
            AggregatorErrorCode.NETWORK_TLS,
            AggregatorErrorCode.NETWORK_REFUSED,
            AggregatorErrorCode.NETWORK_INTERRUPTED,
            -> postNotice(R.string.agg_error_network)

            else -> postNotice(
                R.string.agg_error_generic_fmt,
                listOf(error.message.ifBlank { error.code.name }),
            )
        }
    }

    // ---- 内部纯函数计算 ----

    private data class DerivedDisplay(
        val items: List<AggregatorListingItem>,
        val facets: AggregatorShopFacets,
        val collectionStates: Map<String, ShopCollectionBadgeState> = emptyMap(),
    )

    private fun buildFeedQuery(
        state: AggregatorUiState,
        page: Int,
        cursor: String?,
        forceRefresh: Boolean,
    ): AggregatorFeedQuery = AggregatorFeedQuery(
        channel = state.activeChannel,
        source = state.source,
        page = page,
        limit = if (state.activeChannel == AggregatorChannel.SHOP) 40 else 24,
        search = if (state.activeChannel == AggregatorChannel.SHOP ||
            state.activeChannel == AggregatorChannel.CONSIGNMENT ||
            state.activeChannel == AggregatorChannel.WANTED
        ) {
            state.searchQuery.trim()
        } else {
            ""
        },
        crop = if (state.activeChannel == AggregatorChannel.VEGETABLE_PRICE) state.selectedCropFilter else "",
        flower = if (state.activeChannel == AggregatorChannel.FEATURED_FLOWER) state.selectedFlowerFilter else "",
        sort = if (state.activeChannel == AggregatorChannel.VEGETABLE_PRICE) state.vegetableSort.sortField else "created_at",
        order = if (state.activeChannel == AggregatorChannel.VEGETABLE_PRICE) state.vegetableSort.order else "desc",
        cursor = cursor,
        shopQuery = if (state.activeChannel == AggregatorChannel.SHOP) {
            ShopQueryMode.Products()
        } else {
            ShopQueryMode.Listings
        },
        forceRefresh = forceRefresh,
    )

    private fun computeDerivedDisplay(
        channel: AggregatorChannel,
        rawItems: List<AggregatorListingItem>,
        searchQuery: String,
        shopFilters: AggregatorShopFilters,
        shopUncollectedOnly: Boolean,
        collectionIndex: PrebuiltShopCollectionIndex,
        selectedCropFilter: String,
        vegetableSort: VegetableSortMode,
        selectedFlowerFilter: String,
        tradeOpenOnly: Boolean,
    ): DerivedDisplay {
        val query = searchQuery.trim()
        return when (channel) {
            AggregatorChannel.SHOP -> {
                val facets = shopCatalog.collectFacets(
                    items = rawItems,
                    filters = shopFilters,
                    defaultCategories = AggregatorDataCatalog.CORE_SHOP_CATEGORIES,
                )
                val filtered = shopCatalog.filterListings(
                    items = rawItems,
                    query = query,
                    filters = shopFilters,
                    onlyUncollected = shopUncollectedOnly,
                    collectionIndex = collectionIndex,
                )
                val states = HashMap<String, ShopCollectionBadgeState>(filtered.size)
                for (item in filtered) {
                    val key = item.itemName.ifBlank { item.title }
                    if (key.isNotEmpty() && !states.containsKey(key)) {
                        states[key] = shopCatalog.collectionState(key, collectionIndex)
                    }
                }
                DerivedDisplay(items = filtered, facets = facets, collectionStates = states)
            }

            AggregatorChannel.VEGETABLE_PRICE -> {
                val filtered = rawItems.filter { item ->
                    val matchesCrop = selectedCropFilter.isEmpty() ||
                        item.cropPrices.any { it.crop == selectedCropFilter }
                    val matchesQuery = query.isEmpty() || matchesListingQuery(item, query)
                    matchesCrop && matchesQuery
                }
                val sorted = when (vegetableSort) {
                    VegetableSortMode.PRICE_DESC -> filtered.sortedByDescending {
                        bestCropPriceForFilter(it, selectedCropFilter)
                    }

                    VegetableSortMode.PRICE_ASC -> filtered.sortedBy {
                        bestCropPriceForFilter(it, selectedCropFilter)
                    }

                    VegetableSortMode.LATEST -> filtered.sortedByDescending {
                        it.listedAtMs ?: 0L
                    }
                }
                DerivedDisplay(items = sorted, facets = AggregatorShopFacets())
            }

            AggregatorChannel.FEATURED_FLOWER -> {
                val filtered = rawItems.filter { item ->
                    val flowerName = item.flower.ifBlank { item.itemName }
                    val matchesFlower = selectedFlowerFilter.isEmpty() || flowerName == selectedFlowerFilter
                    val matchesQuery = query.isEmpty() || matchesListingQuery(item, query)
                    matchesFlower && matchesQuery
                }
                DerivedDisplay(items = filtered, facets = AggregatorShopFacets())
            }

            AggregatorChannel.CONSIGNMENT, AggregatorChannel.WANTED -> {
                val filtered = rawItems.filter { item ->
                    val matchesOpen = !tradeOpenOnly || item.isStillOpen
                    val matchesQuery = query.isEmpty() || matchesListingQuery(item, query)
                    matchesOpen && matchesQuery
                }
                DerivedDisplay(items = filtered, facets = AggregatorShopFacets())
            }
        }
    }

    private fun validatePublishForm(
        pub: AggregatorPublishUiState,
        identity: AggregatorPublishIdentity,
    ): Int? {
        if (identity.authorUid.isNotEmpty() && !AggregatorFormatting.isValidGameUid(identity.authorUid)) {
            return R.string.agg_validate_uid
        }
        return when (pub.channel) {
            AggregatorChannel.SHOP -> {
                if (!AggregatorFormatting.isValidStarCode(identity.starCode)) return R.string.agg_validate_star_code
                val names = splitShopItemNames(pub.shopNamesText)
                if (names.isEmpty() || names.size > 50) R.string.agg_validate_shop_empty else null
            }

            AggregatorChannel.VEGETABLE_PRICE -> {
                if (pub.vegetableRows.isEmpty()) return R.string.agg_validate_veg_row
                for (row in pub.vegetableRows) {
                    val star = AggregatorFormatting.normalizeStarCode(row.starCode)
                    if (!AggregatorFormatting.isValidStarCode(star)) return R.string.agg_validate_star_code
                    if (row.gameUid.trim().isNotEmpty() && !AggregatorFormatting.isValidGameUid(row.gameUid.trim())) {
                        return R.string.agg_validate_uid
                    }
                    val price = row.price.trim().toIntOrNull() ?: return R.string.agg_validate_veg_row
                    if (!AggregatorDataCatalog.isValidCropPrice(row.cropName.trim(), price.toDouble())) {
                        return R.string.agg_validate_veg_row
                    }
                }
                null
            }

            AggregatorChannel.FEATURED_FLOWER -> {
                if (pub.flowerRows.isEmpty()) return R.string.agg_validate_flower_row
                for (row in pub.flowerRows) {
                    val star = AggregatorFormatting.normalizeStarCode(row.starCode)
                    if (row.flower.isBlank() || !AggregatorFormatting.isValidStarCode(star)) {
                        return R.string.agg_validate_flower_row
                    }
                }
                null
            }

            AggregatorChannel.CONSIGNMENT -> {
                if (!AggregatorFormatting.isValidStarCode(identity.starCode)) return R.string.agg_validate_star_code
                if (pub.consignmentRows.isEmpty()) return R.string.agg_validate_item_row
                for (row in pub.consignmentRows) {
                    val qty = row.itemCount.trim().toIntOrNull() ?: return R.string.agg_validate_item_row
                    if (row.itemName.trim().isEmpty() || qty < 1) return R.string.agg_validate_item_row
                }
                null
            }

            AggregatorChannel.WANTED -> {
                if (!AggregatorFormatting.isValidStarCode(identity.starCode)) return R.string.agg_validate_star_code
                val qty = pub.wantedItemCount.trim().toIntOrNull() ?: return R.string.agg_validate_item_row
                if (pub.wantedItemName.trim().isEmpty() || qty < 1) R.string.agg_validate_item_row else null
            }
        }
    }

    private fun buildPublishUiState(
        channel: AggregatorChannel,
        defaultId: AggregatorPublishIdentity,
        draft: AggregatorPublishDraft?,
    ): AggregatorPublishUiState {
        val defaultCrop = AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS.firstOrNull().orEmpty()
        val defaultFlower = AggregatorDataCatalog.FEATURED_FLOWER_TYPES.firstOrNull().orEmpty()
        return when (channel) {
            AggregatorChannel.SHOP -> {
                val shopDraft = draft as? AggregatorPublishDraft.Shop
                AggregatorPublishUiState(
                    open = true,
                    channel = channel,
                    restoredFromDraft = shopDraft != null && shopDraft.names.isNotBlank(),
                    identity = shopDraft?.identity ?: defaultId,
                    shopNamesText = shopDraft?.names.orEmpty(),
                )
            }

            AggregatorChannel.VEGETABLE_PRICE -> {
                val vegDraft = draft as? AggregatorPublishDraft.VegetablePrice
                val rows = vegDraft?.rows?.takeIf { it.isNotEmpty() } ?: listOf(
                    VegetablePriceDraftRow(
                        starCode = defaultId.starCode,
                        authorName = defaultId.authorName,
                        gameUid = defaultId.authorUid,
                        cropName = defaultCrop,
                        price = "",
                        note = "",
                    ),
                )
                AggregatorPublishUiState(
                    open = true,
                    channel = channel,
                    restoredFromDraft = vegDraft != null && vegDraft.rows.isNotEmpty(),
                    identity = defaultId,
                    vegetableRows = rows,
                )
            }

            AggregatorChannel.FEATURED_FLOWER -> {
                val flowerDraft = draft as? AggregatorPublishDraft.FeaturedFlower
                val rows = flowerDraft?.rows?.takeIf { it.isNotEmpty() } ?: listOf(
                    FeaturedFlowerDraftRow(
                        flower = defaultFlower,
                        starCode = defaultId.starCode,
                    ),
                )
                AggregatorPublishUiState(
                    open = true,
                    channel = channel,
                    restoredFromDraft = flowerDraft != null && flowerDraft.rows.isNotEmpty(),
                    identity = defaultId,
                    flowerRows = rows,
                )
            }

            AggregatorChannel.CONSIGNMENT -> {
                val consDraft = draft as? AggregatorPublishDraft.Consignment
                val rows = consDraft?.rows?.takeIf { it.isNotEmpty() } ?: listOf(
                    ConsignmentDraftRow(itemName = "", itemCount = "1"),
                )
                AggregatorPublishUiState(
                    open = true,
                    channel = channel,
                    restoredFromDraft = consDraft != null && consDraft.rows.isNotEmpty(),
                    identity = consDraft?.identity ?: defaultId,
                    consignmentRows = rows,
                )
            }

            AggregatorChannel.WANTED -> {
                val wantedDraft = draft as? AggregatorPublishDraft.Wanted
                AggregatorPublishUiState(
                    open = true,
                    channel = channel,
                    restoredFromDraft = wantedDraft != null && wantedDraft.itemName.isNotBlank(),
                    identity = wantedDraft?.identity ?: defaultId,
                    wantedItemName = wantedDraft?.itemName.orEmpty(),
                    wantedItemCount = wantedDraft?.itemCount?.ifBlank { "1" } ?: "1",
                    wantedPostUrl = wantedDraft?.post.orEmpty(),
                )
            }
        }
    }

    companion object {
        internal fun extractUnlockedNames(album: AlbumProgressSnapshot): Set<String> {
            val out = LinkedHashSet<String>()
            for (wireId in listOf(LivingCatalogId.FURNITURE.wireId, LivingCatalogId.CLOTHING.wireId)) {
                album.extendedCategories[wireId]?.allUnlockedNames()?.let(out::addAll)
            }
            return out
        }

        internal fun matchesListingQuery(item: AggregatorListingItem, query: String): Boolean {
            if (query.isBlank()) return true
            if (item.itemName.isNotBlank() && PinyinSearch.matches(item.itemName, query)) return true
            if (item.title.isNotBlank() && PinyinSearch.matches(item.title, query)) return true
            if (item.flower.isNotBlank() && PinyinSearch.matches(item.flower, query)) return true
            if (item.notes.isNotBlank() && PinyinSearch.matches(item.notes, query)) return true
            if (item.authorName.isNotBlank() && PinyinSearch.matches(item.authorName, query)) return true
            if (item.starCode.isNotBlank() && item.starCode.contains(query, ignoreCase = true)) return true
            if (item.cropPrices.any { PinyinSearch.matches(it.crop, query) }) return true
            return false
        }

        private fun bestCropPriceForFilter(item: AggregatorListingItem, cropFilter: String): Double {
            val targetList = if (cropFilter.isNotEmpty()) {
                item.cropPrices.filter { it.crop == cropFilter }
            } else {
                item.cropPrices
            }
            return targetList.maxOfOrNull { it.price } ?: (item.displayPrice ?: 0.0)
        }

        private fun mergeUniqueListings(
            base: List<AggregatorListingItem>,
            incoming: List<AggregatorListingItem>,
        ): List<AggregatorListingItem> {
            if (incoming.isEmpty()) return base
            val seen = LinkedHashSet<String>(base.size + incoming.size)
            val result = ArrayList<AggregatorListingItem>(base.size + incoming.size)
            for (item in base) {
                val key = item.id.ifBlank { "${item.itemName}:${item.starCode}" }
                if (seen.add(key)) result.add(item)
            }
            for (item in incoming) {
                val key = item.id.ifBlank { "${item.itemName}:${item.starCode}" }
                if (seen.add(key)) result.add(item)
            }
            return result
        }

        internal fun patchItemLikes(
            items: List<AggregatorListingItem>,
            channel: AggregatorChannel,
            itemId: String,
            delta: Int,
        ): List<AggregatorListingItem> = items.map { row ->
            if (row.channel == channel && row.id == itemId) {
                row.copy(likes = (row.likes + delta).coerceAtLeast(0))
            } else {
                row
            }
        }

        /** 默认 Android ViewModel 工厂：复用 Koin 全局 [HttpClientHelper]（遵循系统 HTTP 代理）与进程级共享 [AggregatorIdentityStore]。 */
        fun defaultFactory(
            context: Context,
            initialGamePackage: String? = null,
            initialSource: AggregatorSource? = null,
            initialChannel: AggregatorChannel = AggregatorChannel.SHOP,
        ): ViewModelProvider.Factory = object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T {
                val appContext = context.applicationContext
                val resolvedSource = initialSource ?: AggregatorSource.fromGamePackage(initialGamePackage)
                val httpClientHelper = GlobalContext.getOrNull()?.getOrNull<HttpClientHelper>()
                    ?: HttpClientHelper(
                        OkHttpClient.Builder()
                            .connectTimeout(20, TimeUnit.SECONDS)
                            .readTimeout(30, TimeUnit.SECONDS)
                            .writeTimeout(30, TimeUnit.SECONDS)
                            .build(),
                    )
                val identityStore = (appContext as? MaaFwApp)
                    ?.getOrCreateAggregatorIdentityStore(deferInitialLoad = true)
                    ?: AggregatorIdentityStore(appContext, deferInitialLoad = true)
                val shoppingListStore = ShoppingListStore(appContext)
                val purchaseQuotaStore = ShopPurchaseQuotaStore(appContext)
                val priceAlertStore = PriceAlertStore(appContext)
                val cacheDir = File(appContext.cacheDir, "aggregator-cache")
                val client = AggregatorClient(
                    httpClientHelper = httpClientHelper,
                    cacheDir = cacheDir,
                    identityStore = identityStore,
                )
                val offersService = ShopOffersService(client)
                val gateway = DefaultAggregatorGateway(
                    client = client,
                    shopOffersService = offersService,
                    identityStore = identityStore,
                    shoppingListStore = shoppingListStore,
                    priceAlertStore = priceAlertStore,
                    catalogLoader = {
                        val assets = appContext.assets
                        val furniture = runCatching { LivingCatalog.fromAssets(assets, LivingCatalogId.FURNITURE) }
                            .getOrNull()
                        val clothing = runCatching { LivingCatalog.fromAssets(assets, LivingCatalogId.CLOTHING) }
                            .getOrNull()
                        if (furniture != null && clothing != null) {
                            AggregatorShopCatalog.fromAssets(appContext, furniture, clothing)
                        } else {
                            AggregatorShopCatalog.fromAssets(appContext)
                        }
                    },
                    purchaseQuotaStore = purchaseQuotaStore,
                )
                return AggregatorViewModel(
                    gateway = gateway,
                    initialSource = resolvedSource,
                    initialChannel = initialChannel,
                ) as T
            }
        }
    }
}
