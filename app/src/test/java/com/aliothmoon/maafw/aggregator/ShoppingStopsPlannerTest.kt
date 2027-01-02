package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.LivingItem
import java.io.File
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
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
class ShoppingStopsPlannerTest {

    private lateinit var tempDir: File
    private var nowMs: Long = 1_767_254_400_000L // 2026-01-01 16:00 UTC+8

    @Before
    fun setUp() {
        tempDir = Files.createTempDirectory("agg_stops_planner_test").toFile()
    }

    @After
    fun tearDown() {
        MaaDispatchers.resetForTest()
        tempDir.deleteRecursively()
    }

    private fun testCatalog(): AggregatorShopCatalog {
        val furniture = LivingCatalog(
            id = LivingCatalogId.FURNITURE,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = listOf(
                LivingItem(id = 1001, name = "博古通今椅", catalogId = LivingCatalogId.FURNITURE, kind = "chair", glenn = 1200),
                LivingItem(id = 1002, name = "仅图鉴收录茶几", catalogId = LivingCatalogId.FURNITURE, kind = "table", glenn = 1800),
            ),
        )
        val clothing = LivingCatalog(
            id = LivingCatalogId.CLOTHING,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = listOf(
                LivingItem(id = 2001, name = "蓝色格纹裤", catalogId = LivingCatalogId.CLOTHING, kind = "pants", glenn = 900),
            ),
        )
        val rawJson = """
            {
              "博古通今椅": ["家具", "起居", "座椅", "蓝色", "木制", "", "紫色"],
              "蓝色格纹裤": ["服饰", "下装", "裤子", "蓝色", "布艺", "", "蓝色"],
              "红雏菊种子": ["种子", "", "", "红色", "", "", "白色"],
              "花束礼盒": ["杂货", "", "", "粉色", "", "", "绿色"]
            }
        """.trimIndent()
        return AggregatorShopCatalog.fromJson(rawJson, furnitureCatalog = furniture, clothingCatalog = clothing)
    }

