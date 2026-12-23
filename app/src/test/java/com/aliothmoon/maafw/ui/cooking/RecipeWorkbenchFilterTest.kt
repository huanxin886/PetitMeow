package com.aliothmoon.maafw.ui.cooking

import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.CookingLocalizedText
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.CookingRecipeDetail
import com.aliothmoon.maafw.cooking.IngredientSlot
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** 菜谱工作台多维筛选、排序与互动完美售价试算纯函数单元测试。 */
class RecipeWorkbenchFilterTest {

    private val apple = CookingItemSpec("30161", "苹果", "Apple", quality = 0, sellPrices = listOf(2, 2, 2))
    private val carp = CookingItemSpec("41002", "草鱼", "Grass Carp", quality = 0, sellPrices = listOf(14, 16, 18))
    private val koi = CookingItemSpec("41001", "三色锦鲤", "Calico Koi", quality = 2, sellPrices = listOf(35, 39, 46))
    private val truffle = CookingItemSpec("50138", "松露", "Truffle", quality = 3, sellPrices = listOf(50, 60, 75))

    private val detailsCatalog = CookingDetailsCatalog(
        recipes = mapOf(
            "时鱼汤" to CookingRecipeDetail(
                enName = "Catch of the Day Soup",
                twName = "時魚湯",
                description = CookingLocalizedText("鲜鱼汤", "鮮魚湯", "Fish soup"),
                level = 1,
                unlockKind = "level",
                learnXp = 10,
                cookXp = 20,
                favor = 1,
                slotItems = listOf(listOf("41002", "41001"), listOf("41002", "41001")),
            ),
            "松露烤鱼" to CookingRecipeDetail(
                enName = "Truffle Baked Fish",
                twName = "松露烤魚",
                description = CookingLocalizedText("稀有松露烤鱼", "稀有松露烤魚", "Rare truffle fish"),
                level = 6,
                unlockKind = "neighborOrQuest",
                unlockSource = "云果",
                learnXp = 20,
                cookXp = 40,
                favor = 3,
                slotItems = listOf(listOf("50138"), listOf("41001")),
            ),
            "苹果特饮" to CookingRecipeDetail(
                enName = "Apple Cooler",
                twName = "蘋果特飲",
                description = CookingLocalizedText("清甜果汁", "清甜果汁", "Sweet apple drink"),
                level = 2,
                unlockKind = "level",
                slotItems = listOf(listOf("30161"), listOf("30161")),
            ),
        ),
        itemsById = listOf(apple, carp, koi, truffle).associateBy { it.id },
    )

    private val sampleRecipes = listOf(
        CookingRecipe(
            id = "时鱼汤",
            name = "时鱼汤",
            category = CookingCategory.SIMPLE,
            appliance = CookingAppliance.POT,
            quality = CookingQuality.NORMAL,
            stamina = 35,
            ingredients = listOf(
                IngredientSlot(listOf("any_fish"), "鱼类", quality = "normal", isCategory = true),
                IngredientSlot(listOf("any_fish"), "鱼类", quality = "normal", isCategory = true),
            ),
            tags = listOf("荤菜", "汤羹"),
            buffLabel = "钓鱼之力一阶",
        ),
        CookingRecipe(
            id = "松露烤鱼",
            name = "松露烤鱼",
            category = CookingCategory.BANQUET,
            appliance = CookingAppliance.OVEN,
            quality = CookingQuality.GOLD,
            stamina = 120,
            ingredients = listOf(
                IngredientSlot(listOf("松露"), "松露", quality = "gold", isCategory = false),
                IngredientSlot(listOf("三色锦鲤"), "三色锦鲤", quality = "purple", isCategory = false),
            ),
            tags = listOf("烧烤"),
            buffLabel = "大力敲伐三阶",
        ),
        CookingRecipe(
            id = "苹果特饮",
            name = "苹果特饮",
            category = CookingCategory.SIGNATURE,
            appliance = CookingAppliance.JUICER,
            quality = CookingQuality.PURPLE,
            stamina = 60,
            ingredients = listOf(
                IngredientSlot(listOf("苹果"), "苹果", quality = "normal", isCategory = false),
                IngredientSlot(listOf("苹果"), "苹果", quality = "normal", isCategory = false),
            ),
            tags = listOf("饮品"),
            buffLabel = "轻盈潜行一阶",
        ),
        CookingRecipe(
            id = "奇迹盛宴丰年饭",
            name = "奇迹盛宴丰年饭",
            category = CookingCategory.MIRACLE,
            appliance = CookingAppliance.ANY,
            quality = CookingQuality.GOLD,
            stamina = 180,
            ingredients = emptyList(),
            tags = listOf("主食"),
        ),
    )

