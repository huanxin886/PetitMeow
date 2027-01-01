package com.aliothmoon.maafw.living

import com.aliothmoon.maafw.TestSources
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import java.io.File
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class StarseaAndLivingWishlistTest {

    private fun readAsset(name: String): String =
        TestSources.resolve("src/main/assets/data/$name").readText(StandardCharsets.UTF_8)

    private fun loadStarsea(): StarseaCatalog = StarseaCatalog.parse(readAsset("starsea.json"))

    private fun loadFurniture(): LivingCatalog = LivingCatalog.parseFurniture(readAsset("furniture.json"))

    private fun loadClothing(): LivingCatalog = LivingCatalog.parseClothing(readAsset("clothing.json"))

    private fun withTempDir(block: (File) -> Unit) {
        val dir = Files.createTempDirectory("living-wishlist-test").toFile()
        try {
            block(dir)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun starseaCatalogMaps32UniqueChestCardsAndExcludesNoCardIslets() {
        val catalog = loadStarsea()
        assertEquals(3, catalog.regions.size)
        assertEquals(45, catalog.islets.size)
        // 3 个常驻/季节区共 36 座岛，排除无宝箱的 boardwalk-maze-luca，剩 35 座含宝箱星屿
        assertEquals(35, catalog.chestIsletIds.size)
        assertFalse(catalog.hasChest("boardwalk-maze-luca"))
        assertFalse(catalog.hasChest("insect-chorus"))

        val cards = StarseaCatalog.CHEST_CARD_BY_ISLET_ID
        assertEquals(32, cards.size)
        assertEquals("向日葵花砖水池", StarseaCatalog.getIsletChestCard("dragon-fruit-village"))
        assertEquals("拾穗黄昏秋千", catalog.getIsletChestCard("heartsea"))
        assertEquals("青带凤蝶挂画", catalog.getIsletChestCard("nightmoor"))

        val seenCardNames = HashSet<String>()
        val countByRegion = HashMap<String, Int>()
        for ((isletId, cardName) in cards) {
            val islet = catalog.isletById[isletId]
            assertNotNull("unknown islet $isletId", islet)
            assertTrue("$isletId should be in chestIsletIds", isletId in catalog.chestIsletIds)
            assertTrue("blank card name for $isletId", cardName.isNotBlank())
            assertTrue("duplicate card name $cardName", seenCardNames.add(cardName))
            val regionId = islet!!.region!!
            countByRegion[regionId] = (countByRegion[regionId] ?: 0) + 1
        }
        assertEquals(12, countByRegion["hexia-h83"])
        assertEquals(12, countByRegion["taffeh-t31"])
        assertEquals(8, countByRegion["hexia-h84"])

        // 5 座不含创想卡的星屿（3 座沐雪季无卡宝箱岛 + 无宝箱雪栈之屿 + 邂逅岛）均返回 null
        val noCardIslets = listOf(
            "glasswater",
            "bamboo-brook",
            "dragonfly-night",
            "boardwalk-maze-luca",
            "insect-chorus",
        )
        for (id in noCardIslets) {
            assertNotNull("expected islet $id in starsea.json", catalog.isletById[id])
            assertNull("expected null chest card for $id", StarseaCatalog.getIsletChestCard(id))
        }
    }

    @Test
    fun starseaFilterIsletsMatchesNamesAndChestCardsCaseInsensitively() {
        val catalog = loadStarsea()

        val h84Paintings = StarseaCatalog.filterIslets(catalog.islets, "hexia-h84", "挂画")
        assertEquals(8, h84Paintings.size)
        assertTrue(h84Paintings.all { it.region == "hexia-h84" })
        assertEquals(
            setOf("orewealth", "berry", "gardenwalk", "windmill-cove", "lakeheart", "night-gardenia", "nightmoor", "fjord"),
            h84Paintings.map { it.id }.toSet(),
        )

        // 跨区搜索「挂画」同样只命中 8 座 H84 挂画岛
        assertEquals(8, StarseaCatalog.filterIslets(catalog.islets, null, "挂画").size)

        // 按具体创想卡名精准命中
        assertEquals(
            listOf("heartsea"),
            StarseaCatalog.filterIslets(catalog.islets, "hexia-h83", "拾穗黄昏秋千").map { it.id },
        )
        assertEquals(
            listOf("dragon-fruit-village"),
            StarseaCatalog.filterIslets(catalog.islets, "taffeh-t31", "向日葵花砖水池").map { it.id },
        )
        assertEquals(
            listOf("nightmoor"),
            StarseaCatalog.filterIslets(catalog.islets, "hexia-h84", "青带凤蝶挂画").map { it.id },
        )

        // 星屿中英文名不区分大小写子串匹配
        assertEquals(
            listOf("lakeheart"),
            StarseaCatalog.filterIslets(catalog.islets, "hexia-h84", "little pond").map { it.id },
        )
        assertEquals(
            listOf("nightmoor"),
            StarseaCatalog.filterIslets(catalog.islets, "hexia-h84", "SNOWTIDE").map { it.id },
        )
        assertEquals(
            listOf("glasswater"),
            StarseaCatalog.filterIslets(catalog.islets, "hexia-h84", "雪泉").map { it.id },
        )
        assertEquals(
            listOf("insect-chorus"),
            StarseaCatalog.filterIslets(catalog.islets, StarseaCatalog.ENCOUNTER_REGION_ID, "虫鸣").map { it.id },
        )
    }

    @Test
    fun livingCatalogParsesRealAssetsAndEnforcesGiftBoxBoundaries() {
        val furniture = loadFurniture()
        val clothing = loadClothing()

        assertEquals(LivingCatalogId.FURNITURE, furniture.id)
        assertEquals(LivingCatalogId.CLOTHING, clothing.id)
        assertTrue("expected >1000 furniture items", furniture.items.size > 1000)
        assertTrue("expected >700 clothing items", clothing.items.size > 700)

        // 核验强类型字段解析（制作配方、售价、友邻版及价格）
        val craftingTable = furniture.items.first { it.name == "手工图桌" }
        assertEquals(mapOf("30104" to 5), craftingTable.craft)
        assertEquals("碎木", furniture.materialName("30104"))

        val neighborSweater = clothing.items.first { it.name == "菱纹双纽毛衣" }
        assertTrue(neighborSweater.neighbor)
        assertEquals(160, neighborSweater.neighborPrice)
        assertEquals(630, neighborSweater.glenn)

        // #1872：创想礼盒正则边界
        val taffehBoxes = listOf("塔法创想礼盒·一", "塔法创想礼盒·二", "塔法创想礼盒·三")
        val hexiaBoxes = listOf("禾夏创想礼盒·一", "禾夏创想礼盒·二", "禾夏创想礼盒·三")
        for (box in taffehBoxes + hexiaBoxes) {
            assertTrue("expected gift box match: $box", LivingCatalog.isGiftBoxWay(box))
        }
        val nonGiftBoxes = listOf(
            "",
            LivingCatalog.CRAFT_WAY,
            LivingCatalog.GLENN_WAY,
            "完成相关备忘事项",
            "开启塔法星海旅行惊喜箱可能获得",
            "塔法创想礼盒·四",
            "塔法创想礼盒·1",
            "塔法创想礼盒一",
            "前缀塔法创想礼盒·一",
            "禾夏创想礼盒·三后缀",
        )
        for (way in nonGiftBoxes) {
            assertFalse("expected non-gift-box: $way", LivingCatalog.isGiftBoxWay(way))
        }

        // 真实资产中全部 凉草(12) / 裁荷(12) 家具均携带对应 3 档创想礼盒来源
        val coolGrass = furniture.items.filter { it.set == "凉草" }
        val lotusTailor = furniture.items.filter { it.set == "裁荷" }
        assertEquals(12, coolGrass.size)
        assertEquals(12, lotusTailor.size)
        for (item in coolGrass) {
            assertTrue("cool-grass ${item.name} missing Taffeh gift boxes", item.ways.containsAll(taffehBoxes))
        }
        for (item in lotusTailor) {
            assertTrue("lotus-tailor ${item.name} missing Hexia gift boxes", item.ways.containsAll(hexiaBoxes))
        }
        assertEquals(
            listOf(LivingCatalog.CRAFT_WAY, "完成相关备忘事项", *taffehBoxes.toTypedArray()),
            furniture.items.first { it.name == "凉草编织地板" }.ways,
        )
        assertEquals(
            listOf(LivingCatalog.CRAFT_WAY, "完成相关备忘事项", *hexiaBoxes.toTypedArray()),
            furniture.items.first { it.name == "裁荷地板" }.ways,
        )

        // 防御性补全：即使输入旧版未含礼盒的 JSON，解析器也会为凉草/裁荷套补齐 3 档礼盒且不重复
        val syntheticJson = """
            {
              "items": [
                {"id": 9001, "name": "凉草测试凳", "kind": "seating", "set": "凉草", "sources": ["完成相关备忘事项"]},
                {"id": 9002, "name": "裁荷测试桌", "kind": "tables", "set": "裁荷", "sources": ["完成相关备忘事项", "禾夏创想礼盒·一"]}
              ]
            }
        """.trimIndent()
        val synthetic = LivingCatalog.parseFurniture(syntheticJson)
        assertEquals(
            listOf("完成相关备忘事项", "塔法创想礼盒·一", "塔法创想礼盒·二", "塔法创想礼盒·三"),
            synthetic.byId["9001"]!!.ways,
        )
        assertEquals(
            listOf("完成相关备忘事项", "禾夏创想礼盒·一", "禾夏创想礼盒·二", "禾夏创想礼盒·三"),
            synthetic.byId["9002"]!!.ways,
        )
    }

    @Test
    fun livingWayOptionsDeduplicatesItemsPerGroupAndPlacesOtherLast() {
        for (catalog in listOf(loadFurniture(), loadClothing())) {
            val options = LivingCatalog.livingWayOptions(catalog.id, catalog.items)
            assertTrue(options.isNotEmpty())
            assertEquals("other must be sorted last for ${catalog.id}", LivingCatalog.OTHER_WAY_GROUP, options.last().group)

            // 全部原始来源无遗漏、无重复地分布到各个分组中
            val allRawWaysFromOptions = options.flatMap { opt -> opt.ways.map { it.way } }
            val expectedRawWays = catalog.items.flatMap { LivingCatalog.livingWays(it) }.distinct()
            assertEquals(expectedRawWays.sorted(), allRawWaysFromOptions.sorted())

            // 每个分组的计数必须严格等于命中该组的去重物品数，每个细分来源计数严格等于命中该来源的物品数
            for (option in options) {
                val matchedByGroup = catalog.items.count { item ->
                    LivingCatalog.livingWays(item).any { way ->
                        LivingCatalog.livingWayGroup(catalog.id, way) == option.group
                    }
                }
                assertEquals("dedup count mismatch for ${catalog.id}/${option.group}", matchedByGroup, option.count)
                assertEquals(option.ways.size > 1, option.hasSubWays)

                for (sub in option.ways) {
                    val matchedByWay = catalog.items.count { item -> sub.way in LivingCatalog.livingWays(item) }
                    assertEquals("subway count mismatch for ${catalog.id}/${sub.way}", matchedByWay, sub.count)
                }
            }
        }

        // 家具礼盒组：每件凉草/裁荷含 3 档礼盒，去重后的 group count 必然显著小于各细分礼盒计数之和
        val furnitureOptions = loadFurniture().wayOptions()
        val boxes = furnitureOptions.first { it.group == "boxes" }
        assertTrue(boxes.hasSubWays)
        assertTrue("boxes group count (${boxes.count}) should be deduplicated below raw sum", boxes.count < boxes.ways.sumOf { it.count })

        val glenn = furnitureOptions.first { it.group == LivingCatalog.GLENN_WAY }
        assertFalse(glenn.hasSubWays)

        // 分组匹配优先级：友邻游戏先于友邻
        assertEquals("games", LivingCatalog.livingWayGroup(LivingCatalogId.FURNITURE, "在星屿与友邻游戏获得"))
        assertEquals("neighbors", LivingCatalog.livingWayGroup(LivingCatalogId.FURNITURE, "完成友邻亲密度事项"))
        assertEquals("events", LivingCatalog.livingWayGroup(LivingCatalogId.FURNITURE, "戏法商人西薇转盘玩法获得"))
        assertEquals("季卡", LivingCatalog.livingWayGroup(LivingCatalogId.CLOTHING, "季卡"))
        assertEquals("other", LivingCatalog.livingWayGroup(LivingCatalogId.CLOTHING, "挚友礼物"))
    }

    @Test
    fun wishlistGroupsSourcesAndNeverMergesCurrencyAcrossDifferentSources() {
        val furniture = loadFurniture()
        val clothing = loadClothing()

        // 全图鉴归组校验：不重复、不遗漏，且常用渠道/标价商店/count>=5/unknown/other 全部准确
        for (catalog in listOf(furniture, clothing)) {
            val allWishes = catalog.items.associate { it.itemId to WishItem(count = 1) }
            val sections = WishlistStore.wishGroups(catalog, WishlistStore.groupWishes(catalog, allWishes))
            val sources = sections.map { it.source }
            assertTrue(sources.containsAll(listOf(LivingCatalog.GLENN_WAY, "络米电视购", "星海唤舟", "星空街市", LivingCatalog.UNKNOWN_WAY)))
            assertTrue("万象收藏奖励" in sources)

            val allRowIds = sections.flatMap { group -> group.rows.map { it.id } }
            assertEquals(allWishes.keys.size, allRowIds.size)
            assertEquals(allWishes.keys, allRowIds.toSet())
        }

        val allClothingSections = WishlistStore.wishGroups(
            clothing,
            WishlistStore.groupWishes(clothing, clothing.items.associate { it.itemId to WishItem(count = 1) }),
        )
        assertEquals(8, allClothingSections.first { it.source == "季卡" }.rows.size)
        assertEquals(16, allClothingSections.first { it.source == "星空街市" }.rows.size)
        assertTrue(
            allClothingSections.first { it.source == WishlistStore.OTHER_SOURCE_GROUP }.rows.any {
                "挚友礼物" in it.item.sources
            },
        )

        // 核心不变量：两个不同商店都使用「碎钱」时，分来源小计绝不合并！
        val glennCloth = clothing.items.first { it.glenn != null }
        val newYearCoinsCloth = clothing.items.first { it.currency == WishlistStore.COINS }
        val tvCloth = clothing.items.first { it.currency == "络米足迹" }
        val summonCloth = clothing.items.first { it.currency == "小星线" }
        val bazaarCloth = clothing.items.first { it.currency == "街乐果冻" }

        val mixedWishes = mapOf(
            glennCloth.itemId to WishItem(count = 2),
            newYearCoinsCloth.itemId to WishItem(count = 3),
            tvCloth.itemId to WishItem(count = 2),
            summonCloth.itemId to WishItem(count = 4),
            bazaarCloth.itemId to WishItem(count = 2),
        )
        val sections = WishlistStore.wishGroups(clothing, WishlistStore.groupWishes(clothing, mixedWishes))
        val subtotalsBySource = WishlistStore.wishPrices(sections)

        assertEquals(
            listOf(WishPrice(WishlistStore.COINS, glennCloth.glenn!! * 2)),
            subtotalsBySource[LivingCatalog.GLENN_WAY],
        )
        assertEquals(
            listOf(WishPrice(WishlistStore.COINS, newYearCoinsCloth.price!! * 3)),
            subtotalsBySource["新春节碎钱小铺"],
        )
        assertEquals(
            listOf(WishPrice("络米足迹", tvCloth.price!! * 2)),
            subtotalsBySource["络米电视购"],
        )
        assertEquals(
            listOf(WishPrice("小星线", summonCloth.price!! * 4)),
            subtotalsBySource["星海唤舟"],
        )
        assertEquals(
            listOf(WishPrice("街乐果冻", bazaarCloth.price!! * 2)),
            subtotalsBySource["星空街市"],
        )
        // 验证两个碎钱来源彼此独立存在（key 数量为 5，未把 glenn 与 新春节碎钱小铺 合并成一笔）
        assertEquals(5, subtotalsBySource.size)

        // 双途径家具默认归 craft，切换 GLENN 后转入 glenn 并计入碎钱小计
        val dualFurniture = furniture.items.first { WishlistStore.hasTwoWays(it) }
        val defaultGrouped = WishlistStore.groupWishes(furniture, mapOf(dualFurniture.itemId to WishItem(count = 2)))
        assertEquals(1, defaultGrouped.craft.size)
        assertEquals(0, defaultGrouped.glenn.size)
        assertTrue(WishlistStore.wishMaterials(furniture, defaultGrouped.craft).isNotEmpty())

        val glennGrouped = WishlistStore.groupWishes(
            furniture,
            mapOf(dualFurniture.itemId to WishItem(count = 2, way = WishPreferredWay.GLENN)),
        )
        assertEquals(0, glennGrouped.craft.size)
        assertEquals(1, glennGrouped.glenn.size)
        assertEquals(
            listOf(WishPrice(WishlistStore.COINS, dualFurniture.glenn!! * 2)),
            WishlistStore.wishPrices(WishSection.GLENN, glennGrouped.glenn),
        )
    }

    @Test
    fun wishlistShortfallAndPerAccountAtomicPersistenceWorkCleanly() {
        val furniture = loadFurniture()
        val bench = furniture.items.first { it.name == "公园长凳" }
        val benchRow = WishRow(id = bench.itemId, item = bench, count = 3)

        // 仅已确认的同款成品数量才算出缺口；过期、模糊或缺失一律返回 null
        val confirmedEnough = FinishedInventory(
            accountId = "CN:500000001",
            entries = mapOf(bench.itemId to FinishedStockEntry.confirmed(4)),
        )
        val confirmedPartial = FinishedInventory(
            accountId = "CN:500000001",
            entries = mapOf(bench.itemId to FinishedStockEntry.confirmed(1)),
        )
        val staleInv = FinishedInventory(
            accountId = "CN:500000001",
            entries = mapOf(bench.itemId to FinishedStockEntry.stale(9)),
        )
        val uncertainInv = FinishedInventory(
            accountId = "CN:500000001",
            entries = mapOf(bench.itemId to FinishedStockEntry.uncertain(null)),
        )
        assertEquals(0, WishlistStore.livingShortfall(confirmedEnough, benchRow))
        assertEquals(2, WishlistStore.livingShortfall(confirmedPartial, benchRow))
        assertNull(WishlistStore.livingShortfall(staleInv, benchRow))
        assertNull(WishlistStore.livingShortfall(uncertainInv, benchRow))
        assertNull(WishlistStore.livingShortfall(null, benchRow))

        // 按账号原子持久化（含 Windows 路径禁用字符 ':' 的账号 ID），两账号彻底隔离
        withTempDir { tempDir ->
            val store = WishlistStore(tempDir)
            val acc1 = "CN:500000001"
            val acc2 = "CN:500000002"

            assertTrue(store.load(acc1).wishes.isEmpty())
            val set1 = store.setWish(acc1, bench.itemId, 5)
            assertTrue(set1.writeResult.ok)
            val set2 = store.setWish(acc2, bench.itemId, 2, WishPreferredWay.GLENN)
            assertTrue(set2.writeResult.ok)

            // 重新构造 Store 验证落盘与隔离
            val reloaded = WishlistStore(tempDir)
            assertEquals(mapOf(bench.itemId to WishItem(count = 5)), reloaded.load(acc1).wishes)
            assertEquals(
                mapOf(bench.itemId to WishItem(count = 2, way = WishPreferredWay.GLENN)),
                reloaded.load(acc2).wishes,
            )

            val removed = reloaded.removeWishes(acc1, listOf(bench.itemId))
            assertTrue(removed.writeResult.ok)
            assertTrue(reloaded.load(acc1).wishes.isEmpty())
            assertEquals(1, reloaded.load(acc2).wishes.size)
        }
    }

    @Test
    fun craftImportSingleSubtractionCapacityRejectionAndOptimisticLock() {
        val furniture = loadFurniture()
        val craftables = furniture.items.filter { it.canCraft }
        val chair = craftables[0].itemId
        val sofa = craftables[1].itemId
        val table = craftables[2].itemId

        // 1. missingCrafts 单次扣减 + 预览草稿切换绝不二次扣减手改件数
        val wishes = listOf(CraftEntry(chair, 4), CraftEntry(sofa, 2))
        val backpack = FinishedInventory(
            accountId = "CN:1",
            entries = mapOf(
                chair to FinishedStockEntry.confirmed(4),
                sofa to FinishedStockEntry.confirmed(1),
            ),
        )
        val source = CraftQueueStore.prepareWishImport(
            accountId = "CN:1",
            currentQueue = emptyList(),
            entries = wishes,
            backpack = backpack,
        )
        assertEquals(listOf(CraftEntry(sofa, 1)), source.missing)
        assertEquals(emptyList<CraftEntry>(), source.seen)

        // 模拟用户在全量与扣库存模式间来回改数、切换：绝不对用户改过的数二次扣库存
        var draft = CraftImportDraft(source)
        assertEquals(listOf(CraftEntry(chair, 4), CraftEntry(sofa, 2)), draft.selectedEntries)
        draft = draft.setCount(sofa, 7)
        draft = draft.toggleDeduct()
        assertEquals(listOf(CraftEntry(sofa, 1)), draft.selectedEntries)
        draft = draft.setCount(sofa, 2)
        draft = draft.toggleDeduct()
        assertEquals(listOf(CraftEntry(chair, 4), CraftEntry(sofa, 7)), draft.selectedEntries)
        draft = draft.toggleDeduct()
        assertEquals(listOf(CraftEntry(sofa, 2)), draft.selectedEntries)

        // 非同账号背包、旧数或模糊槽位均不触发扣库存
        val otherAccountSource = CraftQueueStore.prepareWishImport(
            accountId = "CN:2",
            currentQueue = emptyList(),
            entries = wishes,
            backpack = backpack,
        )
        assertNull(otherAccountSource.missing)
        val staleBackpack = FinishedInventory(
            accountId = "CN:1",
            entries = mapOf(chair to FinishedStockEntry.stale(9), sofa to FinishedStockEntry.uncertain(null)),
        )
        assertEquals(wishes, CraftQueueStore.missingCrafts(wishes, staleBackpack))

        // 2. fitsCraftQueue 容量校验：30 种硬限制，超限直接整批拒绝，绝不静默截断
        val twentyNine = (1..29).map { CraftEntry("item-$it", 1) }
        val twoNew = listOf(CraftEntry("item-30", 1), CraftEntry("item-31", 1))
        assertFalse(CraftQueueStore.fitsCraftQueue(twentyNine, twoNew, maxDistinct = 30))
        assertTrue(CraftQueueStore.fitsCraftQueue(twentyNine, listOf(CraftEntry("item-1", 5), CraftEntry("item-30", 2)), maxDistinct = 30))

        val oversizedSource = CraftQueueStore.prepareWishImport("CN:1", twentyNine, twoNew, null)
        val rejectedMerge = CraftQueueStore.importCrafts(
            source = oversizedSource,
            selected = twoNew,
            replace = false,
            currentAccountId = "CN:1",
            isRunning = false,
            currentQueue = twentyNine,
            maxDistinct = 30,
        )
        assertFalse(rejectedMerge.applied)
        assertEquals(CraftImportRejectReason.EXCEEDS_MAX_DISTINCT, rejectedMerge.rejectReason)
        assertEquals(twentyNine, rejectedMerge.queue)

        val thirtyOne = (1..31).map { CraftEntry("item-$it", 1) }
        val rejectedReplace = CraftQueueStore.importCrafts(
            source = CraftQueueStore.prepareWishImport("CN:1", listOf(CraftEntry(chair, 1)), thirtyOne, null),
            selected = thirtyOne,
            replace = true,
            currentAccountId = "CN:1",
            isRunning = false,
            currentQueue = listOf(CraftEntry(chair, 1)),
            maxDistinct = 30,
        )
        assertFalse(rejectedReplace.applied)
        assertEquals(CraftImportRejectReason.EXCEEDS_MAX_DISTINCT, rejectedReplace.rejectReason)
        assertEquals(listOf(CraftEntry(chair, 1)), rejectedReplace.queue)

        // 3. 合并保序取较大件数、替换仅留选中项、以及运行中/切账号/乐观锁拦截
        val initialQueue = listOf(CraftEntry(chair, 2), CraftEntry(table, 5))
        val mergeSource = CraftQueueStore.prepareWishImport(
            accountId = "CN:1",
            currentQueue = initialQueue,
            entries = listOf(CraftEntry(sofa, 1), CraftEntry(chair, 4), CraftEntry(table, 3)),
            backpack = null,
        )
        val merged = CraftQueueStore.importCrafts(
            source = mergeSource,
            selected = mergeSource.entries,
            replace = false,
            currentAccountId = "CN:1",
            isRunning = false,
            currentQueue = initialQueue,
        )
        assertTrue(merged.applied)
        assertEquals(
            listOf(CraftEntry(chair, 4), CraftEntry(table, 5), CraftEntry(sofa, 1)),
            merged.queue,
        )

        // 运行中拒绝
        val runningReject = CraftQueueStore.importCrafts(
            source = mergeSource,
            selected = listOf(CraftEntry(sofa, 2)),
            replace = true,
            currentAccountId = "CN:1",
            isRunning = true,
            currentQueue = initialQueue,
        )
        assertFalse(runningReject.applied)
        assertEquals(CraftImportRejectReason.RUNNING, runningReject.rejectReason)

        // 账号切换拒绝
        val accountReject = CraftQueueStore.importCrafts(
            source = mergeSource,
            selected = listOf(CraftEntry(sofa, 2)),
            replace = true,
            currentAccountId = "CN:2",
            isRunning = false,
            currentQueue = initialQueue,
        )
        assertFalse(accountReject.applied)
        assertEquals(CraftImportRejectReason.ACCOUNT_MISMATCH, accountReject.rejectReason)

        // 乐观锁：队列在预览期间发生并发修改后拒绝提交
        val concurrentQueue = listOf(CraftEntry(chair, 2), CraftEntry(table, 5), CraftEntry(sofa, 9))
        val staleLockReject = CraftQueueStore.importCrafts(
            source = mergeSource,
            selected = listOf(CraftEntry(chair, 1)),
            replace = true,
            currentAccountId = "CN:1",
            isRunning = false,
            currentQueue = concurrentQueue,
        )
        assertFalse(staleLockReject.applied)
        assertEquals(CraftImportRejectReason.CONCURRENT_QUEUE_CHANGE, staleLockReject.rejectReason)
        assertEquals(concurrentQueue, staleLockReject.queue)

        // 替换模式仅保留本次选中项与顺序
        val replaced = CraftQueueStore.importCrafts(
            source = mergeSource,
            selected = listOf(CraftEntry(sofa, 3)),
            replace = true,
            currentAccountId = "CN:1",
            isRunning = false,
            currentQueue = initialQueue,
        )
        assertTrue(replaced.applied)
        assertEquals(listOf(CraftEntry(sofa, 3)), replaced.queue)
    }

    @Test
    fun craftPresetsAreDeviceLevelImmutableAndGuardedAgainstStaleEdits() {
        withTempDir { tempDir ->
            val store = CraftQueueStore(tempDir)
            val mutableBatch = mutableListOf(CraftEntry("1806", 20), CraftEntry("1807", 3))
            val expectedOriginal = listOf(CraftEntry("1806", 20), CraftEntry("1807", 3))

            // 新建设备级预设，并立刻篡改外部传入的可变列表，验证预设原件不受污染
            val created = store.editPreset("客厅装修", before = null, next = mutableBatch)
            assertEquals(PresetEditStatus.SAVED, created.status)
            mutableBatch.clear()
            assertEquals(expectedOriginal, store.getPreset("客厅装修"))

            // 重名新建返回 CHANGED（防静默覆盖）
            assertEquals(
                PresetEditStatus.CHANGED,
                store.editPreset("客厅装修", before = null, next = listOf(CraftEntry("1808", 1))).status,
            )

            // 预设独立于账号：在账号 A 下载入，在账号 B 下也能载入
            val presetSource = store.preparePresetImport("客厅装修")
            assertNotNull(presetSource)
            assertNull(presetSource!!.accountId)

            val loadedResult = store.importBatch(
                source = presetSource,
                selected = presetSource.entries,
                replace = true,
                currentAccountId = "CN:ACCOUNT_B",
                isRunning = false,
            )
            assertTrue(loadedResult.applied)
            assertEquals(expectedOriginal, store.loadQueue())

            // 编辑队列数量、模拟制作扣减部分件数、清空队列，均绝不修改已保存预设原件
            store.setEntryCount("1807", 1)
            store.applyCrafted("1806", made = 8)
            assertEquals(listOf(CraftEntry("1806", 12), CraftEntry("1807", 1)), store.loadQueue())
            assertEquals(expectedOriginal, store.getPreset("客厅装修"))

            // 过期快照不能提交，用新快照可把预设完整重新载入
            val staleReload = store.importBatch(
                source = presetSource,
                selected = expectedOriginal,
                replace = true,
                currentAccountId = "CN:ACCOUNT_A",
                isRunning = false,
            )
            assertFalse(staleReload.applied)
            assertEquals(CraftImportRejectReason.CONCURRENT_QUEUE_CHANGE, staleReload.rejectReason)

            val freshPresetSource = store.preparePresetImport("客厅装修")!!
            assertTrue(
                store.importBatch(
                    source = freshPresetSource,
                    selected = freshPresetSource.entries,
                    replace = true,
                    currentAccountId = "CN:ACCOUNT_A",
                    isRunning = false,
                ).applied,
            )
            assertEquals(expectedOriginal, store.loadQueue())

            // 乐观并发更新与删除预设；删除预设不清空当前队列
            val updatedBatch = listOf(CraftEntry("1807", 3))
            assertEquals(
                PresetEditStatus.SAVED,
                store.editPreset("客厅装修", before = expectedOriginal, next = updatedBatch).status,
            )
            // 使用旧 before 删除被拒绝
            assertEquals(
                PresetEditStatus.CHANGED,
                store.editPreset("客厅装修", before = expectedOriginal, next = null).status,
            )
            assertEquals(
                PresetEditStatus.SAVED,
                store.editPreset("客厅装修", before = updatedBatch, next = null).status,
            )
            assertTrue(store.loadPresets().isEmpty())
            assertEquals(expectedOriginal, store.loadQueue())
        }
    }

    @Test
    fun craftQueueAndWishlistFailClosedOnDualCorruptionAndUnblockOnClear() {
        withTempDir { tempDir ->
            // 1. CraftQueueStore: 队列与预设双损坏均 fail-closed 阻断写盘，显式 clear/clearAndUnblock 后解封
            val craftDir = File(tempDir, "craft").apply { mkdirs() }
            val queueFile = File(craftDir, CraftQueueStore.QUEUE_FILE_NAME)
            val queueBak = AtomicFileStore.backupFileFor(queueFile)
            queueFile.writeText("{corrupt queue", StandardCharsets.UTF_8)
            queueBak.writeText("{corrupt queue bak", StandardCharsets.UTF_8)

            val craftStore = CraftQueueStore(craftDir)
            assertTrue(craftStore.loadQueue().isEmpty())
            assertTrue(craftStore.isQueuePersistBlocked)
            assertTrue(craftStore.isPersistBlocked)

            val blockedSave = craftStore.saveQueue(listOf(CraftEntry("1806", 2)))
            assertFalse(blockedSave.ok)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, blockedSave.errorCode)
            assertFalse("dual-corrupt primary must not be recreated while blocked", queueFile.exists())

            // 新实例跨重启直接写盘同样受双损坏哨兵阻断
            val restartedCraft = CraftQueueStore(craftDir)
            val blockedAfterRestart = restartedCraft.saveQueue(listOf(CraftEntry("1806", 3)))
            assertFalse(blockedAfterRestart.ok)
            assertTrue(restartedCraft.isQueuePersistBlocked)

            // 显式清空后解封并恢复正常写入
            assertTrue(restartedCraft.clearQueue().ok)
            assertFalse(restartedCraft.isQueuePersistBlocked)
            assertTrue(restartedCraft.saveQueue(listOf(CraftEntry("1806", 4))).ok)
            assertEquals(listOf(CraftEntry("1806", 4)), restartedCraft.loadQueue())

            // 预设文件主备双损坏同样阻断 editPreset，显式 clearAndUnblock 解封
            val presetsFile = File(craftDir, CraftQueueStore.PRESETS_FILE_NAME)
            val presetsBak = AtomicFileStore.backupFileFor(presetsFile)
            presetsFile.writeText("{corrupt presets", StandardCharsets.UTF_8)
            presetsBak.writeText("{corrupt presets bak", StandardCharsets.UTF_8)

            assertTrue(restartedCraft.loadPresets().isEmpty())
            assertTrue(restartedCraft.isPresetsPersistBlocked)
            val blockedPresetEdit = restartedCraft.editPreset("客厅", before = null, next = listOf(CraftEntry("1806", 1)))
            assertEquals(PresetEditStatus.FAILED, blockedPresetEdit.status)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, blockedPresetEdit.writeResult?.errorCode)
            assertFalse(presetsFile.exists())

            assertTrue(restartedCraft.clearAndUnblock().ok)
            assertFalse(restartedCraft.isPresetsPersistBlocked)
            assertFalse(restartedCraft.isPersistBlocked)
            assertEquals(
                PresetEditStatus.SAVED,
                restartedCraft.editPreset("客厅", before = null, next = listOf(CraftEntry("1806", 1))).status,
            )

            // 2. WishlistStore: 按账号隔离双损坏阻断，健康账号不受波及且不冲掉损坏账号写保护
            val wishDir = File(tempDir, "wish").apply { mkdirs() }
            val wishStore = WishlistStore(wishDir)
            val acc1 = "CN:500000001"
            val acc2 = "CN:500000002"
            val acc1File = wishStore.fileForAccount(acc1)
            val acc1Bak = AtomicFileStore.backupFileFor(acc1File)
            acc1File.writeText("{corrupt wish", StandardCharsets.UTF_8)
            acc1Bak.writeText("{corrupt wish bak", StandardCharsets.UTF_8)

            assertTrue(wishStore.load(acc1).wishes.isEmpty())
            assertTrue(wishStore.isPersistBlocked(acc1))
            assertTrue(wishStore.isPersistBlocked)
            assertFalse(wishStore.isPersistBlocked(acc2))

            // 读写健康账号 acc2 正常落盘，且绝不解除 acc1 的写保护
            assertTrue(wishStore.setWish(acc2, "1806", 2).writeResult.ok)
            assertTrue(wishStore.isPersistBlocked(acc1))

            val blockedWish = wishStore.setWish(acc1, "1806", 5)
            assertFalse(blockedWish.writeResult.ok)
            assertEquals(StorageErrorCode.DUAL_CORRUPTION, blockedWish.writeResult.errorCode)
            assertFalse(acc1File.exists())

            // 新实例跨重启直接 save(acc1) 同样失败阻断
            val restartedWish = WishlistStore(wishDir)
            val blockedDirectSave = restartedWish.save(AccountWishlistState(accountId = acc1, wishes = mapOf("1806" to WishItem(3))))
            assertFalse(blockedDirectSave.ok)
            assertTrue(restartedWish.isPersistBlocked(acc1))

            // 显式 clearAndUnblock(acc1) 解除写保护
            assertTrue(restartedWish.clearAndUnblock(acc1).ok)
            assertFalse(restartedWish.isPersistBlocked(acc1))
            assertTrue(restartedWish.setWish(acc1, "1806", 3).writeResult.ok)
            assertEquals(mapOf("1806" to WishItem(count = 3)), restartedWish.load(acc1).wishes)
        }
    }

    @Test
    fun craftQueuePreservesDeduplicatedPresetAcrossUnrelatedEdit() {
        withTempDir { tempDir ->
            val presetsFile = File(tempDir, CraftQueueStore.PRESETS_FILE_NAME)
            presetsFile.writeText(
                """
                {
                  "schemaVersion": 1,
                  "presets": {
                    "重复项预设": [
                      {"id": "1806", "count": 2},
                      {"id": "1806", "count": 5},
                      {"id": "1807", "count": 1}
                    ]
                  }
                }
                """.trimIndent(),
                StandardCharsets.UTF_8,
            )

            val store = CraftQueueStore(tempDir)
            val expectedDedup = listOf(CraftEntry("1806", 2), CraftEntry("1807", 1))
            assertEquals(expectedDedup, store.loadPresets()["重复项预设"])

            // 编辑其它无关预设时，既有经去重清洗的预设必须完整保留，绝不可被静默清空
            val added = store.editPreset("新预设", before = null, next = listOf(CraftEntry("1808", 3)))
            assertEquals(PresetEditStatus.SAVED, added.status)

            val reloaded = CraftQueueStore(tempDir).loadPresets()
            assertEquals(expectedDedup, reloaded["重复项预设"])
            assertEquals(listOf(CraftEntry("1808", 3)), reloaded["新预设"])
        }
    }

    @Test
    fun wishlistTrimsPaddedItemIdsAndIgnoresBlankInputs() {
        withTempDir { tempDir ->
            val store = WishlistStore(tempDir)
            val acc = "CN:500000009"

            val setPadded = store.setWish(acc, "  1806  ", 4, WishPreferredWay.GLENN)
            assertTrue(setPadded.writeResult.ok)
            assertEquals(mapOf("1806" to WishItem(count = 4, way = WishPreferredWay.GLENN)), setPadded.state.wishes)

            // 再次用带空格 itemId 更新件数，应保留既有偏好渠道并归一化键
            val updatePadded = store.setWish(acc, " 1806 ", 6)
            assertTrue(updatePadded.writeResult.ok)
            assertEquals(mapOf("1806" to WishItem(count = 6, way = WishPreferredWay.GLENN)), updatePadded.state.wishes)

            // 空白 itemId 提前原样返回
            val blankSet = store.setWish(acc, "   ", 5)
            assertTrue(blankSet.writeResult.ok)
            assertEquals(mapOf("1806" to WishItem(count = 6, way = WishPreferredWay.GLENN)), blankSet.state.wishes)

            val blankRemove = store.removeWishes(acc, listOf("   ", ""))
            assertTrue(blankRemove.writeResult.ok)
            assertEquals(1, blankRemove.state.wishes.size)

            // 带空格 itemId 应能正确移除
            val removed = store.removeWishes(acc, listOf("  1806  "))
            assertTrue(removed.writeResult.ok)
            assertTrue(removed.state.wishes.isEmpty())
            assertTrue(store.load(acc).wishes.isEmpty())
        }
    }

    @Test
    fun prepareWishImportFailsClosedWhenBackpackAccountIdIsNull() {
        val entries = listOf(CraftEntry("1806", 4), CraftEntry("1807", 2))
        val unattributedBackpack = FinishedInventory(
            accountId = null,
            entries = mapOf(
                "1806" to FinishedStockEntry.confirmed(4),
                "1807" to FinishedStockEntry.confirmed(1),
            ),
        )
        val source = CraftQueueStore.prepareWishImport(
            accountId = "CN:1",
            currentQueue = emptyList(),
            entries = entries,
            backpack = unattributedBackpack,
        )
        assertNull("backpack with null accountId must not deduct stock", source.missing)
    }
}
