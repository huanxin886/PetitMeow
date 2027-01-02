package com.aliothmoon.maafw.ui.aggregator

import com.aliothmoon.maafw.aggregator.AccountPriceAlertState
import com.aliothmoon.maafw.aggregator.AccountShoppingListState
import com.aliothmoon.maafw.aggregator.AggregatorChannel
import com.aliothmoon.maafw.aggregator.AggregatorFeedQuery
import com.aliothmoon.maafw.aggregator.AggregatorFeedResult
import com.aliothmoon.maafw.aggregator.AggregatorIdentitiesState
import com.aliothmoon.maafw.aggregator.AggregatorIdentityProfile
import com.aliothmoon.maafw.aggregator.AggregatorListingItem
import com.aliothmoon.maafw.aggregator.AggregatorMutationAction
import com.aliothmoon.maafw.aggregator.AggregatorMutationResult
import com.aliothmoon.maafw.aggregator.AggregatorMyPost
import com.aliothmoon.maafw.aggregator.AggregatorPublishDraft
import com.aliothmoon.maafw.aggregator.AggregatorPublishIdentity
import com.aliothmoon.maafw.aggregator.AggregatorShopCatalog
import com.aliothmoon.maafw.aggregator.AggregatorSource
import com.aliothmoon.maafw.aggregator.AggregatorSyncSource
import com.aliothmoon.maafw.aggregator.ConsignmentItemPublishInput
import com.aliothmoon.maafw.aggregator.CropPriceEntry
import com.aliothmoon.maafw.aggregator.FeaturedFlowerPublishInput
import com.aliothmoon.maafw.aggregator.OwnedPostTokenEntry
import com.aliothmoon.maafw.aggregator.PriceAlertEvaluation
import com.aliothmoon.maafw.aggregator.PriceAlertHit
import com.aliothmoon.maafw.aggregator.PriceAlertRule
import com.aliothmoon.maafw.aggregator.ScannedShopItem
import com.aliothmoon.maafw.aggregator.ShopCollectionBadgeState
import com.aliothmoon.maafw.aggregator.ShopItemScanResult
import com.aliothmoon.maafw.aggregator.ShopOffersTodayResult
import com.aliothmoon.maafw.aggregator.ShopPurchaseQuotaSnapshot
import com.aliothmoon.maafw.aggregator.ShopPurchaseQuotaStore
import com.aliothmoon.maafw.aggregator.ShopSellerPageResult
import com.aliothmoon.maafw.aggregator.ShoppingGapReason
import com.aliothmoon.maafw.aggregator.ShoppingListItem
import com.aliothmoon.maafw.aggregator.ShoppingListStore
import com.aliothmoon.maafw.aggregator.VegetablePricePublishInput
import com.aliothmoon.maafw.bazaar.MarketChannel
import com.aliothmoon.maafw.bazaar.MarketImportIdentity
import com.aliothmoon.maafw.bazaar.MarketImportPayload
import com.aliothmoon.maafw.bazaar.MarketImportSection
import com.aliothmoon.maafw.bazaar.MarketImportShopItem
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.LivingItem
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumSubCategoryRecord
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 聚合站五频道广场 ViewModel 定向单元测试（零网络、零 Robolectric）。
 *
 * 覆盖核心不变量：
 * 1. 多源区服切换与不支持频道自动回落；
 * 2. 列表拉取并发竞态防护（旧请求晚回严禁覆盖新频道或同步 UI 查询态）；
 * 3. 格连商店拼音检索与「只看未收集」筛选；
 * 4. 跨账号切换防串写（购物清单与菜价提醒按 `accountKey` 隔离）；
 * 5. 购物清单 `offersToday` 反查与菜价目标提醒默认关闭 + 手动核对；
 * 6. 分享图 OCR 与 `PetitShopItemScan` 仅预填发布草稿、绝不自动静默联网发布。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class AggregatorViewModelTest {

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    @Test
    fun staleFeedResponseCannotOverwriteNewerChannelOrSyncQuery() = runTest(testDispatcher) {
        val shopGate = CompletableDeferred<AggregatorFeedResult>()
        val vegGate = CompletableDeferred<AggregatorFeedResult>()
        val gateway = FakeAggregatorGateway(
            feedHandler = { query ->
                when (query.channel) {
                    AggregatorChannel.SHOP -> shopGate.await()
                    AggregatorChannel.VEGETABLE_PRICE -> vegGate.await()
                    else -> AggregatorFeedResult(channel = query.channel, source = query.source)
                }
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            initialSource = AggregatorSource.CN,
            initialChannel = AggregatorChannel.SHOP,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { 100_000L },
        )

        // 先发起 SHOP 拉取（挂起中），立即切至 VEGETABLE_PRICE 并键入同步检索词
        testScheduler.runCurrent()
        vm.selectSection(AggregatorTopSection.VEGETABLE_PRICE)
        vm.updateSearchQuery("xm")
        testScheduler.runCurrent()

        val vegItem = AggregatorListingItem(
            id = "veg-1",
            channel = AggregatorChannel.VEGETABLE_PRICE,
            starCode = "AB12CD34",
            cropPrices = listOf(CropPriceEntry(crop = "小麦", price = 22.0, pct = 83.0)),
        )
        vegGate.complete(
            AggregatorFeedResult(
                channel = AggregatorChannel.VEGETABLE_PRICE,
                source = AggregatorSource.CN,
                items = listOf(vegItem),
                total = 1,
                syncSource = AggregatorSyncSource.NETWORK_FRESH,
                fetchedAtMs = 100_000L,
            ),
        )
        advanceUntilIdle()

        // 此时旧 SHOP 请求姗姗来迟完成，严禁覆盖 VEGETABLE_PRICE 列表或抹掉同步搜索词
        shopGate.complete(
            AggregatorFeedResult(
                channel = AggregatorChannel.SHOP,
                source = AggregatorSource.CN,
                items = listOf(
                    AggregatorListingItem(id = "shop-stale", channel = AggregatorChannel.SHOP, itemName = "过期家具"),
                ),
                total = 1,
            ),
        )
        advanceUntilIdle()

        val state = vm.uiState.value
        assertEquals(AggregatorChannel.VEGETABLE_PRICE, state.activeChannel)
        assertEquals("xm", state.searchQuery)
        assertEquals(listOf("veg-1"), state.displayItems.map { it.id })
    }

    @Test
    fun switchSourceToGametaFallsBackFromUnsupportedChannel() = runTest(testDispatcher) {
        val gateway = FakeAggregatorGateway(
            feedHandler = { query ->
                AggregatorFeedResult(
                    channel = query.channel,
                    source = query.source,
                    items = emptyList(),
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            initialSource = AggregatorSource.CN,
            initialChannel = AggregatorChannel.FEATURED_FLOWER,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
        )
        advanceUntilIdle()
        assertEquals(AggregatorChannel.FEATURED_FLOWER, vm.uiState.value.activeChannel)
        assertFalse(AggregatorSource.GAMETA_ASIA.supportsChannel(AggregatorChannel.FEATURED_FLOWER))

        vm.switchSource(AggregatorSource.GAMETA_ASIA)
        advanceUntilIdle()

        val state = vm.uiState.value
        assertEquals(AggregatorSource.GAMETA_ASIA, state.source)
        assertFalse(state.source.isWritable)
        assertTrue(state.source.supportsChannel(state.activeChannel))
        assertEquals(AggregatorChannel.SHOP, state.activeChannel)
    }

    @Test
    fun shopChannelSupportsPinyinSearchAndUncollectedFilter() = runTest(testDispatcher) {
        val shopItems = listOf(
            AggregatorListingItem(
                id = "s1",
                channel = AggregatorChannel.SHOP,
                itemName = "蓝色格纹裤",
                price = 1200.0,
                starCode = "AB12CD34",
            ),
            AggregatorListingItem(
                id = "s2",
                channel = AggregatorChannel.SHOP,
                itemName = "向日葵盆栽",
                price = 800.0,
                starCode = "EF56GH78",
            ),
        )
        val album = AlbumProgressSnapshot(
            extendedCategories = mapOf(
                "clothing" to AlbumMajorCategoryRecord(
                    major = "clothing",
                    subCategories = mapOf(
                        "pants" to AlbumSubCategoryRecord(
                            subName = "下装",
                            collected = 1,
                            total = 10,
                            unlockedNames = listOf("蓝色格纹裤"),
                        ),
                    ),
                ),
            ),
        )
        val furnitureCatalog = LivingCatalog(
            id = LivingCatalogId.FURNITURE,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = listOf(
                LivingItem(id = 2001, name = "向日葵盆栽", catalogId = LivingCatalogId.FURNITURE, kind = "plant", glenn = 800),
            ),
        )
        val clothingCatalog = LivingCatalog(
            id = LivingCatalogId.CLOTHING,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = listOf(
                LivingItem(id = 3001, name = "蓝色格纹裤", catalogId = LivingCatalogId.CLOTHING, kind = "pants", glenn = 1200),
            ),
        )
        val catalog = AggregatorShopCatalog(
            entries = emptyMap(),
            furnitureCatalog = furnitureCatalog,
            clothingCatalog = clothingCatalog,
        )
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            feedHandler = { query ->
                AggregatorFeedResult(
                    channel = query.channel,
                    source = query.source,
                    items = shopItems,
                    total = shopItems.size,
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(album),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
        )
        advanceUntilIdle()

        assertEquals(2, vm.uiState.value.displayItems.size)
        // 拼音首字母过滤「向日葵盆栽」
        vm.updateSearchQuery("xrkpz")
        advanceUntilIdle()
        assertEquals(listOf("s2"), vm.uiState.value.displayItems.map { it.id })

        // 清空搜索并开启「只看未收集」：排除已收集的「蓝色格纹裤」
        vm.updateSearchQuery("")
        vm.toggleShopUncollectedOnly()
        advanceUntilIdle()
        assertEquals(listOf("s2"), vm.uiState.value.displayItems.map { it.id })
        assertTrue(vm.isShopItemCollected("蓝色格纹裤"))
        assertFalse(vm.isShopItemCollected("向日葵盆栽"))
        assertEquals(ShopCollectionBadgeState.COLLECTED, vm.shopItemCollectionState("蓝色格纹裤"))
        assertEquals(ShopCollectionBadgeState.UNCOLLECTED, vm.shopItemCollectionState("向日葵盆栽"))
        assertEquals(ShopCollectionBadgeState.NOT_TRACKABLE, vm.shopItemCollectionState("红雏菊种子"))
    }

    @Test
    fun accountSwitchIsolatesShoppingListAndPriceAlertsWithoutCrossWrite() = runTest(testDispatcher) {
        val accountFlow = MutableStateFlow(
            AccountRegistrySnapshot(
                activeAccountKey = "acct_alpha",
                accounts = listOf(
                    AccountProfileEntry(accountKey = "acct_alpha", slotNumber = 1, alias = "Alpha"),
                    AccountProfileEntry(accountKey = "acct_beta", slotNumber = 2, alias = "Beta"),
                ),
            ),
        )
        val gateway = FakeAggregatorGateway(
            offersResult = ShopOffersTodayResult(
                dayKey = "2027-01-01",
                checkedAtMs = 50_000L,
                offersByStarCode = mapOf("STAR1234" to setOf("向日葵盆栽")),
                sellersByItemName = mapOf("向日葵盆栽" to listOf("STAR1234")),
                failedItems = emptyList(),
            ),
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = accountFlow,
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        // 校验菜价提醒总开关默认关闭
        assertFalse(vm.uiState.value.priceAlerts.state.enabled)

        // Alpha 账号添加购物清单与提醒规则
        vm.addItemToShoppingList("向日葵盆栽", delta = 2)
        vm.upsertPriceAlertRule("小麦", 22, ruleEnabled = true)
        vm.checkShoppingOffersToday()
        advanceUntilIdle()

        assertEquals("acct_alpha", vm.uiState.value.shoppingList.accountKey)
        assertEquals(1, vm.uiState.value.shoppingList.state.items.size)
        assertEquals(listOf("STAR1234"), vm.uiState.value.shoppingList.offersResult?.sellersByItemName?.get("向日葵盆栽"))
        assertEquals(1, vm.uiState.value.priceAlerts.state.rules.size)

        // 切换到 Beta 账号：数据严格隔离且不串写 Alpha 的数据
        accountFlow.value = accountFlow.value.copy(activeAccountKey = "acct_beta")
        advanceUntilIdle()

        assertEquals("acct_beta", vm.uiState.value.activeAccountKey)
        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertNull(vm.uiState.value.shoppingList.offersResult)
        assertFalse(vm.uiState.value.priceAlerts.state.enabled)
        assertTrue(vm.uiState.value.priceAlerts.state.rules.isEmpty())
    }

    @Test
    fun ocrAndShopScanPrefillDraftWithoutSilentAutoPublish() = runTest(testDispatcher) {
        val gateway = FakeAggregatorGateway()
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        // 1. 收到 C++ PetitShopItemScan 扫描结果：仅提示待预览，零静默发布
        val scanResult = ShopItemScanResult(
            dayKey = "2027-01-01",
            items = listOf(
                ScannedShopItem(name = "蓝色格纹裤", tab = "fashion", price = 1200, soldOut = false),
                ScannedShopItem(name = "已售罄挂画", tab = "groceries", price = 500, soldOut = true),
            ),
            autoPublishDraft = true,
        )
        gateway.latestScanFlow.value = scanResult
        advanceUntilIdle()
        assertEquals(0, gateway.publishShopCalls)
        assertNotNull(vm.uiState.value.pendingScanResult)

        // 用户点击「预览并发布草稿」仅打开发布弹窗并预填未售罄物品，仍零静默发布
        vm.reviewPendingShopScanDraft()
        advanceUntilIdle()
        assertEquals(0, gateway.publishShopCalls)
        assertTrue(vm.uiState.value.publishState.open)
        assertTrue(vm.uiState.value.publishState.shopNamesText.contains("蓝色格纹裤"))
        assertFalse(vm.uiState.value.publishState.shopNamesText.contains("已售罄挂画"))

        // 2. 分享图离线 OCR 结果应用到发布草稿：同样严禁自动静默发布
        vm.dismissPublishDialog()
        vm.applyParsedOcrPayloadForTest(
            channel = MarketChannel.SHOP,
            payload = MarketImportPayload(
                identity = MarketImportIdentity(starCode = "AB12CD34", nickname = "TestPlayer", uid = "123456789"),
                shop = MarketImportSection(
                    items = listOf(MarketImportShopItem(name = "向日葵盆栽")),
                ),
            ),
        )
        vm.applyOcrResultToPublishDraft()
        advanceUntilIdle()
        assertEquals(0, gateway.publishShopCalls)
        assertTrue(vm.uiState.value.publishState.open)
        assertEquals("AB12CD34", vm.uiState.value.publishState.identity.starCode)
        assertTrue(vm.uiState.value.publishState.shopNamesText.contains("向日葵盆栽"))

        // 3. 只有用户显式点击「确认发布」后才发起上传
        vm.submitPublish()
        advanceUntilIdle()
        assertEquals(1, gateway.publishShopCalls)
        assertFalse(vm.uiState.value.publishState.open)
    }

    @Test
    fun priceAlertsManualCheckEvaluatesHitsWithMasterOff() = runTest(testDispatcher) {
        val vegListing = AggregatorListingItem(
            id = "veg-high",
            channel = AggregatorChannel.VEGETABLE_PRICE,
            starCode = "HI99JK88",
            authorName = "Farmer",
            cropPrices = listOf(CropPriceEntry(crop = "小麦", price = 24.0, pct = 100.0)),
        )
        val gateway = FakeAggregatorGateway(
            feedHandler = { query ->
                AggregatorFeedResult(
                    channel = query.channel,
                    source = query.source,
                    items = listOf(vegListing),
                    total = 1,
                    windowKey = "2027-01-01",
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        assertFalse(vm.uiState.value.priceAlerts.state.enabled)
        vm.upsertPriceAlertRule("小麦", 22, ruleEnabled = true)
        advanceUntilIdle()

        vm.checkPriceAlertsNow()
        advanceUntilIdle()

        val alertUi = vm.uiState.value.priceAlerts
        assertFalse(alertUi.checking)
        assertTrue(alertUi.checkedWithMasterOff)
        assertEquals(1, alertUi.lastHits.size)
        assertEquals("HI99JK88", alertUi.lastHits.first().starCode)
    }

    @Test
    fun switchSourceCancelsInFlightOffersPriceCheckAndSellersWithoutStaleWriteOrNotice() = runTest(testDispatcher) {
        val offersGate = CompletableDeferred<ShopOffersTodayResult>()
        val priceGate = CompletableDeferred<AggregatorFeedResult>()
        val sellersGate = CompletableDeferred<ShopSellerPageResult>()
        val gateway = FakeAggregatorGateway(
            feedHandler = { query ->
                if (query.channel == AggregatorChannel.VEGETABLE_PRICE && query.source == AggregatorSource.CN) {
                    priceGate.await()
                } else {
                    AggregatorFeedResult(channel = query.channel, source = query.source)
                }
            },
            offersHandler = { _, _ -> offersGate.await() },
            sellersHandler = { itemName, _ -> sellersGate.await().copy(itemName = itemName) },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            initialSource = AggregatorSource.CN,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("向日葵盆栽", delta = 1)
        vm.upsertPriceAlertRule("小麦", 22, ruleEnabled = true)
        advanceUntilIdle()
        vm.clearNotice()

        vm.checkShoppingOffersToday()
        vm.checkPriceAlertsNow()
        vm.openShopSellers(
            AggregatorListingItem(id = "s-1", channel = AggregatorChannel.SHOP, itemName = "向日葵盆栽", starCode = "AA11BB22"),
        )
        testScheduler.runCurrent()

        assertTrue(vm.uiState.value.shoppingList.checkingOffers)
        assertTrue(vm.uiState.value.priceAlerts.checking)
        assertNotNull(vm.uiState.value.sellersDialog)

        // 切换数据源：在途查询必须取消并复位 loading 状态
        vm.switchSource(AggregatorSource.GAMETA_ASIA)
        testScheduler.runCurrent()
        assertFalse(vm.uiState.value.shoppingList.checkingOffers)
        assertFalse(vm.uiState.value.priceAlerts.checking)
        assertNull(vm.uiState.value.sellersDialog)

        // 晚到的旧源响应严禁污染新源状态或弹出错误通知
        offersGate.complete(
            ShopOffersTodayResult(
                dayKey = "2027-01-01",
                checkedAtMs = 99_000L,
                offersByStarCode = mapOf("CN112233" to setOf("向日葵盆栽")),
                sellersByItemName = mapOf("向日葵盆栽" to listOf("CN112233")),
                failedItems = emptyList(),
            ),
        )
        priceGate.complete(
            AggregatorFeedResult(
                channel = AggregatorChannel.VEGETABLE_PRICE,
                source = AggregatorSource.CN,
                items = listOf(
                    AggregatorListingItem(
                        id = "v-stale",
                        channel = AggregatorChannel.VEGETABLE_PRICE,
                        starCode = "CN998877",
                        cropPrices = listOf(CropPriceEntry(crop = "小麦", price = 24.0)),
                    ),
                ),
            ),
        )
        sellersGate.complete(
            ShopSellerPageResult(
                itemName = "向日葵盆栽",
                sellers = listOf(AggregatorListingItem(id = "seller-stale", channel = AggregatorChannel.SHOP, starCode = "CN001122")),
                total = 1,
            ),
        )
        advanceUntilIdle()

        val state = vm.uiState.value
        assertEquals(AggregatorSource.GAMETA_ASIA, state.source)
        assertFalse(state.shoppingList.checkingOffers)
        assertNull(state.shoppingList.offersResult)
        assertFalse(state.priceAlerts.checking)
        assertTrue(state.priceAlerts.lastHits.isEmpty())
        assertNull(state.sellersDialog)
        assertNull(state.notice)
    }

    @Test
    fun accountSwitchCancelsInFlightPriceCheckWithoutStaleNotice() = runTest(testDispatcher) {
        val priceGate = CompletableDeferred<AggregatorFeedResult>()
        val accountFlow = MutableStateFlow(AccountRegistrySnapshot(activeAccountKey = "acct_alpha"))
        val gateway = FakeAggregatorGateway(
            feedHandler = { priceGate.await() },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = accountFlow,
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.upsertPriceAlertRule("小麦", 22, ruleEnabled = true)
        advanceUntilIdle()
        vm.clearNotice()

        vm.checkPriceAlertsNow()
        testScheduler.runCurrent()
        assertTrue(vm.uiState.value.priceAlerts.checking)

        accountFlow.value = AccountRegistrySnapshot(activeAccountKey = "acct_beta")
        advanceUntilIdle()
        assertFalse(vm.uiState.value.priceAlerts.checking)

        priceGate.complete(
            AggregatorFeedResult(
                channel = AggregatorChannel.VEGETABLE_PRICE,
                source = AggregatorSource.CN,
                items = listOf(
                    AggregatorListingItem(
                        id = "v-alpha",
                        channel = AggregatorChannel.VEGETABLE_PRICE,
                        starCode = "AA11BB22",
                        cropPrices = listOf(CropPriceEntry(crop = "小麦", price = 25.0)),
                    ),
                ),
            ),
        )
        advanceUntilIdle()

        assertEquals("acct_beta", vm.uiState.value.activeAccountKey)
        assertTrue(vm.uiState.value.priceAlerts.lastHits.isEmpty())
        assertNull(vm.uiState.value.notice)
    }

    @Test
    fun patchItemLikesMatchesBothChannelAndItemId() {
        val items = listOf(
            AggregatorListingItem(id = "42", channel = AggregatorChannel.SHOP, itemName = "木椅", likes = 3),
            AggregatorListingItem(id = "42", channel = AggregatorChannel.CONSIGNMENT, itemName = "木椅", likes = 7),
        )
        val patched = AggregatorViewModel.patchItemLikes(items, AggregatorChannel.CONSIGNMENT, "42", +1)
        assertEquals(3, patched[0].likes)
        assertEquals(8, patched[1].likes)
    }

    @Test
    fun allSoldOutScanResultDoesNotShowPendingDraftBanner() = runTest(testDispatcher) {
        val gateway = FakeAggregatorGateway()
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        gateway.latestScanFlow.value = ShopItemScanResult(
            dayKey = "2027-01-01",
            items = listOf(
                ScannedShopItem(name = "已售罄沙发", tab = "fashion", price = 2400, soldOut = true),
            ),
            autoPublishDraft = true,
        )
        advanceUntilIdle()

        assertNull(vm.uiState.value.pendingScanResult)
    }

    @Test
    fun runShareImageOcrCancelsPreviousInFlightJob() = runTest(testDispatcher) {
        val gateway = FakeAggregatorGateway()
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        var firstCopyCalled = 0
        var secondCopyCalled = 0
        val dummyEngine = OfflineOcrEngine(
            piRootProvider = { java.io.File(".") },
            cacheDirProvider = { java.io.File(".") },
        )

        vm.openOcrImportDialog(MarketChannel.SHOP)
        vm.runShareImageOcr(
            copyImage = {
                firstCopyCalled += 1
                null
            },
            imageReadErrorMessage = "err-1",
            ocrEngine = dummyEngine,
        )
        // 未调度首个任务前立即重入第二次 OCR：首个任务应被 ocrJob?.cancel() 取消，永不执行拷贝
        vm.runShareImageOcr(
            copyImage = {
                secondCopyCalled += 1
                null
            },
            imageReadErrorMessage = "err-2",
            ocrEngine = dummyEngine,
        )
        advanceUntilIdle()

        assertEquals(0, firstCopyCalled)
        assertEquals(1, secondCopyCalled)
        assertEquals("err-2", vm.uiState.value.ocrState.engineError)
    }

    @Test
    fun pr1933_shoppingRoutePlansStopsSkipsRestoresAndReplansOnQuotaChangeWithoutRefetch() = runTest(testDispatcher) {
        val fixedNowMs = 1_767_254_400_000L // 2026-01-01 16:00 UTC+8 -> dayKey 2026-01-01
        val catalog = AggregatorShopCatalog.fromJson(
            """
            {
              "博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"],
              "红雏菊种子": ["种子", "", "", "红色", "", "", "白色"]
            }
            """.trimIndent(),
        )
        var offersCalls = 0
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            offersHandler = { names, _ ->
                offersCalls += 1
                ShopOffersTodayResult(
                    dayKey = "2026-01-01",
                    checkedAtMs = fixedNowMs,
                    offersByStarCode = linkedMapOf(
                        "SHOP1111" to setOf("博古通今椅", "红雏菊种子"),
                        "SHOP2222" to setOf("博古通今椅"),
                    ),
                    sellersByItemName = linkedMapOf(
                        "博古通今椅" to listOf("SHOP1111", "SHOP2222"),
                        "红雏菊种子" to listOf("SHOP1111"),
                    ),
                    failedItems = emptyList(),
                    queriedNames = names.associateBy { ShoppingListStore.normalizeItemName(it) },
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { fixedNowMs },
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("博古通今椅", delta = 2, catalogCategory = "家具")
        vm.addItemToShoppingList("红雏菊种子", delta = 3, catalogCategory = "种子")
        advanceUntilIdle()

        vm.checkShoppingOffersToday()
        advanceUntilIdle()

        val initialPlan = vm.uiState.value.shoppingList.routePlan
        assertNotNull(initialPlan)
        assertEquals(1, offersCalls)
        assertEquals(listOf("SHOP1111"), initialPlan!!.stops.map { it.starCode })
        assertEquals(5, initialPlan.pieces)
        assertEquals(2, initialPlan.charged)

        // 跳过 SHOP1111：自动改推 SHOP2222 买家具，红雏菊种子记入 SKIPPED，且不重新联网
        vm.skipShoppingStop("SHOP1111")
        advanceUntilIdle()
        val skippedPlan = vm.uiState.value.shoppingList.routePlan!!
        assertEquals(1, offersCalls)
        assertEquals(listOf("SHOP2222"), skippedPlan.stops.map { it.starCode })
        assertEquals(ShoppingGapReason.SKIPPED, skippedPlan.rows["红雏菊种子"]?.reason)

        // 恢复跳过店铺回到 SHOP1111
        vm.restoreSkippedShoppingStops()
        advanceUntilIdle()
        assertEquals(listOf("SHOP1111"), vm.uiState.value.shoppingList.routePlan!!.stops.map { it.starCode })

        // 将今日剩余家具/服饰额度调为 1：无需重发网络即重算为 1 椅 + 3 种子，剩余 1 椅标 OVER_LIMIT
        vm.setShopPurchaseQuotaLeft(1)
        advanceUntilIdle()
        val cappedPlan = vm.uiState.value.shoppingList.routePlan!!
        assertEquals(1, offersCalls)
        assertEquals(1, vm.uiState.value.shoppingList.quotaLeft)
        assertEquals(4, cappedPlan.pieces)
        assertEquals(1, cappedPlan.charged)
        assertEquals(ShoppingGapReason.OVER_LIMIT, cappedPlan.rows["博古通今椅"]?.reason)
        assertEquals(1, cappedPlan.rows["博古通今椅"]?.missing)
    }

    @Test
    fun pr1933_buyShoppingStopDeductsAndUndoesThenRebuysCleanly() = runTest(testDispatcher) {
        val fixedNowMs = 1_767_254_400_000L // 2026-01-01
        val catalog = AggregatorShopCatalog.fromJson(
            """
            {
              "博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"],
              "红雏菊种子": ["种子", "", "", "红色", "", "", "白色"]
            }
            """.trimIndent(),
        )
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            offersHandler = { names, _ ->
                ShopOffersTodayResult(
                    dayKey = "2026-01-01",
                    checkedAtMs = fixedNowMs,
                    offersByStarCode = linkedMapOf("SHOP1111" to setOf("博古通今椅", "红雏菊种子")),
                    sellersByItemName = linkedMapOf(
                        "博古通今椅" to listOf("SHOP1111"),
                        "红雏菊种子" to listOf("SHOP1111"),
                    ),
                    failedItems = emptyList(),
                    queriedNames = names.associateBy { ShoppingListStore.normalizeItemName(it) },
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { fixedNowMs },
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("博古通今椅", delta = 2, catalogCategory = "家具")
        vm.addItemToShoppingList("红雏菊种子", delta = 3, catalogCategory = "种子")
        vm.setShopPurchaseQuotaLeft(3)
        vm.checkShoppingOffersToday()
        advanceUntilIdle()

        val stop = vm.uiState.value.shoppingList.routePlan!!.stops.single()
        vm.buyShoppingStop(stop)
        advanceUntilIdle()

        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertEquals(1, vm.uiState.value.shoppingList.quotaLeft)
        assertNotNull(vm.uiState.value.shoppingList.lastReceipt)
        assertEquals(5, vm.uiState.value.shoppingList.lastReceipt!!.pieces)
        assertEquals(2, vm.uiState.value.shoppingList.lastReceipt!!.charged)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)

        // 原位撤销：恢复清单与 3 件额度，清空 receipt
        vm.undoLastShoppingStop()
        advanceUntilIdle()

        assertEquals(2, vm.uiState.value.shoppingList.state.items.size)
        assertEquals(3, vm.uiState.value.shoppingList.quotaLeft)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)

        // 撤销后可再次无冲突购买（校验额度修订号同步刷新）
        val stopAfterUndo = vm.uiState.value.shoppingList.routePlan!!.stops.single()
        vm.buyShoppingStop(stopAfterUndo)
        advanceUntilIdle()
        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertEquals(1, vm.uiState.value.shoppingList.quotaLeft)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)
    }

    @Test
    fun pr1933_accountAndSourceSwitchClearRouteAndReceiptWithoutCrossWrite() = runTest(testDispatcher) {
        val fixedNowMs = 1_767_254_400_000L // 2026-01-01
        val accountFlow = MutableStateFlow(AccountRegistrySnapshot(activeAccountKey = "acct_alpha"))
        val catalog = AggregatorShopCatalog.fromJson(
            """{"博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"]}""",
        )
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            offersHandler = { names, _ ->
                ShopOffersTodayResult(
                    dayKey = "2026-01-01",
                    checkedAtMs = fixedNowMs,
                    offersByStarCode = linkedMapOf("SHOP1111" to setOf("博古通今椅")),
                    sellersByItemName = linkedMapOf("博古通今椅" to listOf("SHOP1111")),
                    failedItems = emptyList(),
                    queriedNames = names.associateBy { ShoppingListStore.normalizeItemName(it) },
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = accountFlow,
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { fixedNowMs },
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("博古通今椅", delta = 1, catalogCategory = "家具")
        vm.checkShoppingOffersToday()
        advanceUntilIdle()
        vm.buyShoppingStop(vm.uiState.value.shoppingList.routePlan!!.stops.single())
        advanceUntilIdle()
        assertNotNull(vm.uiState.value.shoppingList.lastReceipt)
        assertEquals(4, vm.uiState.value.shoppingList.quotaLeft)

        // 切源清空路线与撤销凭据，保留额度
        vm.switchSource(AggregatorSource.GAMETA_ASIA)
        advanceUntilIdle()
        assertNull(vm.uiState.value.shoppingList.routePlan)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)

        // 切账号后隔离额度（新账号仍为 5 件默认额度）
        accountFlow.value = AccountRegistrySnapshot(activeAccountKey = "acct_beta")
        advanceUntilIdle()
        assertEquals("acct_beta", vm.uiState.value.shoppingList.accountKey)
        assertEquals(5, vm.uiState.value.shoppingList.quotaLeft)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)
    }

    @Test
    fun pr1933_rapidDoubleClickBuyAndUndoAreSerializedWithoutClobberingReceiptOrConflict() = runTest(testDispatcher) {
        val fixedNowMs = 1_767_254_400_000L // 2026-01-01
        val catalog = AggregatorShopCatalog.fromJson(
            """
            {
              "博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"],
              "红雏菊种子": ["种子", "", "", "红色", "", "", "白色"]
            }
            """.trimIndent(),
        )
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            offersHandler = { names, _ ->
                ShopOffersTodayResult(
                    dayKey = "2026-01-01",
                    checkedAtMs = fixedNowMs,
                    offersByStarCode = linkedMapOf("SHOP1111" to setOf("博古通今椅", "红雏菊种子")),
                    sellersByItemName = linkedMapOf(
                        "博古通今椅" to listOf("SHOP1111"),
                        "红雏菊种子" to listOf("SHOP1111"),
                    ),
                    failedItems = emptyList(),
                    queriedNames = names.associateBy { ShoppingListStore.normalizeItemName(it) },
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot()),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { fixedNowMs },
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("博古通今椅", delta = 2, catalogCategory = "家具")
        vm.addItemToShoppingList("红雏菊种子", delta = 3, catalogCategory = "种子")
        vm.checkShoppingOffersToday()
        advanceUntilIdle()

        val stop = vm.uiState.value.shoppingList.routePlan!!.stops.single()
        // 连续双击「买好了」：只执行一次，不覆盖 lastReceipt，也不误弹 routeConflict
        vm.buyShoppingStop(stop)
        vm.buyShoppingStop(stop)
        advanceUntilIdle()

        assertEquals(1, gateway.replaceShoppingBatchCalls)
        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertEquals(3, vm.uiState.value.shoppingList.quotaLeft)
        assertNotNull(vm.uiState.value.shoppingList.lastReceipt)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)

        // 连续双击「撤销」：只执行一次，干净恢复清单与 5 件额度，不误弹 routeConflict
        vm.undoLastShoppingStop()
        vm.undoLastShoppingStop()
        advanceUntilIdle()

        assertEquals(2, gateway.replaceShoppingBatchCalls)
        assertEquals(2, vm.uiState.value.shoppingList.state.items.size)
        assertEquals(5, vm.uiState.value.shoppingList.quotaLeft)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)

        // 「买好了」后紧接调整额度：Mutex 串行化，不竞态覆盖额度
        val stopAgain = vm.uiState.value.shoppingList.routePlan!!.stops.single()
        vm.buyShoppingStop(stopAgain)
        vm.setShopPurchaseQuotaLeft(1)
        advanceUntilIdle()
        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertEquals(1, vm.uiState.value.shoppingList.quotaLeft)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)
    }

    @Test
    fun pr1933_failedUndoAfterMidFlightSourceSwitchDoesNotPolluteNewContextAndRestoreFailureRollsBack() = runTest(testDispatcher) {
        val fixedNowMs = 1_767_254_400_000L // 2026-01-01
        val catalog = AggregatorShopCatalog.fromJson(
            """{"博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"]}""",
        )
        val gateway = FakeAggregatorGateway(
            shopCatalog = catalog,
            offersHandler = { names, _ ->
                ShopOffersTodayResult(
                    dayKey = "2026-01-01",
                    checkedAtMs = fixedNowMs,
                    offersByStarCode = linkedMapOf("SHOP1111" to setOf("博古通今椅")),
                    sellersByItemName = linkedMapOf("博古通今椅" to listOf("SHOP1111")),
                    failedItems = emptyList(),
                    queriedNames = names.associateBy { ShoppingListStore.normalizeItemName(it) },
                )
            },
        )
        val vm = AggregatorViewModel(
            gateway = gateway,
            accountRegistryFlow = MutableStateFlow(AccountRegistrySnapshot(activeAccountKey = "acct_alpha")),
            albumStateFlow = MutableStateFlow(AlbumProgressSnapshot.EMPTY),
            ioDispatcher = testDispatcher,
            computeDispatcher = testDispatcher,
            clock = { fixedNowMs },
            autoLoadInitialFeed = false,
        )
        advanceUntilIdle()

        vm.addItemToShoppingList("博古通今椅", delta = 2, catalogCategory = "家具")
        vm.checkShoppingOffersToday()
        advanceUntilIdle()
        vm.buyShoppingStop(vm.uiState.value.shoppingList.routePlan!!.stops.single())
        advanceUntilIdle()
        assertNotNull(vm.uiState.value.shoppingList.lastReceipt)
        assertEquals(3, vm.uiState.value.shoppingList.quotaLeft)

        // 场景 A：撤销飞行中切换区服 -> 失败 else 分支绝不能向新上下文写入 routeConflict = true
        gateway.onLoadQuotaHook = {
            gateway.onLoadQuotaHook = null
            vm.switchSource(AggregatorSource.GAMETA_ASIA)
        }
        vm.undoLastShoppingStop()
        advanceUntilIdle()
        assertEquals(AggregatorSource.GAMETA_ASIA, vm.uiState.value.source)
        assertFalse(vm.uiState.value.shoppingList.routeConflict)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)

        // 场景 B：同账号同区服下 restoreShopPurchaseQuota 失败 -> 回滚清单且正确上报 routeConflict = true
        vm.switchSource(AggregatorSource.CN)
        advanceUntilIdle()
        vm.addItemToShoppingList("博古通今椅", delta = 1, catalogCategory = "家具")
        vm.checkShoppingOffersToday()
        advanceUntilIdle()
        vm.buyShoppingStop(vm.uiState.value.shoppingList.routePlan!!.stops.single())
        advanceUntilIdle()
        assertTrue(vm.uiState.value.shoppingList.state.items.isEmpty())
        assertEquals(2, vm.uiState.value.shoppingList.quotaLeft)

        gateway.forceRestoreQuotaFail = true
        vm.undoLastShoppingStop()
        advanceUntilIdle()
        assertTrue(vm.uiState.value.shoppingList.routeConflict)
        assertNull(vm.uiState.value.shoppingList.lastReceipt)
        assertTrue(gateway.loadShoppingList("acct_alpha").items.isEmpty())
        assertEquals(2, vm.uiState.value.shoppingList.quotaLeft)
    }

    private class FakeAggregatorGateway(
        private val shopCatalog: AggregatorShopCatalog = AggregatorShopCatalog.EMPTY,
        private val feedHandler: suspend (AggregatorFeedQuery) -> AggregatorFeedResult = { query ->
            AggregatorFeedResult(channel = query.channel, source = query.source)
        },
        private val offersResult: ShopOffersTodayResult = ShopOffersTodayResult(
            dayKey = "2027-01-01",
            checkedAtMs = 0L,
            offersByStarCode = emptyMap(),
            sellersByItemName = emptyMap(),
            failedItems = emptyList(),
        ),
        private val offersHandler: (suspend (List<String>, AggregatorSource) -> ShopOffersTodayResult)? = null,
        private val sellersHandler: (suspend (String, AggregatorSource) -> ShopSellerPageResult)? = null,
    ) : AggregatorGateway {
        override val identitiesFlow = MutableStateFlow(AggregatorIdentitiesState())
        override val likesFlow = MutableStateFlow<Set<String>>(emptySet())
        override val draftsFlow = MutableStateFlow<Map<AggregatorChannel, AggregatorPublishDraft>>(emptyMap())
        override val latestScanFlow = MutableStateFlow<ShopItemScanResult?>(null)
        override val pendingScanDraftFlow: SharedFlow<AggregatorPublishDraft.Shop> = MutableSharedFlow(extraBufferCapacity = 4)

        var publishShopCalls: Int = 0
        var replaceShoppingBatchCalls: Int = 0
        var forceRestoreQuotaFail: Boolean = false
        var onLoadQuotaHook: (() -> Unit)? = null
        private val shoppingByAccount = LinkedHashMap<String, AccountShoppingListState>()
        private val quotaStore = ShopPurchaseQuotaStore()
        private val alertsByAccount = LinkedHashMap<String, AccountPriceAlertState>()
        private val ownerTokens = LinkedHashMap<AggregatorChannel, MutableMap<String, String>>()

        override suspend fun loadShopCatalog(): AggregatorShopCatalog = shopCatalog

        override suspend fun fetchFeed(query: AggregatorFeedQuery): AggregatorFeedResult = feedHandler(query)

        override suspend fun fetchShopSellers(
            itemName: String,
            offset: Int,
            limit: Int,
            source: AggregatorSource,
            forceRefresh: Boolean,
        ): ShopSellerPageResult = sellersHandler?.invoke(itemName, source) ?: ShopSellerPageResult(itemName = itemName)

        override suspend fun fetchMyPosts(
            ownerTokens: Map<AggregatorChannel, Map<String, String>>,
            source: AggregatorSource,
        ): Result<List<AggregatorMyPost>> = Result.success(emptyList())

        override suspend fun publishShopItems(
            identity: AggregatorPublishIdentity,
            itemNames: List<String>,
            clientToken: String,
        ): AggregatorMutationResult {
            publishShopCalls += 1
            return AggregatorMutationResult(
                ok = true,
                action = AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH,
                createdIds = listOf("post-shop-$publishShopCalls"),
            )
        }

        override suspend fun publishVegetablePrice(
            input: VegetablePricePublishInput,
            clientToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.CREATE_VEGETABLE_PRICE,
        )

        override suspend fun publishFeaturedFlowers(
            items: List<FeaturedFlowerPublishInput>,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.CREATE_FEATURED_FLOWERS,
        )

        override suspend fun publishConsignmentItems(
            identity: AggregatorPublishIdentity,
            items: List<ConsignmentItemPublishInput>,
            clientToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH,
        )

        override suspend fun publishWantedItem(
            identity: AggregatorPublishIdentity,
            itemName: String,
            itemCount: Int,
            miyoushePost: String,
            clientToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.CREATE_WANTED_ITEM,
        )

        override suspend fun delistPost(
            channel: AggregatorChannel,
            postId: String,
            ownerToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = channel.delistAction() ?: AggregatorMutationAction.CLOSE_SHOP_ITEM,
        )

        override suspend fun markConsignmentSoldOut(
            itemId: String,
            clientToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.MARK_CONSIGNMENT_SOLD_OUT,
        )

        override suspend fun likeItem(
            channel: AggregatorChannel,
            itemId: String,
            likerToken: String,
        ): AggregatorMutationResult = AggregatorMutationResult(
            ok = true,
            action = AggregatorMutationAction.LIKE_ITEM,
        )

        override suspend fun offersToday(
            itemNames: List<String>,
            source: AggregatorSource,
            onProgress: (done: Int, total: Int) -> Unit,
        ): ShopOffersTodayResult {
            val res = offersHandler?.invoke(itemNames, source) ?: offersResult
            onProgress(itemNames.size, itemNames.size)
            return res
        }

        override fun getOrCreateClientToken(): String = "test-client-token"

        override fun defaultPublishIdentity(): AggregatorPublishIdentity =
            identitiesFlow.value.defaultIdentity()

        override fun upsertIdentity(profile: AggregatorIdentityProfile, setAsDefault: Boolean): Boolean {
            val nextProfiles = identitiesFlow.value.profiles.filterNot { it.id == profile.id } + profile
            val nextDefault = if (setAsDefault || identitiesFlow.value.defaultId == null) profile.id else identitiesFlow.value.defaultId
            identitiesFlow.value = AggregatorIdentitiesState(nextProfiles, nextDefault)
            return true
        }

        override fun removeIdentity(profileId: String): Boolean {
            val next = identitiesFlow.value.profiles.filterNot { it.id == profileId }
            identitiesFlow.value = AggregatorIdentitiesState(next, next.firstOrNull()?.id)
            return true
        }

        override fun setDefaultIdentity(profileId: String?): Boolean {
            identitiesFlow.value = identitiesFlow.value.copy(defaultId = profileId)
            return true
        }

        override fun recordOwnerTokens(
            channel: AggregatorChannel,
            entries: List<OwnedPostTokenEntry>,
            nowMs: Long,
        ): Boolean {
            val bucket = ownerTokens.getOrPut(channel) { LinkedHashMap() }
            entries.forEach { bucket[it.id] = it.ownerToken }
            return true
        }

        override fun removeOwnerToken(channel: AggregatorChannel, postId: String): Boolean {
            ownerTokens[channel]?.remove(postId)
            return true
        }

        override fun getAllOwnerTokens(nowMs: Long): Map<AggregatorChannel, Map<String, String>> =
            ownerTokens.mapValues { it.value.toMap() }

        override fun isLiked(channel: AggregatorChannel, itemId: String): Boolean =
            "${channel.wireId}:$itemId" in likesFlow.value

        override fun setLiked(channel: AggregatorChannel, itemId: String, liked: Boolean): Boolean {
            val key = "${channel.wireId}:$itemId"
            likesFlow.value = if (liked) likesFlow.value + key else likesFlow.value - key
            return true
        }

        override fun saveDraft(channel: AggregatorChannel, draft: AggregatorPublishDraft?): Boolean {
            draftsFlow.value = if (draft == null) draftsFlow.value - channel else draftsFlow.value + (channel to draft)
            return true
        }

        override fun clearDraft(channel: AggregatorChannel): Boolean {
            draftsFlow.value = draftsFlow.value - channel
            return true
        }

        override fun loadShoppingList(accountKey: String): AccountShoppingListState =
            shoppingByAccount[accountKey] ?: AccountShoppingListState()

        override fun addOrIncrementShoppingItem(
            accountKey: String,
            itemName: String,
            delta: Int,
            catalogCategory: String,
            catalogQuality: String,
        ): AccountShoppingListState {
            val cur = loadShoppingList(accountKey)
            val existing = cur.items.firstOrNull { it.itemName == itemName }
            val nextItems = if (existing == null) {
                cur.items + ShoppingListItem(itemName, delta.coerceAtLeast(1), catalogCategory, catalogQuality)
            } else {
                cur.items.map {
                    if (it.itemName == itemName) it.copy(quantity = (it.quantity + delta).coerceAtLeast(1)) else it
                }
            }
            val next = cur.copy(items = nextItems)
            shoppingByAccount[accountKey] = next
            return next
        }

        override fun setShoppingItemQuantity(
            accountKey: String,
            itemName: String,
            quantity: Int,
            catalogCategory: String,
            catalogQuality: String,
        ): AccountShoppingListState {
            if (quantity <= 0) return removeShoppingItem(accountKey, itemName)
            val cur = loadShoppingList(accountKey)
            val nextItems = cur.items.map {
                if (it.itemName == itemName) it.copy(quantity = quantity) else it
            }
            val next = cur.copy(items = nextItems)
            shoppingByAccount[accountKey] = next
            return next
        }

        override fun removeShoppingItem(accountKey: String, itemName: String): AccountShoppingListState {
            val cur = loadShoppingList(accountKey)
            val next = cur.copy(items = cur.items.filterNot { it.itemName == itemName })
            shoppingByAccount[accountKey] = next
            return next
        }

        override fun clearShoppingList(accountKey: String): Boolean {
            shoppingByAccount[accountKey] = AccountShoppingListState()
            return true
        }

        override fun replaceShoppingBatch(
            accountKey: String,
            expected: List<ShoppingListItem>,
            next: List<ShoppingListItem>,
        ): Boolean {
            replaceShoppingBatchCalls += 1
            val cur = loadShoppingList(accountKey)
            if (cur.items.size != expected.size) return false
            for (i in cur.items.indices) {
                val left = cur.items[i]
                val right = expected[i]
                if (ShoppingListStore.normalizeItemName(left.itemName) != ShoppingListStore.normalizeItemName(right.itemName) ||
                    left.quantity != right.quantity ||
                    left.catalogCategory.trim() != right.catalogCategory.trim() ||
                    left.catalogQuality.trim() != right.catalogQuality.trim()
                ) {
                    return false
                }
            }
            shoppingByAccount[accountKey] = cur.copy(items = next)
            return true
        }

        override fun loadShopPurchaseQuota(accountKey: String, dayKey: String): ShopPurchaseQuotaSnapshot {
            onLoadQuotaHook?.invoke()
            return quotaStore.snapshot(accountKey, dayKey)
        }

        override fun setShopPurchaseQuota(accountKey: String, dayKey: String, remaining: Int): ShopPurchaseQuotaSnapshot =
            quotaStore.setRemaining(accountKey, dayKey, remaining)

        override fun deductShopPurchaseQuota(accountKey: String, dayKey: String, amount: Int): ShopPurchaseQuotaSnapshot? =
            quotaStore.deduct(accountKey, dayKey, amount)

        override fun restoreShopPurchaseQuota(expected: ShopPurchaseQuotaSnapshot, addBack: Int): Boolean {
            if (forceRestoreQuotaFail) return false
            return quotaStore.restoreIfMatches(expected, addBack)
        }

        override fun loadPriceAlerts(accountKey: String): AccountPriceAlertState =
            alertsByAccount[accountKey] ?: AccountPriceAlertState(enabled = false)

        override fun setPriceAlertsMasterEnabled(accountKey: String, enabled: Boolean): AccountPriceAlertState {
            val next = loadPriceAlerts(accountKey).copy(enabled = enabled)
            alertsByAccount[accountKey] = next
            return next
        }

        override fun upsertPriceAlertRule(
            accountKey: String,
            crop: String,
            targetPrice: Int,
            ruleEnabled: Boolean,
        ): AccountPriceAlertState {
            val cur = loadPriceAlerts(accountKey)
            val nextRules = cur.rules.filterNot { it.crop == crop } + PriceAlertRule(crop, targetPrice, ruleEnabled)
            val next = cur.copy(rules = nextRules)
            alertsByAccount[accountKey] = next
            return next
        }

        override fun removePriceAlertRule(accountKey: String, crop: String): AccountPriceAlertState {
            val cur = loadPriceAlerts(accountKey)
            val next = cur.copy(rules = cur.rules.filterNot { it.crop == crop })
            alertsByAccount[accountKey] = next
            return next
        }

        override fun markPriceAlertsNotified(
            accountKey: String,
            dedupKeys: Collection<String>,
        ): AccountPriceAlertState {
            val cur = loadPriceAlerts(accountKey)
            val next = cur.copy(notifiedKeys = cur.notifiedKeys + dedupKeys)
            alertsByAccount[accountKey] = next
            return next
        }

        override fun evaluatePriceAlerts(
            accountKey: String,
            listings: List<AggregatorListingItem>,
            windowKey: String,
            respectMasterSwitch: Boolean,
            nowMs: Long,
        ): PriceAlertEvaluation {
            val state = loadPriceAlerts(accountKey)
            if (respectMasterSwitch && !state.enabled) {
                return PriceAlertEvaluation(emptyList(), emptyList())
            }
            val hits = ArrayList<PriceAlertHit>()
            for (rule in state.rules.filter { it.enabled }) {
                for (item in listings) {
                    val matched = item.cropPrices.firstOrNull { it.crop == rule.crop && it.priceInt >= rule.targetPrice }
                    if (matched != null) {
                        val dedupKey = "$windowKey:${rule.crop}:${item.id}:${matched.priceInt}"
                        if (dedupKey !in state.notifiedKeys) {
                            hits.add(
                                PriceAlertHit(
                                    crop = rule.crop,
                                    targetPrice = rule.targetPrice,
                                    matchedPrice = matched.priceInt,
                                    starCode = item.starCode,
                                    authorName = item.authorName,
                                    listingId = item.id,
                                    windowKey = windowKey,
                                    dedupKey = dedupKey,
                                ),
                            )
                        }
                    }
                }
            }
            return PriceAlertEvaluation(hits = hits, notifications = emptyList())
        }

        override fun consumeLatestScan(): ShopItemScanResult? {
            val cur = latestScanFlow.value
            latestScanFlow.value = null
            return cur
        }

        override fun buildScanDraft(
            result: ShopItemScanResult,
            identity: AggregatorPublishIdentity?,
            excludeSoldOut: Boolean,
            existingNamesRaw: String,
        ): AggregatorPublishDraft.Shop {
            val names = result.items
                .filter { !excludeSoldOut || !it.soldOut }
                .map { it.name.trim() }
                .filter { it.isNotEmpty() }
                .distinct()
                .joinToString("\n")
            return AggregatorPublishDraft.Shop(names = names, identity = identity)
        }
    }
}