    private val entries = buildRecipeEntries(sampleRecipes, detailsCatalog)

    @Test
    fun `search matches zh en tw names ingredients buff tags and multi-token queries`() {
        assertEquals(
            listOf("时鱼汤"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "Catch of the Day")).map { it.recipe.name },
        )
        assertEquals(
            listOf("时鱼汤"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "時魚湯")).map { it.recipe.name },
        )
        assertEquals(
            listOf("苹果特饮"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "Apple")).map { it.recipe.name },
        )
        assertEquals(
            listOf("时鱼汤", "松露烤鱼"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "Calico Koi")).map { it.recipe.name },
        )
        assertEquals(
            listOf("松露烤鱼"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "大力敲伐 云果")).map { it.recipe.name },
        )
        assertEquals(
            listOf("苹果特饮"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(query = "饮品")).map { it.recipe.name },
        )
    }

    @Test
    fun `appliance category quality and zeroRareOnly filters compose accurately`() {
        assertEquals(
            listOf("时鱼汤"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(appliance = CookingAppliance.POT)).map { it.recipe.name },
        )
        assertEquals(
            listOf("奇迹盛宴丰年饭"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(appliance = CookingAppliance.ANY)).map { it.recipe.name },
        )
        assertEquals(
            listOf("松露烤鱼"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(category = CookingCategory.BANQUET)).map { it.recipe.name },
        )
        assertEquals(
            listOf("松露烤鱼", "奇迹盛宴丰年饭"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(quality = CookingQuality.GOLD)).map { it.recipe.name },
        )

        // 零稀有食材：仅保留所有槽位均为普通品质且非空槽位的菜谱
        assertTrue(isZeroRareRecipe(sampleRecipes[0]))
        assertFalse(isZeroRareRecipe(sampleRecipes[1]))
        assertTrue(isZeroRareRecipe(sampleRecipes[2]))
        assertFalse(isZeroRareRecipe(sampleRecipes[3]))
        assertEquals(
            listOf("时鱼汤", "苹果特饮"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(zeroRareOnly = true)).map { it.recipe.name },
        )

        // 组合条件
        assertEquals(
            listOf("苹果特饮"),
            filterAndSortRecipes(
                entries,
                RecipeWorkbenchFilter(
                    quality = CookingQuality.PURPLE,
                    zeroRareOnly = true,
                ),
            ).map { it.recipe.name },
        )
    }

    @Test
    fun `sort order preserves catalog order by default and ranks stamina descending stably`() {
        assertEquals(
            listOf("时鱼汤", "松露烤鱼", "苹果特饮", "奇迹盛宴丰年饭"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(sortOrder = RecipeSortOrder.DEFAULT)).map { it.recipe.name },
        )
        assertEquals(
            listOf("奇迹盛宴丰年饭", "松露烤鱼", "苹果特饮", "时鱼汤"),
            filterAndSortRecipes(entries, RecipeWorkbenchFilter(sortOrder = RecipeSortOrder.STAMINA_DESC)).map { it.recipe.name },
        )
    }

    @Test
    fun `interactive sale calculator aggregates selected candidate and star prices with exact formula`() {
        val fishSoupEntry = entries.first { it.recipe.name == "时鱼汤" }
        var selections = buildInitialSaleSelections(fishSoupEntry)
        assertEquals(2, selections.size)
        // 默认：2 条 1★ 草鱼（14 + 14 = 28 -> floor((28*12+5)/10) = 34，净增 +6）
        val initial = computeSaleEstimate(selections)
        assertTrue(initial.hasPricingData)
        assertEquals(28, initial.rawIngredientTotal)
        assertEquals(34, initial.perfectSalePrice)
        assertEquals(6, initial.profitDelta)

        // 槽位 0 切换为 3★ 三色锦鲤（46），槽位 1 切为 2★ 草鱼（16）-> 总计 62 -> floor((62*12+5)/10) = 74
        selections = updateSaleSelectionItem(selections, slotIndex = 0, candidateIndex = 1)
        selections = updateSaleSelectionStar(selections, slotIndex = 0, star = 3)
        selections = updateSaleSelectionStar(selections, slotIndex = 1, star = 2)
        val updated = computeSaleEstimate(selections)
        assertEquals(62, updated.rawIngredientTotal)
        assertEquals(74, updated.perfectSalePrice)
        assertEquals(12, updated.profitDelta)

        // 越界索引与星级自动夹紧
        val clamped = updateSaleSelectionStar(updateSaleSelectionItem(selections, 0, 99), 0, 9)
        assertEquals(1, clamped[0].selectedIndex)
        assertEquals(3, clamped[0].star)

        // 无固定食材槽位的奇迹盛宴优雅降级
        val miracleEntry = entries.first { it.recipe.name == "奇迹盛宴丰年饭" }
        val miracleEstimate = computeSaleEstimate(buildInitialSaleSelections(miracleEntry))
        assertFalse(miracleEstimate.hasPricingData)
        assertEquals(0, miracleEstimate.perfectSalePrice)
    }

    @Test
    fun `real bundled recipe catalog filters cleanly and parses gift reaction kinds`() {
        val root = locateRepoRoot()
        val recipes = CookingPlanner.loadCatalogFromFile(
            File(root, "app/src/main/assets/data/cuisine_recipes.json"),
            File(root, "app/src/main/assets/data/cuisine_unlocks.json"),
        )
        val details = CookingDetailsCatalog.fromFile(File(root, "app/src/main/assets/data/cooking_details.json"))
        val realEntries = buildRecipeEntries(recipes, details)

        assertEquals(165, realEntries.size)
        assertEquals(83, filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(appliance = CookingAppliance.POT)).size)
        assertEquals(49, filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(appliance = CookingAppliance.OVEN)).size)
        assertEquals(24, filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(appliance = CookingAppliance.JUICER)).size)
        assertEquals(9, filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(appliance = CookingAppliance.ANY)).size)
        assertEquals(60, filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(zeroRareOnly = true)).size)

        val sortedByStamina = filterAndSortRecipes(realEntries, RecipeWorkbenchFilter(sortOrder = RecipeSortOrder.STAMINA_DESC))
        assertTrue(sortedByStamina.zipWithNext().all { (a, b) -> a.recipe.stamina >= b.recipe.stamina })

        assertEquals(GiftReactionKind.LOVE, parseGiftReactionKind("喜爱"))
        assertEquals(GiftReactionKind.LIKE, parseGiftReactionKind("好感"))
        assertEquals(GiftReactionKind.DISLIKE, parseGiftReactionKind("反感"))
        assertEquals(GiftReactionKind.OTHER, parseGiftReactionKind("unknown"))

        val tea = realEntries.first { it.recipe.name == "和煦花果茶" }
        assertNotNull(tea.detail)
        assertEquals("苹果", resolveSlotIconName(tea.recipe.ingredients.first(), tea.slotCandidates.first()))
    }

    @Test
    fun `fallback slot labels filter internal ascii enum tokens and preserve localized labels`() {
        assertEquals(
            listOf("水果类"),
            resolveFallbackSlotLabels(IngredientSlot(listOf("any_fruit"), "水果类", isCategory = true)),
        )
        assertEquals(
            listOf("贝类"),
            resolveFallbackSlotLabels(IngredientSlot(listOf("shellfish"), "贝类", isCategory = true)),
        )
        assertEquals(
            listOf("草莓"),
            resolveFallbackSlotLabels(IngredientSlot(listOf("any_fruit", "草莓"), "水果类", isCategory = true)),
        )
        assertEquals(
            emptyList<String>(),
            resolveFallbackSlotLabels(IngredientSlot(listOf("any_grain", "any_fish"), "any_grain", isCategory = true)),
        )
    }

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "app/src/main/assets/data/cuisine_recipes.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }
}
