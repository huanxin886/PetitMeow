package com.aliothmoon.maafw.cooking

import android.content.Context
import android.content.res.AssetManager
import io.mockk.every
import io.mockk.mockk
import java.io.File
import java.io.FileInputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class CookingDetailsCatalogTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/cooking_details.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    @Test
    fun `parses all 146 recipe details and 395 ingredient sell prices from bundled asset`() {
        val root = locateRepoRoot()
        val file = File(root, "app/src/main/assets/data/cooking_details.json")
        assertTrue("cooking_details.json must exist", file.isFile)
        val rawBytes = file.readBytes()
        assertFalse(
            "cooking_details.json must be UTF-8 without BOM",
            rawBytes.size >= 3 && rawBytes[0] == 0xEF.toByte() && rawBytes[1] == 0xBB.toByte() && rawBytes[2] == 0xBF.toByte(),
        )

        val catalog = CookingDetailsCatalog.fromFile(file)
        assertEquals(146, catalog.recipeCount)
        assertEquals(395, catalog.itemCount)

        // 校验每道菜核心字段与全部 395 种食材具备 3 档 [p1, p2, p3] 回收价
        for ((name, detail) in catalog.recipes) {
            assertTrue("Recipe $name missing zh-CN description", detail.description.zhCn.isNotBlank())
            assertTrue("Recipe $name missing unlockKind", detail.unlockKind.isNotBlank())
            assertTrue("Recipe $name missing slotItems", detail.slotItems.isNotEmpty())
        }
        for ((id, item) in catalog.itemsById) {
            assertTrue("Item $id missing name", item.name.isNotBlank())
            assertEquals("Item $id must carry 3-star sellPrices", 3, item.sellPrices.size)
            assertTrue("Item $id sellPrices must be non-negative", item.sellPrices.all { it >= 0 })
        }

        // 抽样校验菜谱详情与赠礼反应
        val soup = catalog.detailForRecipe("时鱼汤")
        assertNotNull(soup)
        assertEquals("Catch of the Day Soup", soup!!.enName)
        assertEquals("時魚湯", soup.twName)
        assertEquals(1, soup.level)
        assertEquals("level", soup.unlockKind)
        assertEquals(10, soup.learnXp)
        assertEquals(20, soup.cookXp)
        assertEquals(1, soup.favor)
        assertTrue(soup.giftReactions.any { it.neighborId == "rebella" })
        assertTrue(soup.giftReactions.any { it.neighborId == "heyu" })
        assertEquals(2, catalog.slotItemSpecs("时鱼汤").size)

        val questDish = catalog.detailForRecipe("竹香苹果冰")
        assertNotNull(questDish)
        assertEquals("neighborOrQuest", questDish!!.unlockKind)
        assertEquals("云果", questDish.unlockSource)

        // 抽样校验多星级与单价食材查价
        val calicoKoi = catalog.findItem("41001")
        assertNotNull(calicoKoi)
        assertEquals("三色锦鲤", calicoKoi!!.name)
        assertEquals(listOf(35, 39, 46), calicoKoi.sellPrices)
        assertTrue(calicoKoi.hasDistinctStarPrices)
        assertEquals(35, catalog.itemPrice("三色锦鲤", star = 1))
        assertEquals(39, catalog.itemPrice("三色锦鲤", star = 2))
        assertEquals(46, catalog.itemPrice("Calico Koi", star = 3))

        val apple = catalog.findItem("苹果")
        assertNotNull(apple)
        assertEquals(listOf(2, 2, 2), apple!!.sellPrices)
        assertFalse(apple.hasDistinctStarPrices)
        assertEquals(2, catalog.itemPrice("苹果", star = 1))
        assertEquals(2, catalog.itemPrice("苹果", star = 3))
        assertNull(catalog.itemPrice("不存在的食材", star = 1))
    }

    @Test
    fun `computePerfectSalePrice matches upstream Math floor rounding exactly`() {
        assertEquals(0, CookingDetailsCatalog.computePerfectSalePrice(emptyList()))
        assertEquals(0, CookingDetailsCatalog.computePerfectSalePrice(listOf(0, -5)))

        // 覆盖 1..50 全部余数类，逐点校验 floor((sum * 12 + 5) / 10)
        for (total in 1..50) {
            val expected = (total * 12 + 5) / 10
            assertEquals("Mismatch for total=$total", expected, CookingDetailsCatalog.computePerfectSalePrice(listOf(total)))
        }

        // 具体案例：2 条 1★ 草鱼（14 + 14 = 28 -> 33.6 -> 34）；35 + 38 = 73 -> 87.6 -> 88；25 -> 30.0 -> 30
        assertEquals(34, CookingDetailsCatalog.computePerfectSalePrice(listOf(14, 14)))
        assertEquals(88, CookingDetailsCatalog.computePerfectSalePrice(listOf(35, 38)))
        assertEquals(30, CookingDetailsCatalog.computePerfectSalePrice(listOf(12, 13)))
        assertEquals(1, CookingDetailsCatalog.computePerfectSalePrice(listOf(1)))
        assertEquals(2, CookingDetailsCatalog.computePerfectSalePrice(listOf(2)))
        assertEquals(4, CookingDetailsCatalog.computePerfectSalePrice(listOf(3)))
        assertEquals(5, CookingDetailsCatalog.computePerfectSalePrice(listOf(4)))
        assertEquals(6, CookingDetailsCatalog.computePerfectSalePrice(listOf(5)))

        // 结合真实目录试算：2 条 3★ 三色锦鲤（46 + 46 = 92 -> (92*12+5)/10 = 110）
        val catalog = CookingDetailsCatalog.fromFile(File(locateRepoRoot(), "app/src/main/assets/data/cooking_details.json"))
        assertEquals(110, catalog.estimatePerfectSalePrice(listOf("41001" to 3, "三色锦鲤" to 3)))
    }

    @Test
    fun `bundled cuisine assets match resource copies and loadCatalogFromAssets prefers unpacked then falls back`() {
        val root = locateRepoRoot()
        val appRecipes = File(root, "app/src/main/assets/data/cuisine_recipes.json")
        val resRecipes = File(root, "resource/resource/data/cuisine_recipes.json")
        val appUnlocks = File(root, "app/src/main/assets/data/cuisine_unlocks.json")
        val resUnlocks = File(root, "resource/resource/data/cuisine_unlocks.json")

        assertTrue(appRecipes.readBytes().contentEquals(resRecipes.readBytes()))
        assertTrue(appUnlocks.readBytes().contentEquals(resUnlocks.readBytes()))

        CookingPlanner.clearAssetCacheForTest()
        val fakeFilesDir = tempFolder.newFolder("files")
        val assetManager = mockk<AssetManager>()
        every { assetManager.open(CUISINE_RECIPES_ASSET_PATH) } answers { FileInputStream(appRecipes) }
        every { assetManager.open(CUISINE_UNLOCKS_ASSET_PATH) } answers { FileInputStream(appUnlocks) }
        val context = mockk<Context>()
        every { context.applicationContext } returns context
        every { context.filesDir } returns fakeFilesDir
        every { context.assets } returns assetManager

        // 1. 未解包 pi/resource/data 时自动回退到 assets/data 加载全部 165 道菜谱与解锁条件
        val fallbackCatalog = CookingPlanner.loadCatalogFromAssets(context)
        assertEquals(165, fallbackCatalog.size)
        assertEquals("烹饪等级 1", fallbackCatalog.first { it.name == "和煦花果茶" }.unlockCondition)

        // 2. 存在已解包 pi/resource/data 时优先读取已解包目录（支持热更新覆写）
        val unpackedDataDir = File(fakeFilesDir, "pi/resource/data").apply { mkdirs() }
        File(unpackedDataDir, "cuisine_recipes.json").writeText(
            """[{"id":"测试热更菜","name":"测试热更菜","category":"simple","appliance":"pot","quality":"normal","stamina":10,"ingredients":[]}]""",
            Charsets.UTF_8,
        )
        File(unpackedDataDir, "cuisine_unlocks.json").writeText(
            """{"测试热更菜":"烹饪等级 9"}""",
            Charsets.UTF_8,
        )
        val unpackedCatalog = CookingPlanner.loadCatalogFromAssets(context)
        assertEquals(1, unpackedCatalog.size)
        assertEquals("测试热更菜", unpackedCatalog.first().name)
        assertEquals("烹饪等级 9", unpackedCatalog.first().unlockCondition)

        // 3. 同一未变更已解包文件重复调用应命中内存缓存（返回同一实例引用）
        val cachedSecond = CookingPlanner.loadCatalogFromAssets(context)
        assertSame(unpackedCatalog, cachedSecond)

        // 4. 热更新覆写文件后缓存立即失效并重新解析
        val recipesFile = File(unpackedDataDir, "cuisine_recipes.json")
        recipesFile.writeText(
            """[{"id":"测试热更菜V2","name":"测试热更菜V2","category":"signature","appliance":"oven","quality":"gold","stamina":25,"ingredients":[]}]""",
            Charsets.UTF_8,
        )
        recipesFile.setLastModified(recipesFile.lastModified() + 5_000L)
        val reloadedCatalog = CookingPlanner.loadCatalogFromAssets(context)
        assertNotSame(unpackedCatalog, reloadedCatalog)
        assertEquals(1, reloadedCatalog.size)
        assertEquals("测试热更菜V2", reloadedCatalog.first().name)
        CookingPlanner.clearAssetCacheForTest()
    }
}
