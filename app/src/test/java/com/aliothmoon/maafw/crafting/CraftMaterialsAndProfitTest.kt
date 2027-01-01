package com.aliothmoon.maafw.crafting

import com.aliothmoon.maafw.backpack.BackpackInventoryState
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagSectionState
import com.aliothmoon.maafw.backpack.BagShelf
import com.aliothmoon.maafw.backpack.BagShelves
import com.aliothmoon.maafw.backpack.HeldCount
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.UnresolvedIngredientStack
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 104 种家具制作材料目录、货架路由、FIFO 区间可行性与制造利润单元测试（上游 PR #1609 / #1617 / #1635）。
 * 直接加载仓库内置 `app/src/main/assets/data/furniture.json` / `cooking_details.json` / `harvest_catalog.json`，
 * 零 Android 运行时 / Robolectric 依赖。
 */
class CraftMaterialsAndProfitTest {

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/furniture.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    private fun loadBundledCatalog(): CraftMaterialCatalog {
        val root = locateRepoRoot()
        return CraftMaterialCatalog.fromFiles(
            furnitureFile = File(root, "app/src/main/assets/data/furniture.json"),
            cookingDetailsFile = File(root, "app/src/main/assets/data/cooking_details.json"),
            harvestCatalogFile = File(root, "app/src/main/assets/data/harvest_catalog.json"),
        )
    }

    @Test
    fun `loads all 104 furniture materials including 30032 and items 2519 2520 2521`() {
        val catalog = loadBundledCatalog()
        val materials = catalog.craftMaterials
        assertEquals(104, materials.size)
        assertEquals(104, materials.map { it.id }.toSet().size)
        assertTrue(materials.all { it.id.all(Char::isDigit) && it.name.isNotBlank() })

        // 30128 在 furniture.json 中标注为「石制」，游戏内真实名称应映射为「碎石」
        assertEquals("碎石", catalog.materialName("30128"))

        // 活动材料 30032（新春红包封面）：在 104 材料目录内、归入 PLANTING、未入价表
        val envelope = catalog.craftMaterialsById["30032"]
        assertNotNull(envelope)
        assertEquals("新春红包封面", envelope!!.name)
        assertEquals(MaterialCategory.MATERIAL, envelope.category)
        assertEquals(0, envelope.quality)
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30032"))
        assertNull(catalog.materialSpec("30032"))

        // 校验 2519 / 2520 / 2521 三座新春红包塔配方
        val item2519 = catalog.itemById("2519")!!
        val item2520 = catalog.itemById("2520")!!
        val item2521 = catalog.itemById("2521")!!
        assertEquals("人和家顺红包塔", item2519.name)
        assertEquals(mapOf("30032" to 3), item2519.craft)
        assertEquals("从从容容红包塔", item2520.name)
        assertEquals(mapOf("30032" to 10), item2520.craft)
        assertEquals("万众一心红包塔", item2521.name)
        assertEquals(mapOf("30032" to 20), item2521.craft)

        // 其余 103 种家具材料均应具备有效回收价
        val pricedCount = materials.count { catalog.materialSpec(it.id)?.unitSellPrice(1) != null }
        assertEquals(103, pricedCount)
    }

