package com.aliothmoon.maafw.cooking

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CookingPlannerTest {

    private fun loadRepoCatalog(): List<CookingRecipe> {
        val candidates = listOf(
            File("resource/resource/data/cuisine_recipes.json"),
            File("../resource/resource/data/cuisine_recipes.json"),
        )
        val recipesFile = candidates.first { it.isFile }
        val unlocksFile = File(recipesFile.parentFile, "cuisine_unlocks.json")
        return CookingPlanner.loadCatalogFromFile(recipesFile, unlocksFile)
    }

    @Test
    fun `loads full upstream recipe and unlock catalog`() {
        val catalog = loadRepoCatalog()
        assertEquals(165, catalog.size)
        val tea = catalog.first { it.name == "和煦花果茶" }
        assertEquals(CookingAppliance.POT, tea.appliance)
        assertEquals(CookingCategory.SIMPLE, tea.category)
        assertEquals("烹饪等级 1", tea.unlockCondition)
        assertEquals(2, tea.ingredients.size)
    }

    @Test
    fun `double same-ingredient slot requires two units per dish`() {
        val catalog = loadRepoCatalog()
        val soup = catalog.first { it.name == "菌菇汤" }
        val (zeroCraftable, missing) = CookingPlanner.evaluateRecipeAgainstInventory(
            soup,
            mapOf("mushroom" to 1),
        )
        assertEquals(0, zeroCraftable)
        assertEquals(listOf("蘑菇"), missing)

        val (twoCraftable, noMissing) = CookingPlanner.evaluateRecipeAgainstInventory(
            soup,
            mapOf("mushroom" to 5),
        )
        assertEquals(2, twoCraftable)
        assertTrue(noMissing.isEmpty())
    }

    @Test
    fun `reverse lookup prioritizes craftable and unmastered recipes`() {
        val catalog = loadRepoCatalog()
        val inventory = mapOf(
            "mushroom" to 6,
            "any_fruit" to 6,
            "flower" to 4,
        )
        val matches = CookingPlanner.reverseLookupByInventory(
            catalog = catalog,
            inventory = inventory,
            masteredIds = setOf("菌菇汤"),
            proficiencyTarget = 3,
            filter = CookingPlanFilter(appliance = CookingAppliance.POT),
        )
        assertTrue(matches.isNotEmpty())
        val top = matches.first()
        assertTrue(top.maxCraftableDishes > 0)
        assertTrue(top.proficiencyRemaining > 0)
        assertFalse(top.recipe.name == "菌菇汤")
    }

    @Test
    fun `recommended plan respects inventory and keeps fallback flag on empty stock`() {
        val catalog = loadRepoCatalog()
        val emptyPreview = CookingPlanner.buildRecommendedPlan(
            catalog = catalog,
            inventory = emptyMap(),
            fallbackToSelectedOnMissing = true,
        )
        assertTrue(emptyPreview.entries.isEmpty())
        assertTrue(emptyPreview.fallbackToSelectedOnMissing)

        val preview = CookingPlanner.buildRecommendedPlan(
            catalog = catalog,
            inventory = mapOf("mushroom" to 6, "any_fruit" to 6, "flower" to 4),
            maxEntries = 3,
            batchSize = 5,
        )
        assertTrue(preview.entries.isNotEmpty())
        assertTrue(preview.totalRounds >= preview.entries.size)
        assertTrue(preview.estimatedStamina > 0)
    }

    @Test
    fun `serialize and parse round-trip preserves order and clamps bounds`() {
        val entries = listOf(
            CookingPlanEntry("和煦花果茶", CookingAppliance.POT, 3),
            CookingPlanEntry("菌菇汤", CookingAppliance.POT, 150),
            CookingPlanEntry("麦烘蛋糕", CookingAppliance.OVEN, 0),
        )
        val serialized = CookingPlanner.serializePlan(entries)
        assertEquals("pot:和煦花果茶:3,pot:菌菇汤:99,oven:麦烘蛋糕:1", serialized)

        val parsed = CookingPlanner.parsePlan(serialized)
        assertEquals(3, parsed.size)
        assertEquals(99, parsed[1].rounds)
        assertEquals(1, parsed[2].rounds)
        assertEquals(CookingAppliance.OVEN, parsed[2].appliance)
    }

    @Test
    fun `juicer excludes fish ingredients while allowing shellfish and other appliances`() {
        assertFalse(CookingPlanner.isIngredientAllowedForAppliance("any_fish", CookingAppliance.JUICER))
        assertFalse(CookingPlanner.isIngredientAllowedForAppliance("freshwater_fish", CookingAppliance.JUICER))
        assertFalse(CookingPlanner.isIngredientAllowedForAppliance("sea_fish", CookingAppliance.JUICER))
        assertFalse(
            CookingPlanner.isIngredientAllowedForAppliance(
                "红鲑",
                CookingAppliance.JUICER,
                materialCategory = "aquatic",
            ),
        )
        assertTrue(
            CookingPlanner.isIngredientAllowedForAppliance(
                "shellfish",
                CookingAppliance.JUICER,
                materialCategory = "coastal",
            ),
        )
        assertTrue(CookingPlanner.isIngredientAllowedForAppliance("any_fish", CookingAppliance.POT))

        val juicerDrink = CookingRecipe(
            id = "梦幻什锦饮",
            name = "梦幻什锦饮",
            category = CookingCategory.FREE,
            appliance = CookingAppliance.JUICER,
            quality = CookingQuality.GOLD,
            stamina = 10,
            ingredients = listOf(
                IngredientSlot(listOf("any_fish", "shellfish", "any_fruit"), "混合食材", isCategory = true),
            ),
        )
        val potDish = juicerDrink.copy(id = "梦幻什锦砂锅", name = "梦幻什锦砂锅", appliance = CookingAppliance.POT)

        // 仅有鱼类时，榨汁机不可做，煮锅可做
        val (juicerFishOnly, juicerMissing) = CookingPlanner.evaluateRecipeAgainstInventory(
            juicerDrink,
            mapOf("any_fish" to 5),
        )
        assertEquals(0, juicerFishOnly)
        assertEquals(listOf("混合食材"), juicerMissing)

        val (potFishOnly, _) = CookingPlanner.evaluateRecipeAgainstInventory(
            potDish,
            mapOf("any_fish" to 5),
        )
        assertEquals(5, potFishOnly)

        // 有贝类时，榨汁机可做
        val (juicerShellfish, _) = CookingPlanner.evaluateRecipeAgainstInventory(
            juicerDrink,
            mapOf("any_fish" to 5, "shellfish" to 3),
        )
        assertEquals(3, juicerShellfish)
    }
}
