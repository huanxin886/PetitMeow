package com.aliothmoon.maafw.neighbor

import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import timber.log.Timber

class NeighborGiftPlanEngineTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(5) {
            if (File(dir, "app/src/main/assets/data/neighbors.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    private fun assetFile(relativePath: String): File =
        File(locateRepoRoot(), "app/src/main/assets/$relativePath")

    private fun loadRealCatalog(withLiving: Boolean = true, withFlowers: Boolean = false): NeighborGiftCatalog {
        val neighborsFile = assetFile(NEIGHBORS_ASSET_PATH)
        val giftTagsFile = assetFile(NEIGHBOR_GIFT_TAGS_ASSET_PATH)
        val furnitureFile = if (withLiving) assetFile(FURNITURE_ASSET_PATH) else null
        val clothingFile = if (withLiving) assetFile(CLOTHING_ASSET_PATH) else null
        val flowerColors = if (withFlowers) {
            NeighborGiftCatalog.parseFlowerColors(assetFile("data/flower_details.json").readText(Charsets.UTF_8))
        } else {
            emptyMap()
        }
        return NeighborGiftCatalog.fromFiles(
            neighborsFile = neighborsFile,
            giftTagsFile = giftTagsFile,
            furnitureFile = furnitureFile,
            clothingFile = clothingFile,
            flowerColorsByName = flowerColors,
        )
    }

    private fun like(
        name: String,
        items: Collection<String>,
        reaction: GiftReaction = GiftReaction.LIKE,
        key: String = "#$name",
        found: Boolean = false,
        unsure: Boolean = false,
        inferred: Set<String> = emptySet(),
    ): GiftLike = GiftLike(
        reaction = reaction,
        key = key,
        name = name,
        found = found,
        unsure = unsure,
        items = items.toCollection(LinkedHashSet()),
        inferred = inferred,
    )

    private fun dislike(
        name: String,
        items: Collection<String>,
        key: String = "#$name",
        found: Boolean = false,
    ): GiftDislike = GiftDislike(
        key = key,
        name = name,
        found = found,
        items = items.toCollection(LinkedHashSet()),
    )

    private fun receiver(
        id: String,
        likes: List<GiftLike>,
        dislikes: List<GiftDislike> = emptyList(),
        skipped: Set<String> = emptySet(),
    ): GiftReceiver = GiftReceiver(
        id = id,
        likes = likes,
        dislikes = dislikes,
        skipped = skipped,
    )

    private fun supply(
        bag: Map<String, Pair<Int, Double?>> = emptyMap(),
        made: Map<String, MadeGift> = emptyMap(),
        materials: Map<String, Int> = emptyMap(),
        shop: Map<String, Double> = emptyMap(),
        purchases: Int = 5,
    ): GiftSupply = GiftSupply(
        ids = bag.keys.associateWith { it },
        bag = bag.mapValues { (name, pair) -> HeldGift(id = name, count = pair.first, value = pair.second) },
        made = made,
        materials = materials,
        shop = shop,
        purchases = purchases,
    )

    @Test
    fun parsesAllTenRealNeighborsAndGiftTagsFromBundledAssets() {
        val neighborsFile = assetFile(NEIGHBORS_ASSET_PATH)
        val tagsFile = assetFile(NEIGHBOR_GIFT_TAGS_ASSET_PATH)
        assertTrue(neighborsFile.isFile)
        assertTrue(tagsFile.isFile)

        // 校验资产文件为 UTF-8 无 BOM
        for (file in listOf(neighborsFile, tagsFile)) {
            val bytes = file.readBytes()
            assertFalse(
                "${file.name} must not have UTF-8 BOM",
                bytes.size >= 3 && bytes[0] == 0xEF.toByte() && bytes[1] == 0xBB.toByte() && bytes[2] == 0xBF.toByte(),
            )
        }

        val catalog = loadRealCatalog(withLiving = true, withFlowers = true)
        val expectedIds = listOf(
            "manna", "medowlyn", "rebella", "isaki", "yunguo",
            "dorjelang", "msafiri", "harpeno", "tika", "heyu",
        )
        assertEquals(expectedIds, catalog.neighbors.map { it.id })
        assertEquals("CC BY-SA 4.0", catalog.wikiSource.license)

        // 每位友邻均具备合法 gameId、体型与三档喜好
        for (neighbor in catalog.neighbors) {
            assertTrue("${neighbor.id} gameId must be positive", neighbor.gameId > 0)
            assertNotNull("${neighbor.id} bodySize must resolve", neighbor.bodySize)
            assertTrue("${neighbor.id} love must not be empty", neighbor.gifts.love.isNotEmpty())
            assertTrue("${neighbor.id} like must not be empty", neighbor.gifts.like.isNotEmpty())
            assertTrue("${neighbor.id} dislike must not be empty", neighbor.gifts.dislike.isNotEmpty())
        }

        // 校验与游戏内一致的 5 个标准标签名均出现在真实友邻配置中
        val allTagNames = catalog.neighbors
            .flatMap { n -> GiftReaction.entries.flatMap { r -> n.gifts.entriesFor(r) } }
            .filter { it.isTag }
            .map { it.cleanTagName }
            .toSet()
        for (alignedTag in NeighborGiftCatalog.ALIGNED_GAME_TAGS) {
            assertTrue("Expected aligned game tag '$alignedTag' in neighbors.json", alignedTag in allTagNames)
        }

        // 校验友邻偏好里所有点名家具均满足 furnitureGiving == CAN，所有点名服饰均匹配 +1,100,000 友邻版 ID
        var namedFurnitureCount = 0
        var namedClothingCount = 0
        for (neighbor in catalog.neighbors) {
            for (reaction in GiftReaction.entries) {
                for (gift in neighbor.gifts.entriesFor(reaction)) {
                    if (gift.isTag) continue
                    val entry = catalog.livingByName[gift.name] ?: continue
                    when (entry.catalogKind) {
                        LivingCatalogKind.FURNITURE -> {
                            namedFurnitureCount++
                            assertEquals(
                                "Named furniture ${gift.name} must be giftable",
                                FurnitureGiving.CAN,
                                furnitureGiving(entry.item),
                            )
                        }
                        LivingCatalogKind.CLOTHING -> {
                            namedClothingCount++
                            assertEquals(
                                "Named clothing ${gift.name} must use neighborVersionId",
                                neighborVersionId(entry.item.id),
                                gift.itemId,
                            )
                            assertTrue(
                                "Named clothing ${gift.name} must be giftable to ${neighbor.id}",
                                catalog.isGiftable(entry, neighbor.id),
                            )
                        }
                    }
                }
            }
        }
        assertTrue("Expected > 15 named furniture gifts", namedFurnitureCount > 15)
        assertEquals(3, namedClothingCount) // 眠月睡袍、骄阳橙运动鞋、时尚黑猫眼墨镜

        // 花色推测：白色标签将白百合归入 inferred 而非 items
        val whiteForHeyu = catalog.giftTagItems("白色", "heyu")
        assertNotNull(whiteForHeyu)
        assertTrue("白百合" in whiteForHeyu!!.inferred)
        assertFalse("白百合" in whiteForHeyu.items)
    }

    @Test
    fun enforcesNeighborVersionOffsetClothingSizesAndFurnitureGivingSets() {
        assertEquals(1_100_000L, NEIGHBOR_VERSION_OFFSET)
        assertEquals(1_160_371L, neighborVersionId(60_371L))
        assertEquals(1_160_515L, givenItemId(60_515L, isClothing = true))
        assertEquals(2_235L, givenItemId(2_235L, isClothing = false))

        assertEquals(mapOf("large" to "L", "medium" to "M", "small" to "S"), NeighborGiftCatalog.NEIGHBOR_SIZES)
        assertEquals(setOf(NeighborBodySize.MEDIUM, NeighborBodySize.SMALL), allowedSizes("bottoms"))
        assertEquals(setOf(NeighborBodySize.MEDIUM, NeighborBodySize.SMALL), allowedSizes("footwear"))
        assertEquals(
            setOf(NeighborBodySize.LARGE, NeighborBodySize.MEDIUM, NeighborBodySize.SMALL),
            allowedSizes("headwear"),
        )
        assertEquals("M/S", limitedSizes("bottoms"))
        assertEquals("M/S", limitedSizes("footwear"))
        assertEquals("", limitedSizes("tops"))

        // 结合真实图鉴校验大体型多杰朗禁穿下装/鞋子，中等体型蛮蛮/云果可穿
        val catalog = loadRealCatalog(withLiving = true)
        val hat = catalog.livingByName["露草斗笠"]!!
        val shoe = catalog.livingByName["骄阳橙运动鞋"]!!
        val pants = catalog.livingByName["青栀花裤"]!!
        val playerOnlyDress = catalog.livingByName["越桃花开连衣裙"]!!

        assertTrue(isGiftable(hat, NeighborBodySize.LARGE))
        assertFalse(isGiftable(shoe, NeighborBodySize.LARGE))
        assertTrue(isGiftable(shoe, NeighborBodySize.MEDIUM))
        assertTrue(isGiftable(shoe, NeighborBodySize.SMALL))
        assertFalse(isGiftable(pants, NeighborBodySize.LARGE))
        assertTrue(isGiftable(pants, NeighborBodySize.MEDIUM))
        assertFalse(playerOnlyDress.item.neighbor)
        assertFalse(isGiftable(playerOnlyDress, NeighborBodySize.MEDIUM))

        val redYunguo = catalog.giftTagItems("红色", "yunguo")!!.items.toSet()
        val redDorjelang = catalog.giftTagItems("红色", "dorjelang")!!.items.toSet()
        val excludedForLarge = redYunguo - redDorjelang
        assertTrue(excludedForLarge.isNotEmpty())
        assertTrue(
            excludedForLarge.all { name ->
                val kind = catalog.livingByName[name]!!.item.kind
                kind == "bottoms" || kind == "footwear"
            },
        )

        // 精确校验 6 件 SEEN_TO_GIVE 与 21 件 SEEN_REFUSED 及 3 个 REWARDS 来源
        assertEquals(6, NeighborGiftCatalog.SEEN_TO_GIVE.size)
        assertEquals(21, NeighborGiftCatalog.SEEN_REFUSED.size)
        assertEquals(3, NeighborGiftCatalog.REWARDS.size)

        for (name in NeighborGiftCatalog.SEEN_REFUSED) {
            assertEquals(
                "SEEN_REFUSED item $name must be REFUSED even with craft",
                FurnitureGiving.REFUSED,
                furnitureGiving(name = name, kind = "seating", sell = 100, sources = emptyList(), hasCraft = true),
            )
        }
        for (name in NeighborGiftCatalog.SEEN_TO_GIVE) {
            assertEquals(
                "SEEN_TO_GIVE item $name must be CAN even with reward source and no craft",
                FurnitureGiving.CAN,
                furnitureGiving(
                    name = name,
                    kind = "home-goods",
                    sell = 100,
                    sources = listOf("完成相关备忘事项"),
                    hasCraft = false,
                ),
            )
        }

        // 结合真实 furniture.json 校验各类边界家具
        val realRefused = listOf(
            "花野栖居浴缸", "公园拱桥", "简木斜坡", "银杏叶长椅",
            "红色复古邮筒", "粉兔懒人沙发", "硕果云云相片", "花栖礼盒雪橇",
        )
        for (name in realRefused) {
            val item = catalog.livingByName[name]?.item
            assertNotNull("Missing furniture $name in furniture.json", item)
            assertEquals("Expected $name to be REFUSED", FurnitureGiving.REFUSED, furnitureGiving(item!!))
        }
        val realCan = listOf("映央小圆桌", "手工图桌", "五角星灯柱", "趣味积木组", "蓝色拼花瓷浴缸", "不知寒梅浴桶")
        for (name in realCan) {
            val item = catalog.livingByName[name]?.item
            assertNotNull("Missing furniture $name in furniture.json", item)
            assertEquals("Expected $name to be CAN", FurnitureGiving.CAN, furnitureGiving(item!!))
        }
        for (name in listOf("大型寄售架", "夕阳流沙瓶")) {
            val item = catalog.livingByName[name]?.item
            assertNotNull("Missing furniture $name in furniture.json", item)
            assertEquals("Expected $name to be UNSURE", FurnitureGiving.UNSURE, furnitureGiving(item!!))
        }

        // 鹤玉「浴缸」清单应将花野栖居浴缸归入 refused，并保持可赠清单纯净
        val tubs = catalog.giftTagItems("浴缸", "heyu")!!
        assertEquals(listOf("花野栖居浴缸"), tubs.refused)
        assertTrue(tubs.unsure.isEmpty())
        assertTrue("不知寒梅浴桶" in tubs.items)
        assertTrue("蓝色拼花瓷浴缸" in tubs.items)
        assertTrue("沐芒浴缸" in tubs.items)
        assertFalse("花野栖居浴缸" in tubs.items)
        assertEquals(tubs.items.size + 1, tubs.totalCount)
        assertFalse("花野栖居浴缸" in giftTagSamples(listOf("花野栖居浴缸"), tubs))
    }

    @Test
    fun solvesTenNeighborBitmaskDpWithoutDuplicateAssignmentsAndResolvesMaterialConflicts() {
        // 10 位友邻同时规划，每人仅有 1 件共享与 1 件备选，单件库存不得重复分配给多人
        val ids = listOf(
            "manna", "medowlyn", "rebella", "isaki", "yunguo",
            "dorjelang", "msafiri", "harpeno", "tika", "heyu",
        )
        val receivers = ids.mapIndexed { idx, id ->
            val preferred = listOf("公共件", "专属_$idx")
            receiver(id, listOf(like("标签_$idx", preferred)))
        }
        val bag = LinkedHashMap<String, Pair<Int, Double?>>()
        bag["公共件"] = 1 to 10.0
        for (idx in ids.indices) {
            bag["专属_$idx"] = 1 to (20.0 + idx)
        }

        val plan = NeighborGiftPlanEngine.solveGiftPlan(receivers, supply(bag = bag), PlanObjective.COST)
        assertEquals(10, plan.gifts.size)
        assertEquals(1, NeighborGiftPlanEngine.giftPieces(plan, "公共件", GiftSource.BAG))
        val assignedNames = plan.gifts.values.map { it.name }
        assertEquals(10, assignedNames.toSet().size)
        assertEquals(0, plan.visits)

        // 当公共件库存增加到 3 时，恰好分配给最贵的 3 位（减少总花费）
        bag["公共件"] = 3 to 10.0
        val plan3 = NeighborGiftPlanEngine.solveGiftPlan(receivers, supply(bag = bag), PlanObjective.COST)
        assertEquals(10, plan3.gifts.size)
        assertEquals(3, NeighborGiftPlanEngine.giftPieces(plan3, "公共件", GiftSource.BAG))

        // 共享材料冲突退让：甲选柜子(耗8木/16元)与乙选桌子(耗7木/14元)共需15木 > 仅10木，应退让为甲架子(3木/60元)+乙桌子(7木/14元)
        val a = receiver("a", listOf(like("木", listOf("柜子", "架子"))))
        val b = receiver("b", listOf(like("木", listOf("桌子"))))
        val made = mapOf(
            "柜子" to MadeGift(GiftSource.CRAFT, mapOf("30104" to 8), 16.0),
            "架子" to MadeGift(GiftSource.CRAFT, mapOf("30104" to 3), 60.0),
            "桌子" to MadeGift(GiftSource.CRAFT, mapOf("30104" to 7), 14.0),
        )
        val conflictPlan = NeighborGiftPlanEngine.solveGiftPlan(
            receivers = listOf(a, b),
            supply = supply(made = made, materials = mapOf("30104" to 10)),
            objective = PlanObjective.COST,
        )
        assertEquals("架子", conflictPlan.gifts["a"]?.name)
        assertEquals("桌子", conflictPlan.gifts["b"]?.name)
        assertEquals(74.0, conflictPlan.cost, 0.001)

        // keepLast 保护最后一件家具不送出
        val keepSupply = GiftSupply(
            ids = mapOf("桌子" to "t1"),
            bag = mapOf("桌子" to HeldGift(id = "t1", count = 2, value = 12.0, keepLast = true)),
        )
        val keepPlan = NeighborGiftPlanEngine.solveGiftPlan(
            listOf(receiver("x", listOf(like("木", listOf("桌子")))), receiver("y", listOf(like("木", listOf("桌子"))))),
            keepSupply,
            PlanObjective.COST,
        )
        assertEquals(1, keepPlan.gifts.size)
        assertEquals(1, NeighborGiftPlanEngine.spareCount(keepSupply.bag.getValue("桌子")))
    }

    @Test
    fun switchesCleanlyBetweenCostAndVisitsObjectivesAndHonorsPurchaseQuota() {
        val a = receiver("a", listOf(like("白色", listOf("杯子", "水缸"))))
        val b = receiver("b", listOf(like("水景", listOf("水缸"))))
        val c = receiver("c", listOf(like("木制", listOf("黑板", "木架"))))
        val d = receiver("d", listOf(like("运动", listOf("黑板"))))
        val shop = mapOf("杯子" to 50.0, "水缸" to 380.0, "黑板" to 230.0, "木架" to 20.0)

        val costPlan = NeighborGiftPlanEngine.solveGiftPlan(
            receivers = listOf(a, b, c, d),
            supply = supply(shop = shop, purchases = 5),
            objective = PlanObjective.COST,
        )
        assertEquals("杯子", costPlan.gifts["a"]?.name)
        assertEquals("水缸", costPlan.gifts["b"]?.name)
        assertEquals("木架", costPlan.gifts["c"]?.name)
        assertEquals("黑板", costPlan.gifts["d"]?.name)
        assertEquals(680.0, costPlan.cost, 0.001)
        assertEquals(4, costPlan.visits)

        val visitsPlan = NeighborGiftPlanEngine.solveGiftPlan(
            receivers = listOf(a, b, c, d),
            supply = supply(shop = shop, purchases = 5),
            objective = PlanObjective.VISITS,
        )
        assertEquals("水缸", visitsPlan.gifts["a"]?.name)
        assertEquals("水缸", visitsPlan.gifts["b"]?.name)
        assertEquals("黑板", visitsPlan.gifts["c"]?.name)
        assertEquals("黑板", visitsPlan.gifts["d"]?.name)
        assertEquals(1220.0, visitsPlan.cost, 0.001)
        assertEquals(2, visitsPlan.visits)

        // 当日购买上限为 3 时最多买 3 件，上限为 0 时不买
        val four = listOf("a", "b", "c", "d").map { id -> receiver(id, listOf(like("白色", listOf("杯子")))) }
        val capped = NeighborGiftPlanEngine.solveGiftPlan(four, supply(shop = mapOf("杯子" to 50.0), purchases = 3), PlanObjective.VISITS)
        assertEquals(3, capped.gifts.size)
        assertEquals(1, capped.visits)
        assertEquals(150.0, capped.cost, 0.001)

        val zeroCap = NeighborGiftPlanEngine.solveGiftPlan(four, supply(shop = mapOf("杯子" to 50.0), purchases = 0), PlanObjective.COST)
        assertTrue(zeroCap.gifts.isEmpty())
    }

    @Test
    fun appliesPr1904HeyuDoubleTagEmpiricalCreditsWithoutLeakingAcrossNeighborsOrTags() {
        assertEquals(8, NeighborGiftPlanEngine.OBSERVED_CREDITS.size)

        // 1. 鹤玉：蓝色拼花瓷浴缸 & 沐芒浴缸 -> 实测计入「白色」；不知寒梅浴桶 -> 实测计入「浴缸」
        assertEquals(ObservedCredit("白色", "浴缸"), NeighborGiftPlanEngine.observedGiftCredit("heyu", "蓝色拼花瓷浴缸"))
        assertEquals(ObservedCredit("白色", "浴缸"), NeighborGiftPlanEngine.observedGiftCredit("heyu", "沐芒浴缸"))
        assertEquals(ObservedCredit("浴缸", "白色"), NeighborGiftPlanEngine.observedGiftCredit("heyu", "不知寒梅浴桶"))

        for (whiteTub in listOf("蓝色拼花瓷浴缸", "沐芒浴缸")) {
            val have = supply(bag = mapOf(whiteTub to (1 to 10.0)))
            // 白色已解锁、浴缸未解锁 -> 实测仍计入白色（非新喜好，不标 doubtful）
            val whiteFoundReceiver = receiver(
                "heyu",
                listOf(like("浴缸", listOf(whiteTub), found = false), like("白色", listOf(whiteTub), found = true)),
            )
            val regularGift = NeighborGiftPlanEngine.solveGiftPlan(listOf(whiteFoundReceiver), have, PlanObjective.COST).gifts["heyu"]!!
            assertEquals(whiteTub, regularGift.name)
            assertEquals("白色", regularGift.match.name)
            assertFalse(regularGift.fresh)
            assertFalse(regularGift.doubtful)

            // 白色未解锁、浴缸已解锁 -> 实测计入白色（fresh=true，但保留 doubtful=true 待确认）
            val whiteLockedReceiver = receiver(
                "heyu",
                listOf(like("浴缸", listOf(whiteTub), found = true), like("白色", listOf(whiteTub), found = false)),
            )
            val freshGift = NeighborGiftPlanEngine.solveGiftPlan(listOf(whiteLockedReceiver), have, PlanObjective.COST).gifts["heyu"]!!
            assertEquals("白色", freshGift.match.name)
            assertTrue(freshGift.fresh)
            assertTrue(freshGift.doubtful)
        }

        // 2. 白色已解锁、浴缸未解锁：即便不知寒梅浴桶更贵，也优先选它来解锁「浴缸」，且保留 doubtful=true、lowerPriority=false
        val baths = listOf("蓝色拼花瓷浴缸", "沐芒浴缸", "不知寒梅浴桶")
        val heyu = receiver("heyu", listOf(like("白色", baths, found = true), like("浴缸", baths, found = false)))
        val hopedPlum = NeighborGiftPlanEngine.hopedFor(heyu, "不知寒梅浴桶")!!
        assertEquals("浴缸", hopedPlum.match.name)
        assertTrue(hopedPlum.fresh)
        assertTrue(hopedPlum.doubtful)
        assertFalse("Observed hit must NOT incur DOUBT penalty", hopedPlum.lowerPriority)

        val bathPlan = NeighborGiftPlanEngine.solveGiftPlan(
            listOf(heyu),
            supply(bag = mapOf("蓝色拼花瓷浴缸" to (1 to 10.0), "沐芒浴缸" to (1 to 20.0), "不知寒梅浴桶" to (1 to 90.0))),
            PlanObjective.COST,
        ).gifts["heyu"]!!
        assertEquals("不知寒梅浴桶", bathPlan.name)
        assertEquals("浴缸", bathPlan.match.name)
        assertTrue(bathPlan.fresh)
        assertTrue(bathPlan.doubtful)

        // 3. 实测命中与单一匹配同档按价格比拼；未记录(unsure=true)仍降档扣 DOUBT
        for (goal in listOf(PlanObjective.COST, PlanObjective.VISITS)) {
            fun pickFor(waterPrice: Double, tubUnsure: Boolean): GiftChoice {
                val r = receiver(
                    "heyu",
                    listOf(
                        like("白色", listOf("不知寒梅浴桶", "未实测浴缸"), found = true),
                        like("浴缸", listOf("不知寒梅浴桶", "未实测浴缸"), found = false, unsure = tubUnsure),
                        like("水景", listOf("水缸"), found = false),
                    ),
                )
                return NeighborGiftPlanEngine.solveGiftPlan(
                    listOf(r),
                    supply(bag = mapOf("不知寒梅浴桶" to (1 to 114.0), "水缸" to (1 to waterPrice), "未实测浴缸" to (1 to 1.0))),
                    goal,
                ).gifts["heyu"]!!
            }
            val cheaperPlum = pickFor(waterPrice = 150.0, tubUnsure = false)
            assertEquals("不知寒梅浴桶", cheaperPlum.name)
            assertTrue(cheaperPlum.doubtful)

            val cheaperWater = pickFor(waterPrice = 75.0, tubUnsure = false)
            assertEquals("水缸", cheaperWater.name)
            assertFalse(cheaperWater.doubtful)

            val unsureFallsBack = pickFor(waterPrice = 150.0, tubUnsure = true)
            assertEquals("水缸", unsureFallsBack.name)
        }

        // 4. observedOverlap 严格不跨友邻、不跨物品、不跨标签对、不在单标签时误触发
        val tubLike = like("浴缸", listOf("沐芒浴缸"), found = false)
        val whiteLike = like("白色", listOf("沐芒浴缸"), found = true)
        val waterLike = like("水景", listOf("沐芒浴缸"), found = true)

        assertNotNull(NeighborGiftPlanEngine.observedOverlap("heyu", "沐芒浴缸", listOf(tubLike, whiteLike)))
        assertNull(NeighborGiftPlanEngine.observedOverlap("manna", "沐芒浴缸", listOf(tubLike, whiteLike)))
        assertNull(NeighborGiftPlanEngine.observedOverlap("heyu", "未实测浴缸", listOf(tubLike, whiteLike)))
        assertNull(NeighborGiftPlanEngine.observedOverlap("heyu", "沐芒浴缸", listOf(tubLike, waterLike)))
        assertNull(NeighborGiftPlanEngine.observedOverlap("heyu", "沐芒浴缸", listOf(tubLike)))

        // 5. 结合真实资产验证全部 8 条 OBSERVED_CREDITS 均命中双标签且生成正确的 HIT / MISS 提示
        val catalog = loadRealCatalog(withLiving = true)
        for (record in NeighborGiftPlanEngine.OBSERVED_CREDITS) {
            val baseReceiver = catalog.buildReceiver(record.neighborId)!!
            val matchingLikes = baseReceiver.likes.filter { record.itemName in it.items }
            val matchingNames = matchingLikes.map { it.name }.toSet()
            assertTrue("${record.neighborId}/${record.itemName} must match credited '${record.credited}'", record.credited in matchingNames)
            assertTrue("${record.neighborId}/${record.itemName} must match other '${record.other}'", record.other in matchingNames)

            val hitHint = giftUnlockHint(baseReceiver, GiftReaction.LIKE, "#${record.credited}", record.itemName)
            assertEquals(GiftUnlockHint.Possible(by = record.other, observed = ObservedCreditOutcome.HIT), hitHint)

            val missHint = giftUnlockHint(baseReceiver, GiftReaction.LIKE, "#${record.other}", record.itemName)
            assertEquals(GiftUnlockHint.Possible(by = record.credited, observed = ObservedCreditOutcome.MISS), missHint)
        }
    }

    @Test
    fun ordersPreferenceItemsAndComputesOutfitsToPrepareWithEmpiricalObservations() {
        // 1. orderPreferenceItems：unlockRank (0=clear/hit, 1=inferred/possible, 2=miss/blocked) -> stocked desc -> price asc (null last) -> isSuggested desc
        val hints = mapOf<String, GiftUnlockHint>(
            "实测命中无货低价" to GiftUnlockHint.Possible(by = "白色", observed = ObservedCreditOutcome.HIT),
            "明确可解有货高价" to GiftUnlockHint.Clear,
            "明确可解无货无价" to GiftUnlockHint.Clear,
            "明确可解无货推荐" to GiftUnlockHint.Clear,
            "推测花色有货" to GiftUnlockHint.Inferred,
            "未实测重叠" to GiftUnlockHint.Possible(by = "其他"),
            "实测未命中有货" to GiftUnlockHint.Possible(by = "白色", observed = ObservedCreditOutcome.MISS),
            "反感阻塞有货" to GiftUnlockHint.Blocked(byTagOrItem = "塑料", reaction = GiftReaction.DISLIKE),
        )
        val stocked = setOf("明确可解有货高价", "推测花色有货", "实测未命中有货", "反感阻塞有货")
        val prices = mapOf(
            "实测命中无货低价" to 12.0,
            "明确可解有货高价" to 44.0,
            "明确可解无货推荐" to 12.0,
            "推测花色有货" to 2.0,
            "未实测重叠" to 5.0,
            "实测未命中有货" to 10.0,
            "反感阻塞有货" to 1.0,
        )
        val ordered = NeighborGiftPlanEngine.orderPreferenceItems(
            items = hints.keys.toList(),
            hints = hints,
            stockedLookup = { it in stocked },
            priceLookup = { prices[it] },
            suggested = "明确可解无货推荐",
        )
        assertEquals(
            listOf(
                "明确可解有货高价", // rank=0, stocked=true
                "明确可解无货推荐", // rank=0, stocked=false, price=12, suggested=true
                "实测命中无货低价", // rank=0, stocked=false, price=12, suggested=false
                "明确可解无货无价", // rank=0, stocked=false, price=null
                "推测花色有货",     // rank=1, stocked=true
                "未实测重叠",       // rank=1, stocked=false
                "反感阻塞有货",     // rank=2, stocked=true, price=1
                "实测未命中有货",   // rank=2, stocked=true, price=10
            ),
            ordered.map { it.name },
        )

        // 2. outfitsToPrepare：蛮蛮「拖鞋」跳过实测计入「黑色」的黑色暖绒拖鞋，其他友邻不跳过
        val catalog = loadRealCatalog(withLiving = true)
        val blackSlipper = "黑色暖绒拖鞋"
        val mannaLikes = listOf(
            like("黑色", listOf(blackSlipper), found = true),
            like("拖鞋", listOf(blackSlipper), found = false),
        )
        assertTrue(
            NeighborGiftPlanEngine.outfitsToPrepare(
                receiver = receiver("manna", mannaLikes),
                supply = supply(),
                livingByName = catalog.livingByName,
                ownedClothingIds = emptySet(),
            ).isEmpty(),
        )
        val otherPrepared = NeighborGiftPlanEngine.outfitsToPrepare(
            receiver = receiver("other", mannaLikes),
            supply = supply(),
            livingByName = catalog.livingByName,
            ownedClothingIds = emptySet(),
        )
        assertEquals(1, otherPrepared.size)
        assertEquals("拖鞋", otherPrepared[0].gift)
        assertEquals(blackSlipper, otherPrepared[0].item.name)

        // 3. outfitsToPrepare：绵朵莉「连衣裙」将实测命中的冬日雪宴裙视同无歧义（doubtful=false）
        val winterDress = catalog.livingByName["冬日雪宴裙"]!!.item
        val redDress = catalog.livingByName["榴红背带裙"]!!.item
        val medowlynReceiver = receiver(
            "medowlyn",
            listOf(
                like("蓝色", listOf(winterDress.name), found = true),
                like("连衣裙", listOf(winterDress.name, redDress.name), found = false),
            ),
        )
        // 背包已有冬日雪宴裙友邻版 -> 无需再准备
        assertTrue(
            NeighborGiftPlanEngine.outfitsToPrepare(
                receiver = medowlynReceiver,
                supply = supply(bag = mapOf(winterDress.name to (1 to 100.0))),
                livingByName = catalog.livingByName,
                ownedClothingIds = emptySet(),
            ).isEmpty(),
        )
        // 仅拥有冬日雪宴裙普通款 -> 推荐准备冬日雪宴裙（owned=true 优先）
        val preferOwned = NeighborGiftPlanEngine.outfitsToPrepare(
            receiver = medowlynReceiver,
            supply = supply(),
            livingByName = catalog.livingByName,
            ownedClothingIds = setOf(winterDress.id),
        )
        assertEquals(listOf(OutfitToPrepare("连衣裙", winterDress, owned = true)), preferOwned)
    }

    @Test
    fun reportsDislikeRefusalBlockingHintAndProtectsPreferenceStoreUndo() {
        // 1. PR #1873：反感退回阻断（不消耗当日次数）优先于最喜爱与喜欢；点名最喜爱优先于一般标签
        val green = like("绿色", listOf("椅子", "竹椅", "台灯", "牛油果"), inferred = setOf("绿花"))
        val bamboo = like("竹制", listOf("竹椅", "台灯"), found = true)
        val favorite = like("牛油果", listOf("牛油果"), reaction = GiftReaction.LOVE, key = "30265")
        val plasticDislike = dislike("塑料", listOf("台灯"))
        val r = receiver("a", listOf(green, bamboo, favorite), dislikes = listOf(plasticDislike))

        val hints = giftUnlockHints(r, GiftReaction.LIKE, "#绿色")
        assertEquals(GiftUnlockHint.Clear, hints["椅子"])
        assertEquals(GiftUnlockHint.Possible(by = "竹制", observed = null), hints["竹椅"])
        assertEquals(
            GiftUnlockHint.Blocked(byTagOrItem = "塑料", reaction = GiftReaction.DISLIKE, consumesDailyAttempt = false),
            hints["台灯"],
        )
        assertEquals(
            GiftUnlockHint.Blocked(byTagOrItem = "牛油果", reaction = GiftReaction.LOVE, consumesDailyAttempt = true),
            hints["牛油果"],
        )
        assertEquals(GiftUnlockHint.Inferred, hints["绿花"])
        assertEquals(GiftUnlockHint.Clear, giftUnlockHint(r, GiftReaction.LOVE, "30265", "牛油果"))
        assertTrue(giftUnlockHints(r, GiftReaction.DISLIKE, "#塑料").isEmpty())

        // 整体送礼提示：命中不喜欢时直接返回不消耗当日次数的 Blocked(DISLIKE)
        val directBlocked = giftUnlockHint(r, "台灯")
        assertEquals(
            GiftUnlockHint.Blocked(byTagOrItem = "塑料", reaction = GiftReaction.DISLIKE, consumesDailyAttempt = false),
            directBlocked,
        )
        // 反感物品即便同时在最喜爱中也绝不被推荐
        val plan = NeighborGiftPlanEngine.solveGiftPlan(listOf(r), supply(bag = mapOf("台灯" to (2 to 1.0))), PlanObjective.COST)
        assertTrue(plan.gifts.isEmpty())

        // dislikeTests 优先选择未同时命中喜爱的背包物品
        val tests = NeighborGiftPlanEngine.dislikeTests(
            receiver = receiver("heyu", listOf(like("绿色", listOf("斗笠"))), dislikes = listOf(dislike("古典", listOf("斗笠", "屏风")))),
            supply = supply(bag = mapOf("斗笠" to (1 to 1.0), "屏风" to (1 to 42.0))),
        )
        assertEquals(listOf(DislikeTest(key = "#古典", name = "古典", item = "屏风")), tests)

        // 2. NeighborPreferenceStore：按账号隔离 + giftKey + markPreferenceFound 撤销守卫 + 落盘恢复
        assertEquals("30109", giftKey(30109L, "竹子"))
        assertEquals("#浴缸", giftKey(null, "浴缸"))

        val dir = tempFolder.newFolder("neighbor_prefs")
        val store = NeighborPreferenceStore(storageDir = dir)
        store.setActiveAccount("CN:10001")
        assertTrue(store.setPreference("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸", false))
        assertEquals(FoundState.LOCKED, store.getFoundState("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))

        // 标记已解锁并返回撤销句柄；重复标记返回 null
        val handle = store.markPreferenceFound("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸")
        assertNotNull(handle)
        assertNull(store.markPreferenceFound("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))
        assertEquals(true, store.getPreference("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))
        // 账号隔离：另一账号不受影响
        assertNull(store.getPreference("CN:10002", "heyu", GiftReaction.LIKE, "#浴缸"))

        // 切换活跃账号后尝试撤销旧账号句柄 -> 拒绝回滚，保护跨账号数据
        store.setActiveAccount("CN:10002")
        assertFalse(store.undo(handle!!))
        assertEquals(true, store.getPreference("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))

        // 切回原账号后撤销 -> 精准还原为 false；再次撤销安全幂等返回 false
        store.setActiveAccount("CN:10001")
        assertTrue(store.undo(handle))
        assertEquals(false, store.getPreference("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))
        assertFalse(store.undo(handle))

        // 手动编辑保护：标记为 true 后被用户手动改回 null（未记录），撤销不得覆盖手动编辑
        assertTrue(store.setPreference("CN:10001", "yunguo", GiftReaction.LOVE, "30109", false))
        val editedHandle = store.markPreferenceFound("CN:10001", "yunguo", GiftReaction.LOVE, "30109")!!
        assertTrue(store.setPreference("CN:10001", "yunguo", GiftReaction.LOVE, "30109", null))
        assertFalse(store.undo(editedHandle))
        assertNull(store.getPreference("CN:10001", "yunguo", GiftReaction.LOVE, "30109"))

        // 从未记录状态标记为 true 后撤销 -> 还原为 null（isPreferenceFound == false）
        val unknownHandle = store.markPreferenceFound("CN:10001", "manna", GiftReaction.LIKE, "#拖鞋")!!
        assertTrue(store.undo(unknownHandle))
        assertNull(store.getPreference("CN:10001", "manna", GiftReaction.LIKE, "#拖鞋"))
        assertFalse(store.isPreferenceFound("CN:10001", "manna", GiftReaction.LIKE, "#拖鞋"))

        // 重新加载磁盘目录，验证落盘持久化完好
        assertTrue(store.setPreference("CN:10001", "heyu", GiftReaction.LIKE, "#白色", true))
        val reloaded = NeighborPreferenceStore(storageDir = dir)
        assertEquals(true, reloaded.getPreference("CN:10001", "heyu", GiftReaction.LIKE, "#白色"))
        assertEquals(false, reloaded.getPreference("CN:10001", "heyu", GiftReaction.LIKE, "#浴缸"))
    }

    @Test
    fun neighborPreferenceStoreHashesAccountFilenamesAndNeverLeaksUidInPathsLogsOrStorageErrors() {
        val dir = tempFolder.newFolder("neighbor_prefs_privacy")
        val rawAccountId = "CN:123456789"
        val hashedAccountId = "acct_deadbeefcafe0042"

        // 1. 路径路由校验：default -> default.json；acct_<16-hex> -> accounts/<id>.json；其余账号 -> accounts/pref_<32-hex>.json
        assertEquals(File(dir, "default.json"), NeighborPreferenceStore.accountFileFor(dir, "default"))
        assertEquals(
            File(File(dir, "accounts"), "$hashedAccountId.json"),
            NeighborPreferenceStore.accountFileFor(dir, hashedAccountId),
        )
        val expectedRawFile = File(
            File(dir, "accounts"),
            "pref_${sha256ShortHex(rawAccountId, hexLength = 32)}.json",
        )
        assertEquals(expectedRawFile, NeighborPreferenceStore.accountFileFor(dir, rawAccountId))

        // 2. 持久化三种账号并校验磁盘上绝不出现含 "123456789" 或 "CN" 的文件/目录
        val store = NeighborPreferenceStore(storageDir = dir)
        assertTrue(store.setPreference("default", "heyu", GiftReaction.LIKE, "#浴缸", true))
        assertTrue(store.setPreference(hashedAccountId, "manna", GiftReaction.LIKE, "#拖鞋", true))
        assertTrue(store.setPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#白色", true))
        assertTrue(store.setPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#浴缸", false))
        assertTrue(expectedRawFile.isFile)

        fun assertNoPlaintextUidOnDisk() {
            val entries = dir.walkTopDown().drop(1).toList()
            assertTrue("Expected persisted files under $dir", entries.isNotEmpty())
            for (entry in entries) {
                val relPath = entry.relativeTo(dir).path
                assertFalse("Leaked raw UID in path: $relPath", relPath.contains("123456789"))
                assertFalse("Leaked CN prefix in path: $relPath", relPath.contains("CN", ignoreCase = true))
            }
        }
        assertNoPlaintextUidOnDisk()

        // 正常重新加载应完整恢复数据
        val healthyReload = NeighborPreferenceStore(storageDir = dir)
        assertEquals(true, healthyReload.getPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#白色"))
        assertEquals(false, healthyReload.getPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#浴缸"))
        assertEquals(true, healthyReload.getPreference(hashedAccountId, "manna", GiftReaction.LIKE, "#拖鞋"))
        assertEquals(true, healthyReload.getPreference("default", "heyu", GiftReaction.LIKE, "#浴缸"))
        assertNull(healthyReload.lastStorageError.value)

        // 3. 破坏主文件与 .bak 触发双损坏告警/错误，验证 lastStorageError 与 Timber 日志均不泄露明文 UID 或 CN
        expectedRawFile.writeText("{corrupted-primary", Charsets.UTF_8)
        AtomicFileStore.backupFileFor(expectedRawFile).writeText("{corrupted-backup", Charsets.UTF_8)

        val logs = CopyOnWriteArrayList<String>()
        val recordingTree = object : Timber.Tree() {
            override fun log(priority: Int, tag: String?, message: String, t: Throwable?) {
                logs += message
            }
        }
        Timber.plant(recordingTree)
        try {
            val corruptedStore = NeighborPreferenceStore(storageDir = dir)
            assertNull(corruptedStore.getPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#白色"))
            // 双损坏写阻断路径也必须保持脱敏 storeName
            assertFalse(corruptedStore.setPreference(rawAccountId, "heyu", GiftReaction.LIKE, "#白色", true))

            val errorInfo = corruptedStore.lastStorageError.value
            assertNotNull("Expected StorageErrorInfo on dual corruption", errorInfo)
            val err = errorInfo!!
            val errSerialized = err.toString()
            assertFalse("StorageErrorInfo leaked raw UID: $errSerialized", errSerialized.contains("123456789"))
            assertFalse("StorageErrorInfo message leaked CN: ${err.message}", err.message.contains("CN"))
            assertFalse(
                "StorageErrorInfo path leaked CN: ${err.path}",
                err.path.removePrefix(dir.absolutePath).contains("CN", ignoreCase = true),
            )
            err.quarantinePath?.let { qp ->
                assertFalse("quarantinePath leaked raw UID: $qp", qp.contains("123456789"))
                assertFalse(
                    "quarantinePath leaked CN: $qp",
                    qp.removePrefix(dir.absolutePath).contains("CN", ignoreCase = true),
                )
            }
            err.backupQuarantinePath?.let { bqp ->
                assertFalse("backupQuarantinePath leaked raw UID: $bqp", bqp.contains("123456789"))
                assertFalse(
                    "backupQuarantinePath leaked CN: $bqp",
                    bqp.removePrefix(dir.absolutePath).contains("CN", ignoreCase = true),
                )
            }

            assertTrue("Expected Timber logs on corruption/block", logs.isNotEmpty())
            assertTrue(
                "Expected generic NeighborPreferenceStore storeName in logs: $logs",
                logs.any { it.contains("NeighborPreferenceStore ") && !it.contains("NeighborPreferenceStore(") },
            )
            for (line in logs) {
                assertFalse("Timber log leaked raw UID: $line", line.contains("123456789"))
                assertFalse("Timber log leaked CN accountId: $line", line.contains("CN:"))
            }
        } finally {
            Timber.uproot(recordingTree)
        }

        // 隔离留证文件与双损坏哨兵同样不得包含明文 UID 或 CN
        assertNoPlaintextUidOnDisk()
    }

    @Test
    fun pr1952_namedFavoriteOverridesDislikeTagForTikaExperimentBoxButBroadTagDoesNot() {
        val experimentBox = "果果乐实验箱"
        // 1. 构造缇卡：点名最爱「果果乐实验箱」(key="2244") + 一般喜欢 `#木制` + 反感分类 `#学术用品`
        val tika = receiver(
            id = "tika",
            likes = listOf(
                like(experimentBox, listOf(experimentBox), reaction = GiftReaction.LOVE, key = "2244", found = false),
                like("木制", listOf(experimentBox), reaction = GiftReaction.LIKE, key = "#木制", found = false),
            ),
            dislikes = listOf(
                dislike("学术用品", listOf(experimentBox), key = "#学术用品", found = false),
            ),
        )
        val opinions = NeighborGiftPlanEngine.opinionsOf(tika)
        assertEquals(GiftOpinion.LOVE, opinions[experimentBox])
        assertTrue(NeighborGiftPlanEngine.worthGiving(opinions.getValue(experimentBox)))
        assertEquals("2244", NeighborGiftPlanEngine.namedFavorite(tika.likes, experimentBox)?.key)

        // 规划器必须正常推荐「果果乐实验箱」且绝不将其作为反感试探礼物
        val bagSupply = supply(bag = mapOf(experimentBox to (1 to 108.0)))
        val plan = NeighborGiftPlanEngine.solveGiftPlan(listOf(tika), bagSupply, PlanObjective.COST)
        val tikaGift = plan.gifts["tika"]
        assertNotNull("Tika must be recommended named favorite $experimentBox", tikaGift)
        assertEquals(experimentBox, tikaGift!!.name)
        assertEquals("2244", tikaGift.match.key)
        assertTrue(tikaGift.fresh)
        assertTrue("Named favorite must never be proposed for dislike test", NeighborGiftPlanEngine.dislikeTests(tika, bagSupply).isEmpty())

        // 解锁提示：点名最爱为 Clear，一般标签 `#木制` 与反感标签 `#学术用品` 均被点名最爱阻断
        assertEquals(GiftUnlockHint.Clear, giftUnlockHint(tika, GiftReaction.LOVE, "2244", experimentBox))
        assertEquals(GiftUnlockHint.Clear, giftUnlockHint(tika, experimentBox))
        assertEquals(
            GiftUnlockHint.Blocked(byTagOrItem = experimentBox, reaction = GiftReaction.LOVE, consumesDailyAttempt = true),
            giftUnlockHint(tika, GiftReaction.LIKE, "#木制", experimentBox),
        )
        assertEquals(
            GiftUnlockHint.Blocked(byTagOrItem = experimentBox, reaction = GiftReaction.LOVE, consumesDailyAttempt = true),
            giftUnlockHint(tika, GiftReaction.DISLIKE, "#学术用品", experimentBox),
        )

        // 2. 结合真实资产验证缇卡档案中的「果果乐实验箱」可正常推荐
        val realCatalog = loadRealCatalog(withLiving = true)
        val realTika = realCatalog.buildReceiver(
            neighborId = "tika",
            found = mapOf(
                GiftReaction.LOVE to mapOf("2244" to false),
                GiftReaction.DISLIKE to mapOf("#学术用品" to false),
            ),
        )!!
        assertEquals(GiftOpinion.LOVE, NeighborGiftPlanEngine.opinionsOf(realTika)[experimentBox])
        val realPlan = NeighborGiftPlanEngine.solveGiftPlan(listOf(realTika), bagSupply, PlanObjective.COST)
        assertEquals(experimentBox, realPlan.gifts["tika"]?.name)

        // 3. 宽泛标签（`#` 开头）即使标记为 LOVE 也不得压过反感标签
        val broadTagReceiver = receiver(
            id = "heyu",
            likes = listOf(like("绿色", listOf("斗笠", "盆栽"), reaction = GiftReaction.LOVE, key = "#绿色")),
            dislikes = listOf(dislike("古典", listOf("斗笠"), key = "#古典")),
        )
        assertNull(NeighborGiftPlanEngine.namedFavorite(broadTagReceiver.likes, "斗笠"))
        assertEquals(GiftOpinion.MIXED, NeighborGiftPlanEngine.opinionsOf(broadTagReceiver)["斗笠"])
        val broadPlan = NeighborGiftPlanEngine.solveGiftPlan(
            listOf(broadTagReceiver),
            supply(bag = mapOf("斗笠" to (1 to 1.0), "盆栽" to (1 to 50.0))),
            PlanObjective.COST,
        )
        assertEquals("盆栽", broadPlan.gifts["heyu"]?.name)
    }

    @Test
    fun pr1952_fertilizerTagMigratesFromLegacyKeyPreservingTouchedLearnedAndUndo() {
        // 1. 真实资产与目录使用规范标签「肥料」（不再残留「肥料袋」）
        val catalog = loadRealCatalog(withLiving = true)
        val yunguo = catalog.neighbor("yunguo")!!
        val fertilizerEntry = yunguo.gifts.like.firstOrNull { it.name == "肥料" }
        assertNotNull("Expected yunguo like tag '肥料' in neighbors.json", fertilizerEntry)
        assertNull("Legacy tag '肥料袋' must be removed from neighbors.json", yunguo.gifts.like.firstOrNull { it.name == "肥料袋" })
        assertEquals("#肥料", giftKey(fertilizerEntry!!))
        assertEquals("肥料", preferenceByKey(yunguo, GiftReaction.LIKE, "#肥料")?.gift?.name)

        val tagItems = catalog.giftTagItems("肥料", "yunguo")
        assertNotNull("Expected giftTagItems for '肥料'", tagItems)
        assertTrue("速生促根肥" in tagItems!!.items)
        assertTrue("精品提质肥" in tagItems.items)
        assertTrue("硕果累累肥" in tagItems.items)
        assertTrue("肥料" in NeighborGiftCatalog.OTHER_WIKI_TAGS)
        assertFalse("肥料袋" in NeighborGiftCatalog.OTHER_WIKI_TAGS)

        // 2. 存储加载期迁移：保留 found / touched / sent.learned 撤销关系，且不误改其他友邻
        for (known in listOf(true, false)) {
            val dir = tempFolder.newFolder("fertilizer_migrate_$known")
            val accountId = "default"
            val file = NeighborPreferenceStore.accountFileFor(dir, accountId)
            val stamp = 1_766_000_000_000L
            file.writeText(
                """
                {
                  "schemaVersion": 1,
                  "updatedAtMs": $stamp,
                  "found": {
                    "yunguo": { "like": { "#肥料袋": $known } },
                    "other": { "like": { "#肥料袋": false } }
                  },
                  "touched": {
                    "yunguo": { "like": { "#肥料袋": $stamp } }
                  },
                  "sent": {
                    "yunguo": {
                      "day": "2026-12-23",
                      "gift": "30109",
                      "learned": { "kind": "like", "key": "#肥料袋" }
                    }
                  }
                }
                """.trimIndent(),
                Charsets.UTF_8,
            )

            val store = NeighborPreferenceStore(storageDir = dir, clock = { stamp + 1000L })
            store.setActiveAccount(accountId)
            assertEquals(known, store.getPreference(accountId, "yunguo", GiftReaction.LIKE, "#肥料"))
            assertNull(store.getPreference(accountId, "yunguo", GiftReaction.LIKE, "#肥料袋"))
            assertEquals(stamp, store.getTouchedAtMs(accountId, "yunguo", GiftReaction.LIKE, "#肥料"))
            assertNull(store.getTouchedAtMs(accountId, "yunguo", GiftReaction.LIKE, "#肥料袋"))
            assertEquals("#肥料", store.getSentGift(accountId, "yunguo")?.learned?.key)
            // 其他友邻的条目不受影响
            assertEquals(false, store.getPreference(accountId, "other", GiftReaction.LIKE, "#肥料袋"))

            // 迁移后的撤销关系仍可正常回滚已学习的 `#肥料`
            if (known) {
                assertTrue(store.undoSentGift(accountId, "yunguo"))
                assertNull(store.getPreference(accountId, "yunguo", GiftReaction.LIKE, "#肥料"))
                assertNull(store.getSentGift(accountId, "yunguo"))
            }
        }

        // 3. 若磁盘同时存在 `#肥料袋` 与独立的 `#肥料`：保留 `#肥料` 现值并清除旧送礼 learned，防误撤新标记
        val conflictDir = tempFolder.newFolder("fertilizer_migrate_both")
        val conflictFile = NeighborPreferenceStore.accountFileFor(conflictDir, "default")
        conflictFile.writeText(
            """
            {
              "schemaVersion": 1,
              "updatedAtMs": 2000,
              "found": {
                "yunguo": { "like": { "#肥料袋": true, "#肥料": false } }
              },
              "touched": {
                "yunguo": { "like": { "#肥料袋": 1000, "#肥料": 2000 } }
              },
              "sent": {
                "yunguo": {
                  "day": "2026-12-23",
                  "gift": "30109",
                  "learned": { "kind": "like", "key": "#肥料袋" }
                }
              }
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )
        val conflictStore = NeighborPreferenceStore(storageDir = conflictDir, clock = { 3000L })
        conflictStore.setActiveAccount("default")
        assertEquals(false, conflictStore.getPreference("default", "yunguo", GiftReaction.LIKE, "#肥料"))
        assertNull(conflictStore.getPreference("default", "yunguo", GiftReaction.LIKE, "#肥料袋"))
        assertEquals(2000L, conflictStore.getTouchedAtMs("default", "yunguo", GiftReaction.LIKE, "#肥料"))
        assertNull(conflictStore.getSentGift("default", "yunguo")?.learned)
    }
}
