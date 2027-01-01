package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.LivingItem
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.stats.AlbumMajorCategoryRecord
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumSubCategoryRecord
import java.io.File
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ShoppingAndPriceAlertTest {

    private lateinit var tempDir: File
    private var nowMs: Long = 1_767_254_400_000L // 2026-01-01 16:00 UTC+8

    @Before
    fun setUp() {
        tempDir = Files.createTempDirectory("agg_shop_alert_test").toFile()
        AggregatorShopScanBridge.resetForTest()
    }

    @After
    fun tearDown() {
        AggregatorShopScanBridge.resetForTest()
        MaaDispatchers.resetForTest()
        tempDir.deleteRecursively()
    }

    @Test
    fun `shop catalog supports pinyin search facet filtering and uncollected check`() {
        val furniture = LivingCatalog(
            id = LivingCatalogId.FURNITURE,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = listOf(
                LivingItem(id = 1001, name = "博古通今椅", catalogId = LivingCatalogId.FURNITURE, kind = "chair", glenn = 1200),
                LivingItem(id = 1002, name = "庆祝开业沙发", catalogId = LivingCatalogId.FURNITURE, kind = "sofa", glenn = 2400),
            ),
        )
        val catalogJson = """
            {
              "博古通今椅": ["家具", "起居", "座椅", "蓝色", "布艺、木制", "", "紫色"],
              "庆祝开业沙发": ["家具", "起居", "座椅", "棕色", "纸制", "", "紫色"],
              "红雏菊种子": ["种子", "", "", "红色", "", "", "白色"]
            }
        """.trimIndent()
        val catalog = AggregatorShopCatalog.fromJson(catalogJson, furnitureCatalog = furniture)

        val snapshot = AlbumProgressSnapshot(
            extendedCategories = mapOf(
                "furniture" to AlbumMajorCategoryRecord(
                    major = "furniture",
                    subCategories = mapOf(
                        "living" to AlbumSubCategoryRecord(
                            subName = "living",
                            collected = 1,
                            total = 2,
                            unlockedNames = listOf("博古通今椅"),
                        ),
                    ),
                ),
            ),
        )

        assertTrue(catalog.isCollected("博古通今椅", snapshot))
        assertFalse(catalog.isUncollected("博古通今椅", snapshot))
        assertTrue(catalog.isUncollected("庆祝开业沙发", snapshot))
        // 种子不在家具/服饰图鉴中，不应被误判为「未收集」
        assertFalse(catalog.isUncollected("红雏菊种子", snapshot))

        val prebuiltIndex = PrebuiltShopCollectionIndex.fromAlbumSnapshot(snapshot)
        assertEquals(ShopCollectionBadgeState.COLLECTED, catalog.collectionState("博古通今椅", prebuiltIndex))
        assertEquals(ShopCollectionBadgeState.UNCOLLECTED, catalog.collectionState("庆祝开业沙发", prebuiltIndex))
        assertEquals(ShopCollectionBadgeState.NOT_TRACKABLE, catalog.collectionState("红雏菊种子", prebuiltIndex))
        assertEquals(ShopCollectionBadgeState.NOT_TRACKABLE, catalog.collectionState("未收录发型", prebuiltIndex))

        val listings = listOf(
            AggregatorListingItem(id = "1", channel = AggregatorChannel.SHOP, itemName = "博古通今椅", starCode = "AA11BB22"),
            AggregatorListingItem(id = "2", channel = AggregatorChannel.SHOP, itemName = "庆祝开业沙发", starCode = "CC33DD44"),
            AggregatorListingItem(id = "3", channel = AggregatorChannel.SHOP, itemName = "红雏菊种子", starCode = "EE55FF66"),
        )

        val pinyinFiltered = catalog.filterListings(listings, query = "qzky")
        assertEquals(listOf("庆祝开业沙发"), pinyinFiltered.map { it.itemName })

        val uncollectedOnly = catalog.filterListings(listings, onlyUncollected = true, albumSnapshot = snapshot)
        assertEquals(listOf("庆祝开业沙发"), uncollectedOnly.map { it.itemName })

        val facets = catalog.collectFacets(listings)
        assertTrue("家具" in facets.categories)
        assertTrue("蓝色" in facets.colors)
        val blueFilter = AggregatorShopFilters().toggle(ShopFilterGroup.COLORS, "蓝色", listings.map(catalog::enrichListing))
        assertEquals(listOf("博古通今椅"), catalog.filterListings(listings, filters = blueFilter).map { it.itemName })
    }

    @Test
    fun `shopping list isolates accounts with sha256 filenames and never leaks raw UID`() {
        val store = ShoppingListStore(rootDir = File(tempDir, "shopping"), clock = { nowMs })
        val uidA = "123456789"
        val uidB = "987654321"

        val stateA = store.addOrIncrement(uidA, "博古通今椅", delta = 2, catalogCategory = "家具")
        assertEquals(1, stateA.items.size)
        assertEquals(2, stateA.items[0].quantity)
        assertTrue(store.load(uidB).items.isEmpty())

        val fileA = store.fileForAccount(uidA)
        assertTrue(fileA.isFile)
        assertFalse("Filename must not contain plaintext UID", fileA.name.contains(uidA))
        assertFalse("File payload must not contain plaintext UID", fileA.readText(Charsets.UTF_8).contains(uidA))

        val updatedA = store.setQuantity(uidA, "博古通今椅", 0)
        assertTrue(updatedA.items.isEmpty())
    }

    @Test
    fun `price alert store defaults disabled and evaluates alerts with dedup when enabled`() {
        val store = PriceAlertStore(rootDir = File(tempDir, "alerts"), clock = { nowMs })
        val account = "555666777"

        val initial = store.load(account)
        assertFalse("Master switch must default to false", initial.enabled)
        assertTrue(initial.rules.isEmpty())

        store.upsertRule(account, "番茄", 45)
        val listings = listOf(
            AggregatorListingItem(
                id = "v-1",
                channel = AggregatorChannel.VEGETABLE_PRICE,
                starCode = "AB12CD34",
                authorName = "Farmer",
                cropPrices = listOf(CropPriceEntry("番茄", 47.0)),
                status = "active",
            ),
            AggregatorListingItem(
                id = "v-2",
                channel = AggregatorChannel.VEGETABLE_PRICE,
                starCode = "EF56GH78",
                cropPrices = listOf(CropPriceEntry("番茄", 48.0)),
                status = "closed",
            ),
        )

        // 总开关默认关闭：评估结果必须为空
        val whileDisabled = store.evaluatePriceAlerts(account, listings, windowKey = "2026-01-01#12")
        assertTrue(whileDisabled.hits.isEmpty())
        assertTrue(whileDisabled.notifications.isEmpty())

        // 显式开启后命中开放中的 47 碎钱番茄，忽略已关闭的 48 碎钱条目
        store.setMasterEnabled(account, true)
        val eval1 = store.evaluatePriceAlerts(account, listings, windowKey = "2026-01-01#12")
        assertEquals(1, eval1.hits.size)
        assertEquals(47, eval1.hits[0].matchedPrice)
        assertEquals("AB12CD34", eval1.hits[0].starCode)
        assertEquals(1, eval1.notifications.size)
        assertEquals(eval1.hits[0].dedupKey, eval1.notifications[0].dedupKey)

        // 标记已通知后，同一窗口不重复触发
        store.markNotified(account, eval1.hits.map { it.dedupKey })
        val eval2 = store.evaluatePriceAlerts(account, listings, windowKey = "2026-01-01#12")
        assertTrue(eval2.hits.isEmpty())

        // 文件名与正文绝不含明文 UID
        val alertFile = store.fileForAccount(account)
        assertFalse(alertFile.name.contains(account))
        assertFalse(alertFile.readText(Charsets.UTF_8).contains(account))
    }

    @Test
    fun `shop offers service aggregates open sellers today and circuit breaks on consecutive failures`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val requests = AtomicInteger(0)
        val client = AggregatorClient(
            transport = AggregatorHttpTransport { req ->
                requests.incrementAndGet()
                when (req.query["search"]) {
                    "蓝色格纹裤" -> AggregatorHttpResponse(
                        200,
                        """
                        {
                          "success": true,
                          "data": {
                            "items": [
                              {"id": "1", "item_name": "蓝色格纹裤", "star_code": "AA11BB22", "status": "active", "published_at": "2026-01-01 15:00:00"},
                              {"id": "2", "item_name": "蓝色格纹裤", "star_code": "CC33DD44", "status": "sold_out", "published_at": "2026-01-01 15:00:00"}
                            ],
                            "pagination": { "page": 1, "limit": 50, "total": 2, "totalPages": 1 }
                          }
                        }
                        """.trimIndent().toByteArray(),
                    )
                    else -> AggregatorHttpResponse(503)
                }
            },
            clock = { nowMs },
        )

        val service = ShopOffersService(client = client, clock = { nowMs })
        val progress = ArrayList<Pair<Int, Int>>()
        val result = service.offersToday(
            itemNames = listOf("蓝色格纹裤", "坏商品1", "坏商品2", "坏商品3"),
            onProgress = { d, t -> progress.add(d to t) },
        )

        assertEquals("2026-01-01", result.dayKey)
        assertEquals(listOf("AA11BB22"), result.sellersByItemName["蓝色格纹裤"])
        assertEquals(setOf("蓝色格纹裤"), result.offersByStarCode["AA11BB22"])
        assertEquals(listOf("坏商品1", "坏商品2", "坏商品3"), result.failedItems)
        // 第 1 项成功，第 2、3 项连续失败触发熔断（第 2 项触发退避后第 3 项直接失败，第 4 项被熔断不再发网）
        assertTrue(requests.get() <= 3)
        assertEquals(4, progress.size)
        assertEquals(4 to 4, progress.last())
    }

    @Test
    fun `shop scan bridge parses metric payload and builds local draft asynchronously without sold out items`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val identityStore = AggregatorIdentityStore(
            rootDir = File(tempDir, "scan_id"),
            clock = { nowMs },
            deferInitialLoad = true,
        )
        assertFalse("deferInitialLoad=true must not read disk during construction", identityStore.isLoaded)

        val providerInvocations = AtomicInteger(0)
        AggregatorShopScanBridge.initialize(
            identityStoreProvider = {
                providerInvocations.incrementAndGet()
                identityStore
            },
            ioScope = backgroundScope,
        )

        val rawJson = """
            {
              "event": "shop_item_scan_result",
              "phase": "shop_item_scan_result",
              "task": "PetitShopItemScan",
              "schema_version": 1,
              "day_key": "2026-01-01",
              "auto_publish_draft": true,
              "tabs_scanned": ["fashion", "garden"],
              "items": [
                {"name": "蓝色格纹裤", "tab": "fashion", "price": 1200, "sold_out": false},
                {"name": "已售罄椅子", "tab": "garden", "price": 800, "sold_out": true},
                {"name": "红雏菊种子", "tab": "garden", "price": 100, "sold_out": false}
              ],
              "truncated": false
            }
        """.trimIndent()

        AggregatorShopScanBridge.onMetric(
            ParsedMetricPayload(
                phase = AggregatorShopScanBridge.EVENT_SHOP_ITEM_SCAN_RESULT,
                rawJson = rawJson,
            ),
        )

        // 指标回调线程不得同步调用 identityStoreProvider 或同步读盘
        assertEquals(0, providerInvocations.get())
        assertFalse(identityStore.isLoaded)

        val scan = AggregatorShopScanBridge.latestScan.value
        assertNotNull(scan)
        assertEquals(3, scan?.items?.size)
        assertEquals(2, AggregatorShopScanBridge.publishableItemCount(scan!!))

        advanceUntilIdle()
        AggregatorShopScanBridge.awaitPendingDraftSavesForTest()

        assertEquals(1, providerInvocations.get())
        assertTrue(identityStore.isLoaded)
        val savedDraft = identityStore.getDraft(AggregatorChannel.SHOP) as? AggregatorPublishDraft.Shop
        assertNotNull(savedDraft)
        assertEquals("蓝色格纹裤\n红雏菊种子", savedDraft?.names)
        assertFalse(savedDraft!!.names.contains("已售罄椅子"))
        assertEquals(savedDraft, identityStore.drafts.value[AggregatorChannel.SHOP])
    }

    @Test
    fun `shop scan bridge suppresses banner and disk write when all items are sold out and preserves deferred drafts`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)

        val storeDir = File(tempDir, "deferred_id")
        // 预先落盘一份身份与已有商店草稿
        val seedStore = AggregatorIdentityStore(rootDir = storeDir, clock = { nowMs })
        seedStore.upsertIdentity(
            AggregatorIdentityProfile(id = "p1", label = "主号", starCode = "AB12CD34", authorName = "Meow"),
            setAsDefault = true,
        )
        seedStore.saveDraft(AggregatorChannel.SHOP, AggregatorPublishDraft.Shop(names = "旧草稿椅"))

        // 新建延迟加载实例：构造期不读盘；收到全售罄扫描不更新 latestScan 也不触发写盘
        val deferredStore = AggregatorIdentityStore(rootDir = storeDir, clock = { nowMs }, deferInitialLoad = true)
        assertFalse(deferredStore.isLoaded)
        AggregatorShopScanBridge.initialize(identityStoreProvider = { deferredStore }, ioScope = backgroundScope)

        val allSoldOutJson = """
            {
              "event": "shop_item_scan_result",
              "phase": "shop_item_scan_result",
              "schema_version": 1,
              "day_key": "2026-01-01",
              "auto_publish_draft": true,
              "items": [
                {"name": "已售罄椅子", "tab": "garden", "price": 800, "sold_out": true}
              ]
            }
        """.trimIndent()
        AggregatorShopScanBridge.onMetric(
            ParsedMetricPayload(
                phase = AggregatorShopScanBridge.EVENT_SHOP_ITEM_SCAN_RESULT,
                rawJson = allSoldOutJson,
            ),
        )
        advanceUntilIdle()
        assertNull(AggregatorShopScanBridge.latestScan.value)
        assertFalse("All-sold-out scan should not touch disk", deferredStore.isLoaded)

        // 随后收到有效商品扫描：后台 ensureLoaded() 先还原既有草稿与默认身份，再无损合并新商品
        val validJson = """
            {
              "event": "shop_item_scan_result",
              "phase": "shop_item_scan_result",
              "schema_version": 1,
              "day_key": "2026-01-01",
              "auto_publish_draft": true,
              "items": [
                {"name": "新上架灯", "tab": "fashion", "price": 600, "sold_out": false}
              ]
            }
        """.trimIndent()
        AggregatorShopScanBridge.onMetric(
            ParsedMetricPayload(
                phase = AggregatorShopScanBridge.EVENT_SHOP_ITEM_SCAN_RESULT,
                rawJson = validJson,
            ),
        )
        advanceUntilIdle()
        AggregatorShopScanBridge.awaitPendingDraftSavesForTest()

        assertTrue(deferredStore.isLoaded)
        assertEquals("AB12CD34", deferredStore.defaultPublishIdentity().starCode)
        val merged = deferredStore.drafts.value[AggregatorChannel.SHOP] as? AggregatorPublishDraft.Shop
        assertNotNull(merged)
        assertTrue(merged!!.names.contains("旧草稿椅"))
        assertTrue(merged.names.contains("新上架灯"))
    }
}
