package com.aliothmoon.maafw.ui.flower

import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Wave 4C 花朵工作台 ViewModel/状态单测：
 * - 花朵杂交路线图多代展开与就绪度核算
 * - PR #1640 从排阵跳转填库存清除全部图鉴筛选，普通切花系保留筛选
 * - 图鉴多维筛选（关键词/收集进度/库存/商店/友邻喜好）
 * - 配方多维筛选（代数/可配对/未收集）与路线图关联高亮
 */
class FlowerWorkbenchUpgradeTest {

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
    fun `breeding roadmap expands multi-generation daisy deep violet tree with shop and stock readiness`() {
        val details = loadRepoDetails()
        val shopKeys = FlowerCatalog.shopFlowerKeys(details)
        val pastelPinkKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK)
        val tealKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.TEAL)

        // 雏菊：白+黄->淡粉（1代，白/黄均为格连商店花），青+青->青夏（1代），淡粉+青夏->堇紫（2代）
        val roadmap = buildBreedingRoadmap(
            family = FlowerFamilyId.DAISY,
            targetColor = FlowerColorId.DEEP_VIOLET,
            inventory = mapOf(tealKey to 2),
            collected = setOf(pastelPinkKey),
            shopFlowerKeys = shopKeys,
        )
        assertEquals(2, roadmap.totalGenerations)
        assertEquals(3, roadmap.steps.size)
        assertTrue(FlowerColorId.WHITE in roadmap.baseColors)
        assertTrue(FlowerColorId.YELLOW in roadmap.baseColors)
        assertTrue(FlowerColorId.TEAL in roadmap.baseColors)

        val gen1Pastel = roadmap.steps.first { it.recipe.result == FlowerColorId.PASTEL_PINK }
        assertTrue(gen1Pastel.readyToBreed) // 格连商店无限白+黄雏菊
        assertTrue(gen1Pastel.resultCollected)

        val gen1Lime = roadmap.steps.first { it.recipe.result == FlowerColorId.LIME }
        assertTrue(gen1Lime.readyToBreed) // 手头有 2 株青雏菊满足自交

        val gen2DeepViolet = roadmap.steps.first { it.recipe.result == FlowerColorId.DEEP_VIOLET }
        assertTrue(gen2DeepViolet.isFinalTarget)
        assertFalse(gen2DeepViolet.readyToBreed) // 尚缺淡粉与青夏亲本库存
        assertEquals(2, roadmap.readyStepCount)
    }

    @Test
    fun `PR 1640 inventory jump clears all handbook filters while normal family switch keeps them`() {
        val activeFilter = FlowerHandbookFilter(
            query = "黑绒",
            progress = FlowerProgressFilter.UNCOLLECTED,
            neighborId = "medowlyn",
            shopOnly = true,
        )
        val initial = FlowerWorkbenchFilterState(
            selectedFamily = FlowerFamilyId.DAISY,
            handbookFilter = activeFilter,
        )

        // 普通切换花系：保留图鉴筛选，更新默认目标花色
        val switched = initial.selectFamily(FlowerFamilyId.MOON_ROSE)
        assertEquals(FlowerFamilyId.MOON_ROSE, switched.selectedFamily)
        assertEquals(activeFilter, switched.handbookFilter)
        assertEquals(defaultRoadmapTargetColor(FlowerFamilyId.MOON_ROSE), switched.roadmapTargetColor)

        // PR #1640 从排阵跳转填写库存：清除搜索、进度、友邻喜好与商店筛选
        val jumped = switched.resetForInventoryJump(FlowerFamilyId.BELLFLOWER)
        assertEquals(FlowerFamilyId.BELLFLOWER, jumped.selectedFamily)
        assertFalse(jumped.handbookFilter.hasActiveFilters)
        assertEquals("", jumped.handbookFilter.query)
        assertEquals(FlowerProgressFilter.ALL, jumped.handbookFilter.progress)
        assertNull(jumped.handbookFilter.neighborId)
        assertFalse(jumped.handbookFilter.shopOnly)
        assertEquals(defaultRoadmapTargetColor(FlowerFamilyId.BELLFLOWER), jumped.roadmapTargetColor)
    }

    @Test
    fun `handbook filter supports neighbor gift likes progress stock and shop filters against real details`() {
        val details = loadRepoDetails()
        // 校验 flower_details.json 已解析出友邻赠礼与争议规则元数据
        val babyBlueAgapanthus = FlowerCatalog.lookupDetail(details, FlowerFamilyId.AGAPANTHUS, FlowerColorId.BABY_BLUE)
        assertNotNull(babyBlueAgapanthus)
        assertTrue("medowlyn" in babyBlueAgapanthus!!.giftLikeNeighborIds)
        assertTrue(babyBlueAgapanthus.hasDisputedRule)

        val whiteKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.WHITE)
        val yellowKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.YELLOW)
        val inv = mapOf(whiteKey to 4)
        val collected = setOf(whiteKey, yellowKey)

        val onlyCollected = filterHandbookVariants(
            FlowerFamilyId.DAISY, inv, collected, details,
            FlowerHandbookFilter(progress = FlowerProgressFilter.COLLECTED),
        )
        assertEquals(listOf(FlowerColorId.WHITE, FlowerColorId.YELLOW), onlyCollected.map { it.first })

        val onlyInStock = filterHandbookVariants(
            FlowerFamilyId.DAISY, inv, collected, details,
            FlowerHandbookFilter(progress = FlowerProgressFilter.IN_STOCK),
        )
        assertEquals(listOf(FlowerColorId.WHITE), onlyInStock.map { it.first })

        val medowlynLiked = filterHandbookVariants(
            FlowerFamilyId.AGAPANTHUS, inv, collected, details,
            FlowerHandbookFilter(neighborId = "medowlyn"),
        )
        assertTrue(medowlynLiked.any { it.first == FlowerColorId.BABY_BLUE })

        val onlyShop = filterHandbookVariants(
            FlowerFamilyId.MOON_ROSE, inv, collected, details,
            FlowerHandbookFilter(shopOnly = true),
        )
        assertTrue(onlyShop.isNotEmpty())
        assertTrue(onlyShop.all { (c, _) -> FlowerCatalog.isShopFlower(FlowerFamilyId.MOON_ROSE, c, details) })
    }

    @Test
    fun `recipe filter supports generation craftable uncollected and highlights roadmap ancestors`() {
        val details = loadRepoDetails()
        val shopKeys = FlowerCatalog.shopFlowerKeys(details)
        val daisyRecipes = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAISY)
        val pastelPinkKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK)

        // 高亮目标「堇紫」：产出堇紫的 2 代配方为 DIRECT_MATCH，前置 1 代配方为 ANCESTOR_PATH
        val highlighted = filterAndHighlightRecipes(
            family = FlowerFamilyId.DAISY,
            recipes = daisyRecipes,
            inventory = emptyMap(),
            collected = setOf(pastelPinkKey),
            shopFlowerKeys = shopKeys,
            filter = FlowerRecipeFilter(highlightColor = FlowerColorId.DEEP_VIOLET),
        )
        assertEquals(3, highlighted.size)
        val direct = highlighted.first { it.recipe.result == FlowerColorId.DEEP_VIOLET }
        assertEquals(FlowerRecipeHighlightKind.DIRECT_MATCH, direct.highlightKind)
        assertEquals(2, direct.generation)
        val ancestor = highlighted.first { it.recipe.result == FlowerColorId.LIME }
        assertEquals(FlowerRecipeHighlightKind.ANCESTOR_PATH, ancestor.highlightKind)
        assertEquals(1, ancestor.generation)

        // 仅看当前可配：依赖商店白/黄/青雏菊 -> 1 代淡粉与青夏均可配，2 代堇紫不可配
        val craftableViaShop = filterAndHighlightRecipes(
            family = FlowerFamilyId.DAISY,
            recipes = daisyRecipes,
            inventory = emptyMap(),
            collected = setOf(pastelPinkKey),
            shopFlowerKeys = shopKeys,
            filter = FlowerRecipeFilter(craftableOnly = true),
        )
        assertEquals(setOf(FlowerColorId.PASTEL_PINK, FlowerColorId.LIME), craftableViaShop.map { it.recipe.result }.toSet())

        // 离线无商店花仅靠手头白+黄库存 -> 仅淡粉可配
        val whiteKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.WHITE)
        val yellowKey = FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.YELLOW)
        val craftableByStock = filterAndHighlightRecipes(
            family = FlowerFamilyId.DAISY,
            recipes = daisyRecipes,
            inventory = mapOf(whiteKey to 1, yellowKey to 1),
            collected = setOf(pastelPinkKey),
            shopFlowerKeys = emptySet(),
            filter = FlowerRecipeFilter(craftableOnly = true),
        )
        assertEquals(listOf(FlowerColorId.PASTEL_PINK), craftableByStock.map { it.recipe.result })

        // 仅看未收集目标 -> 排除已收集的淡粉
        val uncollected = filterAndHighlightRecipes(
            family = FlowerFamilyId.DAISY,
            recipes = daisyRecipes,
            inventory = emptyMap(),
            collected = setOf(pastelPinkKey),
            shopFlowerKeys = shopKeys,
            filter = FlowerRecipeFilter(uncollectedTargetOnly = true),
        )
        assertEquals(setOf(FlowerColorId.LIME, FlowerColorId.DEEP_VIOLET), uncollected.map { it.recipe.result }.toSet())
    }
}