    @Test
    fun `materialShelf routes cooking ingredients to INGREDIENTS creatures to CREATURES and others to PLANTING`() {
        val catalog = loadBundledCatalog()

        // 带烹饪标签的花、作物、鱼、海鲜 -> INGREDIENTS
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("50195")) // 白百合
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("56247")) // 寒霜冰凌花
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("30215")) // 小麦
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("30216")) // 奇异小麦
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("120068")) // 卷心菜
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("41006")) // 食蚊鱼
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("41019")) // 罗非鱼
        assertEquals(MaterialShelf.INGREDIENTS, catalog.materialShelf("43065")) // 梭子蟹

        // 昆虫等非烹饪生物 -> CREATURES
        assertEquals(MaterialShelf.CREATURES, catalog.materialShelf("44053")) // 步甲虫
        assertEquals(MaterialShelf.CREATURES, catalog.materialShelf("44090")) // 红裙伪珍蛱蝶

        // 木石矿、雪晶、杂草及活动材料 -> PLANTING
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30104")) // 碎木
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30128")) // 碎石
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30130")) // 铁矿石
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30136")) // 陨星矿石
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30299")) // 雪晶
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30300")) // 纯净雪花
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("50000")) // 杂草
        assertEquals(MaterialShelf.PLANTING, catalog.materialShelf("30032")) // 新春红包封面
    }

    @Test
    fun `heldCount and checkCrafts handle cooking stars unresolved stacks and event material 30032`() {
        val catalog = loadBundledCatalog()

        // 1. 局部料理盘点：41006 1★=8 但 2★/3★ 未读 -> HeldCount(8, UNBOUNDED)
        val partialCooking = CookingBackpackState(
            ingredients = mapOf("41006" to listOf(8, 0, 0), "50195" to listOf(0)),
            unreadLevels = mapOf("41006" to listOf(2, 3)),
            coverage = CookingBackpackState.COVERAGE_PARTIAL,
            updatedAtMs = 100L,
        )
        val emptyInventory = BackpackInventoryState()
        assertEquals(HeldCount(8, HeldCount.UNBOUNDED), catalog.heldCount(emptyInventory, partialCooking, "41006"))
        // 白百合明确清零 [0] 且无未读星级 -> 确认 HeldCount(0, 0)
        assertEquals(HeldCount.ZERO, catalog.heldCount(emptyInventory, partialCooking, "50195"))

        // 2. 百合盆栽（50195 ×5）：已读到 10 朵 + 另有一格未读清 -> 做 2 件肯定够（certainCount=2），单材料总数仍为 null
        val lilyPotted = catalog.itemByName("百合盆栽")!!
        val unresolvedLily = CookingBackpackState(
            ingredients = mapOf("50195" to listOf(10)),
            unresolved = listOf(UnresolvedIngredientStack(materialId = "50195", stars = 0)),
            coverage = CookingBackpackState.COVERAGE_PARTIAL,
            updatedAtMs = 200L,
        )
        val lilyEstimate = catalog.estimateCrafts(
            entries = listOf(CraftQueueEntry(lilyPotted.id, 2)),
            shelves = emptyInventory.toBagShelves(unresolvedLily),
        )
        assertEquals(2, lilyEstimate.possible[lilyPotted.id])
        assertEquals(1, lilyEstimate.materials.size)
        assertNull(lilyEstimate.materials[0].have)
        assertFalse(lilyEstimate.materials[0].short)

        // 3. 鱼形沙包（食蚊鱼×1 + 碎木×5 + 碎石×5）：食蚊鱼仅有一格未读清 -> 至少有 1 条，做 1 件=(1,1)，做 2 件=(1,2)
        val sandbag = catalog.itemByName("鱼形沙包")!!
        val invWoodStone = BackpackInventoryState(
            sections = mapOf(
                BagSectionId.PLANTING.key to BagSectionState(
                    items = mapOf("30104" to 99, "30128" to 99),
                    unknown = 0,
                    whole = true,
                    updatedAtMs = 300L,
                ),
            ),
        )
        val unreadFish = CookingBackpackState(
            unresolved = listOf(UnresolvedIngredientStack(materialId = "41006", stars = 0)),
            coverage = CookingBackpackState.COVERAGE_PARTIAL,
            updatedAtMs = 300L,
        )
        assertEquals(
            HeldCount(1, 1),
            catalog.checkCrafts(listOf(WantedCraft(sandbag.id, sandbag.craft, 1)), invWoodStone, unreadFish)
                .pieces[sandbag.id],
        )
        assertEquals(
            HeldCount(1, 2),
            catalog.checkCrafts(listOf(WantedCraft(sandbag.id, sandbag.craft, 2)), invWoodStone, unreadFish)
                .pieces[sandbag.id],
        )

        // 4. 活动材料 30032：扫到 6 个可做 2 座红包塔；空盘干净扫描 planting 后仍不可断定为 0（未知页签）
        val tower = catalog.itemByName("人和家顺红包塔")!!
        val scannedWithEnvelope = BagShelves(
            sections = mapOf(
                BagSectionId.PLANTING to BagShelf(atMs = 1L, unknown = 0, whole = true, counts = mapOf("30032" to 6)),
            ),
        )
        val scannedEmptyPlanting = BagShelves(
            sections = mapOf(
                BagSectionId.PLANTING to BagShelf(atMs = 1L, unknown = 0, whole = true, counts = emptyMap()),
            ),
        )
        assertEquals(
            2,
            catalog.estimateCrafts(listOf(CraftQueueEntry(tower.id, 3)), scannedWithEnvelope).possible[tower.id],
        )
        assertNull(
            catalog.estimateCrafts(listOf(CraftQueueEntry(tower.id, 3)), scannedEmptyPlanting).possible[tower.id],
        )
    }

    @Test
    fun `fifo interval piecesOf propagates Infinity without overflow and respects queue order`() {
        val catalog = loadBundledCatalog()
        val sandbag = catalog.itemByName("鱼形沙包")!! // 碎木×5, 碎石×5, 食蚊鱼×1
        val table = catalog.itemByName("映央小圆桌")!! // 碎木×5
        val queue = listOf(
            WantedCraft(sandbag.id, sandbag.craft, 2),
            WantedCraft(table.id, table.craft, 1),
        )

        // 碎木=10, 碎石=5, 生物未扫（食蚊鱼 0..∞）：沙包最多做 1 件（受碎石上限 5 约束），故圆桌必剩 >=5 碎木 -> 确认做 1 件！
        val shelves10 = BagShelves(
            sections = mapOf(
                BagSectionId.PLANTING to BagShelf(
                    atMs = 1L,
                    unknown = 0,
                    whole = true,
                    counts = mapOf("30104" to 10, "30128" to 5),
                ),
            ),
        )
        val check10 = catalog.checkCrafts(queue, shelves10)
        assertEquals(HeldCount(0, 1), check10.pieces[sandbag.id])
        assertEquals(HeldCount(1, 1), check10.pieces[table.id])

        // 碎木=5, 碎石=5, 生物未扫：沙包可能抢走全部 5 碎木，也可能 0 件 -> 圆桌区间 [0, 1]
        val shelves5 = BagShelves(
            sections = mapOf(
                BagSectionId.PLANTING to BagShelf(
                    atMs = 1L,
                    unknown = 0,
                    whole = true,
                    counts = mapOf("30104" to 5, "30128" to 5),
                ),
            ),
        )
        val check5 = catalog.checkCrafts(queue, shelves5)
        assertEquals(HeldCount(0, 1), check5.pieces[sandbag.id])
        assertEquals(HeldCount(0, 1), check5.pieces[table.id])

        // shortBy 边界校验
        assertEquals(0, CraftMaterialCatalog.shortBy(10, HeldCount(10, HeldCount.UNBOUNDED)))
        assertEquals(3, CraftMaterialCatalog.shortBy(15, HeldCount(10, 12)))
        assertNull(CraftMaterialCatalog.shortBy(15, HeldCount(10, HeldCount.UNBOUNDED)))
        assertNull(CraftMaterialCatalog.shortBy(15, HeldCount(10, 16)))

        // 确定性 LCG 随机穷举验证区间可靠性：对任意真实库存取值，实做件数必落于 [known, possible] 内
        val materials = listOf("a", "b", "c")
        var seed = 20261226L
        fun below(limit: Int): Int {
            seed = (seed * 48271L) % 2147483647L
            return (seed % limit).toInt()
        }

        var uncertainIntervals = 0
        repeat(400) {
            val held = materials.associateWith {
                val known = below(8)
                val possible = when {
                    below(2) == 0 -> known
                    below(2) == 0 -> known + below(5)
                    else -> HeldCount.UNBOUNDED
                }
                HeldCount(known, possible)
            }
            val wanted = (0 until (1 + below(3))).mapNotNull { idx ->
                val recipe = materials
                    .filter { below(3) > 0 }
                    .associateWith { 1 + below(3) }
                if (recipe.isEmpty()) null else WantedCraft(id = "$idx", craft = recipe, count = 1 + below(3))
            }
            val estimated = CraftMaterialCatalog.piecesOf(wanted) { mat -> held[mat]!! }
            fun maxNeeded(mat: String): Int = wanted.sumOf { (it.craft[mat] ?: 0) * it.count }
            fun concreteValues(mat: String): IntRange {
                val h = held[mat]!!
                val upper = if (h.isUnbounded) h.known + maxNeeded(mat) else minOf(h.possible, h.known + maxNeeded(mat))
                return h.known..upper
            }

            for (a in concreteValues("a")) {
                for (b in concreteValues("b")) {
                    for (c in concreteValues("c")) {
                        val left = mutableMapOf("a" to a, "b" to b, "c" to c)
                        for (item in wanted) {
                            val actual = item.craft.entries.fold(item.count) { acc, (m, each) ->
                                minOf(acc, left[m]!! / each)
                            }
                            for ((m, each) in item.craft) {
                                left[m] = left[m]!! - actual * each
                            }
                            val bound = estimated[item.id]!!
                            assertTrue(
                                "actual=$actual outside [$bound] for wanted=$wanted held=$held stock=($a,$b,$c)",
                                actual in bound.known..bound.possible,
                            )
                        }
                    }
                }
            }
            uncertainIntervals += estimated.values.count { it.certainCount == null }
        }
        assertTrue("Expected non-trivial uncertain interval coverage", uncertainIntervals > 50)
    }

    @Test
    fun `craftProfitForItem and craftEarnings match upstream PR 1635 vectors`() {
        val catalog = loadBundledCatalog()
        val bridge = catalog.itemByName("绿意铁桥")!! // sell=720, 铁矿石(20)×30=600 -> +120
        val seat = catalog.itemByName("红橡木软垫单人椅")!! // sell=80, 纯净雪花(50)×2 + 雪晶(10)×5 = 150 -> -70
        val tower = catalog.itemByName("人和家顺红包塔")!! // 30032 未定价 -> null
        val sandbag = catalog.itemByName("鱼形沙包")!! // sell=48, 食蚊鱼(15, starred)×1 + 碎木(2)×5 + 碎石(3)×5 = 40 -> +8

        val bridgeProfit = CraftProfitCalculator.craftProfitForItem(catalog, bridge.id)
        assertEquals(CraftProfit(sell = 720, materials = 600, starred = false), bridgeProfit)
        assertEquals(120, bridgeProfit!!.profit)

        val seatProfit = CraftProfitCalculator.craftProfitForItem(catalog, seat.id)
        assertEquals(CraftProfit(sell = 80, materials = 150, starred = false), seatProfit)
        assertEquals(-70, seatProfit!!.profit)

        assertNull(CraftProfitCalculator.craftProfitForItem(catalog, tower.id))

        val sandbagProfit = CraftProfitCalculator.craftProfitForItem(catalog, sandbag.id)
        assertEquals(CraftProfit(sell = 48, materials = 40, starred = true), sandbagProfit)
        assertEquals(8, sandbagProfit!!.profit)

        // 上游 #1635 主向量：绿意铁桥 ×2 + 人和家顺红包塔 ×1
        val mixed = CraftProfitCalculator.craftEarnings(
            catalog = catalog,
            entries = listOf(CraftQueueEntry(bridge.id, 2), CraftQueueEntry(tower.id, 1)),
        )
        assertEquals(120, mixed.profits[bridge.id])
        assertNull(mixed.profits[tower.id])
        assertEquals(CraftProfit(sell = 1440, materials = 1200, starred = false), mixed.total)
        assertEquals(240, mixed.total!!.profit)
        assertEquals(1, mixed.unpriced)

        // 上游 #1635 双定价向量：绿意铁桥 ×3 + 红橡木软垫单人椅 ×2
        val priced = CraftProfitCalculator.craftEarnings(
            catalog = catalog,
            entries = listOf(CraftQueueEntry(bridge.id, 3), CraftQueueEntry(seat.id, 2)),
        )
        assertEquals(mapOf(bridge.id to 120, seat.id to -70), priced.profits)
        assertEquals(
            CraftProfit(sell = 3 * 720 + 2 * 80, materials = 3 * 600 + 2 * 150, starred = false),
            priced.total,
        )
        assertEquals(0, priced.unpriced)

        // 全部未定价队列 -> total = null, unpriced = 1
        val allUnpriced = CraftProfitCalculator.craftEarnings(
            catalog = catalog,
            entries = listOf(CraftQueueEntry(tower.id, 2)),
        )
        assertNull(allUnpriced.total)
        assertEquals(1, allUnpriced.unpriced)

        // 含分星级原料时 total.starred 置 true
        val starredEarnings = CraftProfitCalculator.craftEarnings(
            catalog = catalog,
            entries = listOf(CraftQueueEntry(bridge.id, 1), CraftQueueEntry(sandbag.id, 2)),
        )
        val starredTotal = requireNotNull(starredEarnings.total)
        assertTrue(starredTotal.starred)
        assertEquals(720 + 96, starredTotal.sell)
        assertEquals(600 + 80, starredTotal.materials)
    }
}
