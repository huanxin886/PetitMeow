package com.aliothmoon.maafw.flower

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * PR #1341 花卉染色矩阵与染发双向速查纯数据/查询单测。
 */
class FlowerDyeCatalogTest {

    private fun loadRepoDetails(): Map<String, FlowerDetailEntry> {
        val candidates = listOf(
            File("app/src/main/assets/data/flower_details.json"),
            File("src/main/assets/data/flower_details.json"),
        )
        val file = candidates.firstOrNull { it.isFile }
            ?: error("flower_details.json not found from ${File(".").absolutePath}")
        return FlowerCatalog.parseFlowerDetails(file.readText(Charsets.UTF_8))
    }

    @Test
    fun `dye matrix covers 45 symmetric unordered pairs with empty diagonal and 6 shades per color`() {
        assertEquals(10, FlowerDyeCatalog.DYE_COLORS.size)
        assertEquals(45, FlowerDyeCatalog.RECIPES.size)

        for (color in FlowerDyeCatalog.DYE_COLORS) {
            assertEquals("Expected 6 reference shades for $color", 6, FlowerDyeCatalog.getDyeShades(color).size)
            assertNull("Diagonal $color+$color must have no recipe", FlowerDyeCatalog.getDyeResult(color, color))
            assertNotNull("Missing axis example flower for $color", FlowerDyeCatalog.getDyeFlower(FlowerDyeCatalog.AXIS_EXAMPLE_SOURCE_IDS.getValue(color)))
        }

        // 所有不同色对均存在对称结果
        var pairCount = 0
        for (i in FlowerDyeCatalog.DYE_COLORS.indices) {
            for (j in i + 1 until FlowerDyeCatalog.DYE_COLORS.size) {
                val a = FlowerDyeCatalog.DYE_COLORS[i]
                val b = FlowerDyeCatalog.DYE_COLORS[j]
                val ab = FlowerDyeCatalog.getDyeResult(a, b)
                val ba = FlowerDyeCatalog.getDyeResult(b, a)
                assertNotNull("Missing recipe for $a + $b", ab)
                assertEquals("Matrix must be symmetric for $a + $b", ab, ba)
                pairCount++
            }
        }
        assertEquals(45, pairCount)

        // 抽样校验关键官方配方
        assertEquals(DyeColor.PINK, FlowerDyeCatalog.getDyeResult(DyeColor.WHITE, DyeColor.RED))
        assertEquals(DyeColor.WHITE, FlowerDyeCatalog.getDyeResult(DyeColor.RED, DyeColor.CYAN))
        assertEquals(DyeColor.BLACK, FlowerDyeCatalog.getDyeResult(DyeColor.RED, DyeColor.PURPLE))
        assertEquals(DyeColor.RED, FlowerDyeCatalog.getDyeResult(DyeColor.ORANGE, DyeColor.BLACK))
    }

    @Test
    fun `all 93 dye flowers align 1 to 1 with bundled flower_details json`() {
        val details = loadRepoDetails()
        val allFlowers = FlowerDyeCatalog.allDyeFlowers(details)
        assertEquals(93, allFlowers.size)

        val detailSourceIds = details.values.map { it.sourceId }.toSet()
        val dyeSourceIds = allFlowers.map { it.sourceId }.toSet()
        assertEquals(detailSourceIds, dyeSourceIds)

        for (flower in allFlowers) {
            val detail = FlowerCatalog.lookupDetail(details, flower.family, flower.color)
            assertNotNull("Missing flower_details entry for ${flower.sourceId}", detail)
            assertEquals(detail!!.sourceId, flower.sourceId)
            assertEquals(detail.family, flower.family)
            assertEquals(detail.price, flower.price)
            assertEquals(detail.quality, flower.quality)
            assertEquals(FlowerDyeCatalog.getDyeCost(detail.price), flower.cost)
            assertTrue(flower.colors.isNotEmpty())
        }

        // 校验 4 档价格→用量换算表
        assertEquals(30, FlowerDyeCatalog.getDyeCost(2))
        assertEquals(3, FlowerDyeCatalog.getDyeCost(12))
        assertEquals(2, FlowerDyeCatalog.getDyeCost(48))
        assertEquals(1, FlowerDyeCatalog.getDyeCost(240))
        assertNull(FlowerDyeCatalog.getDyeCost(99))
    }

    @Test
    fun `bidirectional lookups handle two-tone flowers ordering and recipe deduplication`() {
        // 双色花黑绒百合同时归属 red 与 black
        val blackVelvetLily = FlowerDyeCatalog.getDyeFlower("lily-heirong")
        assertNotNull(blackVelvetLily)
        assertEquals(listOf(DyeColor.RED, DyeColor.BLACK), blackVelvetLily!!.colors)
        assertEquals(2, blackVelvetLily.cost)

        // 按发色查：COST 排序应把金品(cost=1)排在普通花(cost=30)之前；SINGLE_FIRST 应把单色花排在双色花之前
        val purpleByCost = FlowerDyeCatalog.getFlowersByDyeColor(DyeColor.PURPLE, DyeFlowerOrder.COST)
        assertTrue(purpleByCost.isNotEmpty())
        assertTrue(purpleByCost.zipWithNext().all { (a, b) -> a.cost <= b.cost })
        assertEquals(1, purpleByCost.first().cost)

        val purpleSingleFirst = FlowerDyeCatalog.getFlowersByDyeColor(DyeColor.PURPLE, DyeFlowerOrder.SINGLE_FIRST)
        assertTrue(purpleSingleFirst.zipWithNext().all { (a, b) -> a.colors.size <= b.colors.size })
        assertEquals(1, purpleSingleFirst.first().colors.size)
        assertEquals(2, purpleSingleFirst.last().colors.size)

        // 按目标发色反查
        val whiteTargets = FlowerDyeCatalog.getDyeRecipesByTarget(DyeColor.WHITE)
        assertEquals(listOf(DyeRecipe(DyeColor.RED, DyeColor.CYAN, DyeColor.WHITE)), whiteTargets)

        // 按花朵查：单花（白百合=white）应匹配 9 组配方；双花（白百合=white + 黑绒百合=[red, black]）应匹配 white+red->pink 与 white+black->cyan
        val singleMatches = FlowerDyeCatalog.getDyeResultsByFlowers("lily-bai")
        assertEquals(9, singleMatches.size)

        val pairMatches = FlowerDyeCatalog.getDyeResultsByFlowers("lily-bai", "lily-heirong")
        assertEquals(
            setOf(
                DyeRecipe(DyeColor.WHITE, DyeColor.RED, DyeColor.PINK),
                DyeRecipe(DyeColor.WHITE, DyeColor.BLACK, DyeColor.CYAN),
            ),
            pairMatches.toSet(),
        )

        // 同色双花（白百合 + 白雏菊）无已知配方
        assertTrue(FlowerDyeCatalog.getDyeResultsByFlowers("lily-bai", "daisy-bai").isEmpty())

        // 搜索支持中文花名与 sourceId
        val searchHits = FlowerDyeCatalog.searchDyeFlowers("lily-heirong")
        assertEquals(listOf("lily-heirong"), searchHits.map { it.sourceId })
    }
}