    private fun resolveProjectRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/aggregator_shop_catalog.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        return dir
    }

    @Test
    fun `usesVisitAllowance charges only furniture and clothing while exempting seeds sundries and unknown items`() {
        val catalog = testCatalog()

        // 显式顶层分类（含简繁与服装别名）
        assertTrue(catalog.usesVisitAllowance("任意新品", "家具"))
        assertTrue(catalog.usesVisitAllowance("任意新品", "服饰"))
        assertTrue(catalog.usesVisitAllowance("任意新品", "服装"))
        assertTrue(catalog.usesVisitAllowance("任意新品", "服飾"))
        assertTrue(catalog.usesVisitAllowance("任意新品", "服裝"))
        assertFalse(catalog.usesVisitAllowance("任意种子", "种子"))
        assertFalse(catalog.usesVisitAllowance("任意种子", "種子"))
        assertFalse(catalog.usesVisitAllowance("任意杂货", "杂货"))
        assertFalse(catalog.usesVisitAllowance("任意杂货", "雜貨"))

        // 旧清单缺少顶层分类或只存子类（如「座椅」）时，回查目录与生活图鉴补全判定
        assertTrue(catalog.usesVisitAllowance("博古通今椅", ""))
        assertTrue(catalog.usesVisitAllowance("博古通今椅", "座椅"))
        assertTrue(catalog.usesVisitAllowance("蓝色格纹裤", null))
        assertTrue(catalog.usesVisitAllowance("仅图鉴收录茶几", ""))
        assertFalse(catalog.usesVisitAllowance("红雏菊种子", ""))
        assertFalse(catalog.usesVisitAllowance("花束礼盒", ""))
        assertFalse(catalog.usesVisitAllowance("未收录自定义物品", ""))

        // 校验随包资产 aggregator_shop_catalog.json 真实数据
        val assetFile = File(resolveProjectRoot(), "app/src/main/assets/data/aggregator_shop_catalog.json")
        if (assetFile.isFile) {
            val realCatalog = AggregatorShopCatalog.fromJson(assetFile.readText(Charsets.UTF_8))
            val sampleFurniture = realCatalog.allItems.firstOrNull { it.category == "家具" }
            val sampleClothing = realCatalog.allItems.firstOrNull { it.category == "服饰" }
            val sampleSeed = realCatalog.allItems.firstOrNull { it.category == "种子" }
            val sampleSundry = realCatalog.allItems.firstOrNull { it.category == "杂货" }
            if (sampleFurniture != null) assertTrue(realCatalog.usesVisitAllowance(sampleFurniture.name, ""))
            if (sampleClothing != null) assertTrue(realCatalog.usesVisitAllowance(sampleClothing.name, ""))
            if (sampleSeed != null) assertFalse(realCatalog.usesVisitAllowance(sampleSeed.name, ""))
            if (sampleSundry != null) assertFalse(realCatalog.usesVisitAllowance(sampleSundry.name, ""))
        }
    }

    @Test
    fun `planShopStops finds optimal exact stops up to 3 deduplicating identical shops and pruning subsets`() {
        // A 卖 item1，B 卖 item2，C 与 D 均卖 {item1, item2}：精确搜索应只跑 1 家且同货去重保留首家 C
        val wants = linkedMapOf("item1" to 2, "item2" to 1)
        val offers = linkedMapOf(
            "SHOPAAAA" to setOf("item1"),
            "SHOPBBBB" to setOf("item2"),
            "SHOPCCCC" to setOf("item1", "item2"),
            "SHOPDDDD" to setOf("item1", "item2"),
        )
        val stops = ShoppingStopsPlanner.planShopStops(wants = wants, offers = offers, limit = 5)
        assertEquals(1, stops.size)
        assertEquals("SHOPCCCC", stops[0].starCode)
        assertEquals(
            listOf(ShopStopItem("item1", 2), ShopStopItem("item2", 1)),
            stops[0].items,
        )

        // 2 家互补可覆盖 3 种物品，优于贪心可能先选 2 件后再补 2 家（总计 3 家）的场景
        val wants3 = linkedMapOf("a" to 1, "b" to 1, "c" to 1, "d" to 1)
        val offers3 = linkedMapOf(
            "GREEDY11" to setOf("a", "b", "c"),
            "PAIR1111" to setOf("a", "b"),
            "PAIR2222" to setOf("c", "d"),
        )
        val exactStops = ShoppingStopsPlanner.planShopStops(wants = wants3, offers = offers3, limit = 5)
        assertEquals(2, exactStops.size)
        val covered = exactStops.flatMap { it.items }.map { it.id }.toSet()
        assertEquals(setOf("a", "b", "c", "d"), covered)
    }

    @Test
    fun `planShopStops falls back to greedy for more than 3 stops and plans exempt seeds even at zero quota`() {
        val catalog = testCatalog()
        val items = listOf(
            ShoppingListItem("博古通今椅", quantity = 2, catalogCategory = "家具"),
            ShoppingListItem("种子1", quantity = 3, catalogCategory = "种子"),
            ShoppingListItem("种子2", quantity = 3, catalogCategory = "种子"),
            ShoppingListItem("种子3", quantity = 3, catalogCategory = "种子"),
            ShoppingListItem("种子4", quantity = 3, catalogCategory = "种子"),
            ShoppingListItem("种子5", quantity = 3, catalogCategory = "种子"),
        )
        val wants = ShoppingStopsPlanner.shoppingWants(items)
        val search = ShoppingOffers(
            names = ShoppingStopsPlanner.shoppingQuery(wants),
            offers = linkedMapOf(
                "STAR0000" to setOf("博古通今椅"),
                "STAR0001" to setOf("种子1"),
                "STAR0002" to setOf("种子2"),
                "STAR0003" to setOf("种子3"),
                "STAR0004" to setOf("种子4"),
                "STAR0005" to setOf("种子5"),
            ),
            failed = emptyList(),
        )

        // 剩余额度为 0：5 家种子店（>3 走贪心）全部规划、charged=0；家具标 OVER_LIMIT
        val plan = ShoppingStopsPlanner.shoppingPlan(
            wants = wants,
            search = search,
            skipped = emptySet(),
            left = 0,
            catalog = catalog,
        )
        assertEquals(5, plan.stops.size)
        assertEquals(15, plan.pieces)
        assertEquals(17, plan.total)
        assertEquals(0, plan.charged)
        assertEquals(ShoppingGapReason.OVER_LIMIT, plan.rows["博古通今椅"]?.reason)
        assertEquals(2, plan.rows["博古通今椅"]?.missing)
        assertEquals(1, plan.gaps.size)
        assertEquals(listOf(ShoppingGapEntry("博古通今椅", 2)), plan.gaps[ShoppingGapReason.OVER_LIMIT])
    }

    @Test
    fun `shoppingPlan allocates partial limited item plus full exempt item and classifies all five gap reasons`() {
        val catalog = testCatalog()
        val items = listOf(
            ShoppingListItem("博古通今椅", quantity = 2, catalogCategory = "家具"), // 额度=1 -> 买1缺1 (OVER_LIMIT)
            ShoppingListItem("红雏菊种子", quantity = 4, catalogCategory = "种子"), // 豁免 -> 全买4
            ShoppingListItem("蓝色格纹裤", quantity = 1, catalogCategory = "服饰"), // 唯一卖家已跳过 (SKIPPED)
            ShoppingListItem("失败挂画", quantity = 1, catalogCategory = "家具"),   // 查询失败 (FAILED)
            ShoppingListItem("绝版盆栽", quantity = 1, catalogCategory = "家具"),   // 今日无人出售 (UNSOLD)
            ShoppingListItem("未查花瓶", quantity = 2, catalogCategory = "家具"),   // 不在 names 中 (UNCHECKED)
        )
        val wants = ShoppingStopsPlanner.shoppingWants(items)
        val queried = linkedMapOf(
            "博古通今椅" to "博古通今椅",
            "红雏菊种子" to "红雏菊种子",
            "蓝色格纹裤" to "蓝色格纹裤",
            "失败挂画" to "失败挂画",
            "绝版盆栽" to "绝版盆栽",
        )
        val search = ShoppingOffers(
            names = queried,
            offers = linkedMapOf(
                "SHOP1111" to setOf("博古通今椅", "红雏菊种子"),
                "SKIP2222" to setOf("蓝色格纹裤"),
            ),
            failed = listOf("失败挂画"),
        )

        val plan = ShoppingStopsPlanner.shoppingPlan(
            wants = wants,
            search = search,
            skipped = setOf("SKIP2222"),
            left = 1,
            catalog = catalog,
        )

        assertEquals(1, plan.stops.size)
        assertEquals("SHOP1111", plan.stops[0].starCode)
        assertEquals(5, plan.pieces) // 1 椅 + 4 种子
        assertEquals(1, plan.charged) // 仅 1 椅占额度
        assertEquals(11, plan.total)

        // 部分安排的受限商品同时记录停靠序号与 OVER_LIMIT 缺口
        val chairAlloc = plan.rows.getValue("博古通今椅")
        assertEquals(1, chairAlloc.stop)
        assertEquals(1, chairAlloc.count)
        assertEquals(1, chairAlloc.missing)
        assertEquals(ShoppingGapReason.OVER_LIMIT, chairAlloc.reason)

        // 豁免商品全量安排无缺口
        val seedAlloc = plan.rows.getValue("红雏菊种子")
        assertEquals(1, seedAlloc.stop)
        assertEquals(4, seedAlloc.count)
        assertEquals(0, seedAlloc.missing)
        assertNull(seedAlloc.reason)

        // 5 类缺口全部精确归类
        assertEquals(setOf(
            ShoppingGapReason.OVER_LIMIT,
            ShoppingGapReason.SKIPPED,
            ShoppingGapReason.FAILED,
            ShoppingGapReason.UNSOLD,
            ShoppingGapReason.UNCHECKED,
        ), plan.gaps.keys)
        assertEquals(ShoppingGapReason.SKIPPED, plan.rows["蓝色格纹裤"]?.reason)
        assertEquals(ShoppingGapReason.FAILED, plan.rows["失败挂画"]?.reason)
        assertEquals(ShoppingGapReason.UNSOLD, plan.rows["绝版盆栽"]?.reason)
        assertEquals(ShoppingGapReason.UNCHECKED, plan.rows["未查花瓶"]?.reason)
        assertEquals(2, plan.rows["未查花瓶"]?.missing)
    }

    @Test
    fun `shoppingQuery caps at MAX_SHOP_ITEMS 30 leaving overflow items as UNCHECKED`() {
        val catalog = testCatalog()
        val items = (1..32).map { idx ->
            ShoppingListItem("杂货项$idx", quantity = 1, catalogCategory = "杂货")
        }
        val wants = ShoppingStopsPlanner.shoppingWants(items)
        val query = ShoppingStopsPlanner.shoppingQuery(wants)
        assertEquals(MAX_SHOP_ITEMS, query.size)

        val search = ShoppingOffers(names = query, offers = emptyMap(), failed = emptyList())
        val plan = ShoppingStopsPlanner.shoppingPlan(wants, search, emptySet(), left = 5, catalog = catalog)

        assertEquals(30, plan.gaps[ShoppingGapReason.UNSOLD]?.size)
        assertEquals(2, plan.gaps[ShoppingGapReason.UNCHECKED]?.size)
        assertEquals(listOf("杂货项31", "杂货项32"), plan.gaps[ShoppingGapReason.UNCHECKED]?.map { it.name })
    }

    @Test
    fun `offersTodayForShopping circuit breaks after 2 consecutive failures leaving remaining items UNCHECKED`() = runTest {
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
                              {"id": "1", "item_name": "蓝色格纹裤", "star_code": "AA11BB22", "status": "active", "published_at": "2026-01-01 15:00:00"}
                            ],
                            "pagination": { "page": 1, "limit": 50, "total": 1, "totalPages": 1 }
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
        val items = listOf(
            ShoppingListItem("蓝色格纹裤", quantity = 1, catalogCategory = "服饰"),
            ShoppingListItem("故障商品1", quantity = 1, catalogCategory = "家具"),
            ShoppingListItem("故障商品2", quantity = 1, catalogCategory = "家具"),
            ShoppingListItem("熔断未查1", quantity = 1, catalogCategory = "家具"),
            ShoppingListItem("熔断未查2", quantity = 1, catalogCategory = "家具"),
        )
        val wants = ShoppingStopsPlanner.shoppingWants(items)
        val query = ShoppingStopsPlanner.shoppingQuery(wants)

        val offersResult = service.offersTodayForShopping(namesById = query)
        assertEquals(listOf("蓝色格纹裤", "故障商品1", "故障商品2"), offersResult.queriedNames.keys.toList())
        assertEquals(listOf("故障商品1", "故障商品2"), offersResult.failedItems)
        assertEquals(setOf("蓝色格纹裤"), offersResult.offersByStarCode["AA11BB22"])

        val search = ShoppingStopsPlanner.shoppingOffersFromResult(wants, offersResult)
        val plan = ShoppingStopsPlanner.shoppingPlan(wants, search, emptySet(), left = 5, catalog = testCatalog())
        assertEquals(1, plan.stops.size)
        assertEquals(listOf("故障商品1", "故障商品2"), plan.gaps[ShoppingGapReason.FAILED]?.map { it.name })
        assertEquals(listOf("熔断未查1", "熔断未查2"), plan.gaps[ShoppingGapReason.UNCHECKED]?.map { it.name })
        assertNull(plan.gaps[ShoppingGapReason.UNSOLD])
    }

    @Test
    fun `afterShoppingStop rejects invalid stops atomically without partial deduction`() {
        val catalog = testCatalog()
        val before = listOf(
            ShoppingListItem("博古通今椅", quantity = 2, catalogCategory = "家具"),
            ShoppingListItem("红雏菊种子", quantity = 3, catalogCategory = "种子"),
        )

        // 空停靠、数量<=0、超扣、重复商品、缺失商品均整体拒绝
        assertNull(ShoppingStopsPlanner.afterShoppingStop(before, ShopStop("AA11BB22", emptyList()), catalog))
        assertNull(ShoppingStopsPlanner.afterShoppingStop(before, ShopStop("AA11BB22", listOf(ShopStopItem("博古通今椅", 0))), catalog))
        assertNull(ShoppingStopsPlanner.afterShoppingStop(before, ShopStop("AA11BB22", listOf(ShopStopItem("博古通今椅", 3))), catalog))
        assertNull(
            ShoppingStopsPlanner.afterShoppingStop(
                before,
                ShopStop("AA11BB22", listOf(ShopStopItem("博古通今椅", 1), ShopStopItem("博古通今椅", 1))),
                catalog,
            ),
        )
        assertNull(
            ShoppingStopsPlanner.afterShoppingStop(
                before,
                ShopStop("AA11BB22", listOf(ShopStopItem("博古通今椅", 1), ShopStopItem("不存在商品", 1))),
                catalog,
            ),
        )

        // 合法混合扣减：部分扣减家具 + 全量扣减种子，charged 仅计家具
        val applied = ShoppingStopsPlanner.afterShoppingStop(
            before = before,
            stop = ShopStop("AA11BB22", listOf(ShopStopItem("博古通今椅", 1), ShopStopItem("红雏菊种子", 3))),
            catalog = catalog,
        )
        assertNotNull(applied)
        assertEquals(4, applied!!.pieces)
        assertEquals(1, applied.charged)
        assertEquals(1, applied.after.size)
        assertEquals("博古通今椅", applied.after[0].itemName)
        assertEquals(1, applied.after[0].quantity)
    }

    @Test
    fun `buyShoppingStop and undoShoppingStop enforce atomic CAS and reject account server day or manual drift`() {
        val catalog = testCatalog()
        val listStore = ShoppingListStore(rootDir = File(tempDir, "list"), clock = { nowMs })
        val quotaStore = ShopPurchaseQuotaStore(rootDir = File(tempDir, "quota"), clock = { nowMs })
        val accountA = "123456789"
        val day1 = "2026-01-01"
        val day2 = "2026-01-02"

        listStore.addOrIncrement(accountA, "博古通今椅", delta = 2, catalogCategory = "家具")
        listStore.addOrIncrement(accountA, "红雏菊种子", delta = 3, catalogCategory = "种子")

        // 1. 仅种子单：即使剩余额度=0 也能买好并原位撤销，且不触碰额度
        quotaStore.setRemaining(accountA, day1, 0)
        val zeroQuota = quotaStore.snapshot(accountA, day1)
        val beforeSeedBuy = listStore.load(accountA).items
        val seedStop = ShopStop("SEED1111", listOf(ShopStopItem("红雏菊种子", 3)))
        val seedReceipt = ShoppingStopsPlanner.buyShoppingStop(
            accountKey = accountA,
            source = AggregatorSource.CN,
            dayKey = day1,
            currentAccountKey = accountA,
            currentSource = AggregatorSource.CN,
            currentDayKey = day1,
            quotaBefore = zeroQuota,
            currentQuota = quotaStore.snapshot(accountA, day1),
            before = beforeSeedBuy,
            stop = seedStop,
            catalog = catalog,
            replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
            deductQuota = { amount -> quotaStore.deduct(accountA, day1, amount) },
        )
        assertNotNull(seedReceipt)
        assertEquals(3, seedReceipt!!.pieces)
        assertEquals(0, seedReceipt.charged)
        assertEquals(0, quotaStore.snapshot(accountA, day1).left)
        assertEquals(listOf("博古通今椅"), listStore.load(accountA).items.map { it.itemName })

        // 撤销种子单，且第二次重复撤销必须返回 false
        assertTrue(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = accountA,
                currentSource = AggregatorSource.CN,
                currentDayKey = day1,
                receipt = seedReceipt,
                currentQuota = quotaStore.snapshot(accountA, day1),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> quotaStore.restoreIfMatches(expected, addBack) },
            ),
        )
        assertFalse(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = accountA,
                currentSource = AggregatorSource.CN,
                currentDayKey = day1,
                receipt = seedReceipt,
                currentQuota = quotaStore.snapshot(accountA, day1),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> quotaStore.restoreIfMatches(expected, addBack) },
            ),
        )
        assertEquals(2, listStore.load(accountA).items.size)

        // 2. 混合单（1 家具 + 3 种子）扣减 1 额度，防重复点击、防串号/串服/跨日/手改额度后误撤销
        val q3 = quotaStore.setRemaining(accountA, day1, 3)
        val beforeMixed = listStore.load(accountA).items
        val mixedStop = ShopStop("MIX11111", listOf(ShopStopItem("博古通今椅", 1), ShopStopItem("红雏菊种子", 3)))
        val mixedReceipt = ShoppingStopsPlanner.buyShoppingStop(
            accountKey = accountA,
            source = AggregatorSource.CN,
            dayKey = day1,
            currentAccountKey = accountA,
            currentSource = AggregatorSource.CN,
            currentDayKey = day1,
            quotaBefore = q3,
            currentQuota = quotaStore.snapshot(accountA, day1),
            before = beforeMixed,
            stop = mixedStop,
            catalog = catalog,
            replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
            deductQuota = { amount -> quotaStore.deduct(accountA, day1, amount) },
        )
        assertNotNull(mixedReceipt)
        assertEquals(4, mixedReceipt!!.pieces)
        assertEquals(1, mixedReceipt.charged)
        assertEquals(2, quotaStore.snapshot(accountA, day1).left)

        // 双击重入（沿用旧 before / q3）必须拒绝且不二次扣减
        val duplicateBuy = ShoppingStopsPlanner.buyShoppingStop(
            accountKey = accountA,
            source = AggregatorSource.CN,
            dayKey = day1,
            currentAccountKey = accountA,
            currentSource = AggregatorSource.CN,
            currentDayKey = day1,
            quotaBefore = q3,
            currentQuota = quotaStore.snapshot(accountA, day1),
            before = beforeMixed,
            stop = mixedStop,
            catalog = catalog,
            replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
            deductQuota = { amount -> quotaStore.deduct(accountA, day1, amount) },
        )
        assertNull(duplicateBuy)
        assertEquals(2, quotaStore.snapshot(accountA, day1).left)

        // 切账号 / 切区服 / 跨日均严禁撤销
        assertFalse(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = "other_account",
                currentSource = AggregatorSource.CN,
                currentDayKey = day1,
                receipt = mixedReceipt,
                currentQuota = quotaStore.snapshot(accountA, day1),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> quotaStore.restoreIfMatches(expected, addBack) },
            ),
        )
        assertFalse(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = accountA,
                currentSource = AggregatorSource.GAMETA_ASIA,
                currentDayKey = day1,
                receipt = mixedReceipt,
                currentQuota = quotaStore.snapshot(accountA, day1),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> quotaStore.restoreIfMatches(expected, addBack) },
            ),
        )
        assertFalse(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = accountA,
                currentSource = AggregatorSource.CN,
                currentDayKey = day2,
                receipt = mixedReceipt,
                currentQuota = quotaStore.snapshot(accountA, day2),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> quotaStore.restoreIfMatches(expected, addBack) },
            ),
        )

        // 跨日后额度自动重置为 5 件，且落盘文件绝不泄露明文 UID
        assertEquals(DAILY_VISIT_PURCHASES, quotaStore.snapshot(accountA, day2).left)
        val quotaFiles = File(tempDir, "quota").listFiles().orEmpty()
        assertTrue(quotaFiles.isNotEmpty())
        for (file in quotaFiles) {
            assertFalse("Quota filename must not contain plaintext UID", file.name.contains(accountA))
            assertFalse("Quota content must not contain plaintext UID", file.readText(Charsets.UTF_8).contains(accountA))
        }

        // 重建 store 实例后按日加载正常，手改额度（即使改回原数值）也会因修订号变化阻止旧凭据误撤销
        val reloadedQuota = ShopPurchaseQuotaStore(rootDir = File(tempDir, "quota"), clock = { nowMs })
        val snapBeforeEdit = reloadedQuota.snapshot(accountA, day1)
        assertEquals(2, snapBeforeEdit.left)
        reloadedQuota.setRemaining(accountA, day1, 4)
        reloadedQuota.setRemaining(accountA, day1, 2)
        assertFalse(
            ShoppingStopsPlanner.undoShoppingStop(
                currentAccountKey = accountA,
                currentSource = AggregatorSource.CN,
                currentDayKey = day1,
                receipt = mixedReceipt,
                currentQuota = reloadedQuota.snapshot(accountA, day1),
                replaceBatch = { expected, next -> listStore.replaceBatch(accountA, expected, next) },
                restoreQuota = { expected, addBack -> reloadedQuota.restoreIfMatches(expected, addBack) },
            ),
        )
    }

    @Test
    fun `buyShoppingStop rolls back shopping list when deductQuota returns null`() {
        val catalog = testCatalog()
        val listStore = ShoppingListStore(rootDir = File(tempDir, "list_buy_rb"), clock = { nowMs })
        val quotaStore = ShopPurchaseQuotaStore(rootDir = File(tempDir, "quota_buy_rb"), clock = { nowMs })
        val account = "acct_rollback_buy"
        val day = "2026-01-01"

        listStore.addOrIncrement(account, "博古通今椅", delta = 2, catalogCategory = "家具")
        val before = listStore.load(account).items
        val qBefore = quotaStore.snapshot(account, day)
        val stop = ShopStop("SHOP1111", listOf(ShopStopItem("博古通今椅", 1)))
        var replaceCalls = 0

        val receipt = ShoppingStopsPlanner.buyShoppingStop(
            accountKey = account,
            source = AggregatorSource.CN,
            dayKey = day,
            currentAccountKey = account,
            currentSource = AggregatorSource.CN,
            currentDayKey = day,
            quotaBefore = qBefore,
            currentQuota = quotaStore.snapshot(account, day),
            before = before,
            stop = stop,
            catalog = catalog,
            replaceBatch = { expected, next ->
                replaceCalls += 1
                listStore.replaceBatch(account, expected, next)
            },
            deductQuota = { null },
        )

        assertNull(receipt)
        // 1 次正向扣减 + 1 次回滚还原，磁盘清单必须完整恢复为 before
        assertEquals(2, replaceCalls)
        assertEquals(before.map { it.itemName to it.quantity }, listStore.load(account).items.map { it.itemName to it.quantity })
        assertEquals(DAILY_VISIT_PURCHASES, quotaStore.snapshot(account, day).left)
    }

    @Test
    fun `undoShoppingStop rolls back shopping list and returns false when restoreQuota fails`() {
        val catalog = testCatalog()
        val listStore = ShoppingListStore(rootDir = File(tempDir, "list_undo_rb"), clock = { nowMs })
        val quotaStore = ShopPurchaseQuotaStore(rootDir = File(tempDir, "quota_undo_rb"), clock = { nowMs })
        val account = "acct_rollback_undo"
        val day = "2026-01-01"

        listStore.addOrIncrement(account, "博古通今椅", delta = 2, catalogCategory = "家具")
        val before = listStore.load(account).items
        val qBefore = quotaStore.snapshot(account, day)
        val stop = ShopStop("SHOP1111", listOf(ShopStopItem("博古通今椅", 1)))

        val receipt = ShoppingStopsPlanner.buyShoppingStop(
            accountKey = account,
            source = AggregatorSource.CN,
            dayKey = day,
            currentAccountKey = account,
            currentSource = AggregatorSource.CN,
            currentDayKey = day,
            quotaBefore = qBefore,
            currentQuota = quotaStore.snapshot(account, day),
            before = before,
            stop = stop,
            catalog = catalog,
            replaceBatch = { expected, next -> listStore.replaceBatch(account, expected, next) },
            deductQuota = { amount -> quotaStore.deduct(account, day, amount) },
        )
        assertNotNull(receipt)
        assertEquals(1, listStore.load(account).items.single().quantity)
        assertEquals(4, quotaStore.snapshot(account, day).left)

        var undoReplaceCalls = 0
        val undone = ShoppingStopsPlanner.undoShoppingStop(
            currentAccountKey = account,
            currentSource = AggregatorSource.CN,
            currentDayKey = day,
            receipt = receipt!!,
            currentQuota = quotaStore.snapshot(account, day),
            replaceBatch = { expected, next ->
                undoReplaceCalls += 1
                listStore.replaceBatch(account, expected, next)
            },
            restoreQuota = { _, _ -> false },
        )

        assertFalse(undone)
        // 1 次清单恢复 + 1 次回滚回 after，清单与剩余额度严格保持一致
        assertEquals(2, undoReplaceCalls)
        assertEquals(
            receipt.after.map { it.itemName to it.quantity },
            listStore.load(account).items.map { it.itemName to it.quantity },
        )
        assertEquals(4, quotaStore.snapshot(account, day).left)
    }
}
