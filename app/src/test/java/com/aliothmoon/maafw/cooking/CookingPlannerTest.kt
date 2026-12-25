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
    fun `serialize and parse round-trip outputs canonical JSON and keeps legacy compact compatibility`() {
        val entries = listOf(
            CookingPlanEntry("和煦花果茶", CookingAppliance.POT, 3),
            CookingPlanEntry("菌菇汤", CookingAppliance.POT, 150),
            CookingPlanEntry("麦烘蛋糕", CookingAppliance.OVEN, 0),
        )
        val serialized = CookingPlanner.serializePlan(entries)
        // P1-01：唯一真源输出标准 JSON，包含 C++ 侧解析所需的 recipe_id / recipe_name / target_count 字段
        assertTrue(serialized.startsWith("{"))
        assertTrue(serialized.contains("\"entries\""))
        assertTrue(serialized.contains("\"recipe_id\":\"和煦花果茶\""))
        assertTrue(serialized.contains("\"target_count\":3"))
        assertTrue(serialized.contains("\"target_count\":99"))
        assertTrue(serialized.contains("\"target_count\":1"))

        val parsed = CookingPlanner.parsePlan(serialized)
        assertEquals(3, parsed.size)
        assertEquals("和煦花果茶", parsed[0].recipeId)
        assertEquals(3, parsed[0].rounds)
        assertEquals(99, parsed[1].rounds)
        assertEquals(1, parsed[2].rounds)
        assertEquals(CookingAppliance.OVEN, parsed[2].appliance)

        // 空计划序列化为空串，确保无计划时直调单菜自动烹饪
        assertEquals("", CookingPlanner.serializePlan(emptyList()))

        // 向后兼容旧版 `pot:id:rounds` 紧凑串
        val legacyParsed = CookingPlanner.parsePlan("pot:和煦花果茶:3,oven:麦烘蛋糕:2")
        assertEquals(2, legacyParsed.size)
        assertEquals(CookingAppliance.POT, legacyParsed[0].appliance)
        assertEquals("和煦花果茶", legacyParsed[0].recipeId)
        assertEquals(3, legacyParsed[0].rounds)
        assertEquals(CookingAppliance.OVEN, legacyParsed[1].appliance)
        assertEquals("麦烘蛋糕", legacyParsed[1].recipeId)
        assertEquals(2, legacyParsed[1].rounds)
    }

    @Test
    fun `full CookingPlanDocument JSON round-trip preserves reserves groups crabGuard and unlimited portions`() {
        val doc = CookingPlanDocument(
            entries = listOf(
                CookingPlanEntry(
                    recipeId = "时鱼汤",
                    appliance = CookingAppliance.POT,
                    rounds = COOKING_UNLIMITED_PORTIONS,
                    slotMaterials = listOf(listOf("group:u-fish"), listOf("group:freshwater_fish")),
                    followPrevious = listOf(1),
                    unlimited = true,
                ),
            ),
            reserves = mapOf(
                ALL_FISH_RESERVE_KEY to IngredientReserveRule(keep = mapOf(2 to 2, 3 to COOKING_KEEP_ALL)),
                "41002" to IngredientReserveRule(keep = mapOf(1 to 4), stars = listOf(1, 2)),
            ),
            ingredientGroups = listOf(
                IngredientGroup("u-fish", "便宜鱼", listOf(IngredientGroupItem("41002", 2))),
            ),
            maxStars = 2,
            crabGuardEnabled = false,
            fallbackToSelected = false,
            exploreUnmastered = true,
        )
        val raw = CookingPlanner.serializePlanDocument(doc)
        assertTrue(raw.contains("\"all_fish\""))
        assertTrue(raw.contains("\"crab_guard_enabled\":false"))
        assertTrue(raw.contains("\"target_count\":-1"))

        val roundTrip = CookingPlanner.parsePlanDocument(raw)
        assertEquals(1, roundTrip.entries.size)
        assertTrue(roundTrip.entries[0].unlimited)
        assertEquals(COOKING_UNLIMITED_PORTIONS, roundTrip.entries[0].rounds)
        assertEquals(listOf(1), roundTrip.entries[0].followPrevious)
        assertEquals(COOKING_KEEP_ALL, roundTrip.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(3))
        assertEquals(2, roundTrip.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(2))
        assertEquals(1, roundTrip.ingredientGroups.size)
        assertEquals(2, roundTrip.maxStars)
        assertFalse(roundTrip.crabGuardEnabled)
        assertEquals(false, roundTrip.fallbackToSelected)
        assertEquals(true, roundTrip.exploreUnmastered)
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

        // PR #1317：蟹、虾、龙虾、海胆、任意海鲜与肉类也不可放入榨汁机；贝类/蛋/奶可放，煮锅/烤箱不受限
        for (banned in listOf("any_seafood", "crab", "shrimp", "lobster", "sea_urchin", "meat")) {
            assertFalse(banned, CookingPlanner.isIngredientAllowedForAppliance(banned, CookingAppliance.JUICER))
            assertTrue(banned, CookingPlanner.isIngredientAllowedForAppliance(banned, CookingAppliance.POT))
            assertTrue(banned, CookingPlanner.isIngredientAllowedForAppliance(banned, CookingAppliance.OVEN))
        }
        for (allowed in listOf("shellfish", "egg", "milk")) {
            assertTrue(allowed, CookingPlanner.isIngredientAllowedForAppliance(allowed, CookingAppliance.JUICER))
        }
        assertTrue(
            CookingPlanner.isMaterialAllowedForAppliance(
                "coastal",
                listOf("any_seafood", "shellfish", "meat_dish"),
                CookingAppliance.JUICER,
            ),
        )
        assertFalse(
            CookingPlanner.isMaterialAllowedForAppliance(
                "coastal",
                listOf("any_seafood", "crab", "meat_dish"),
                CookingAppliance.JUICER,
            ),
        )
        assertFalse(
            CookingPlanner.isMaterialAllowedForAppliance(
                "coastal",
                listOf("any_seafood", "meat_dish"),
                CookingAppliance.JUICER,
            ),
        )
        assertFalse(
            CookingPlanner.isMaterialAllowedForAppliance(
                "material",
                listOf("meat", "meat_dish"),
                CookingAppliance.JUICER,
            ),
        )
    }

    @Test
    fun `free-only mixed dishes and batch auto-explore filter quality, deduct stock, and exclude juicer fish`() {
        val simpleDish = CookingRecipe(
            id = "菌菇汤",
            name = "菌菇汤",
            category = CookingCategory.SIMPLE,
            appliance = CookingAppliance.POT,
            quality = CookingQuality.NORMAL,
            stamina = 4,
            ingredients = listOf(IngredientSlot(listOf("mushroom"), "蘑菇", quality = "normal")),
        )
        val goldDish = CookingRecipe(
            id = "金星浓汤",
            name = "金星浓汤",
            category = CookingCategory.SIGNATURE,
            appliance = CookingAppliance.POT,
            quality = CookingQuality.GOLD,
            stamina = 12,
            ingredients = listOf(IngredientSlot(listOf("mushroom"), "金星蘑菇", quality = "gold")),
        )
        val freePot = CookingRecipe(
            id = "梦幻什锦砂锅",
            name = "梦幻什锦砂锅",
            category = CookingCategory.FREE,
            appliance = CookingAppliance.POT,
            quality = CookingQuality.PURPLE,
            stamina = 8,
            ingredients = listOf(
                IngredientSlot(listOf("mushroom"), "蘑菇", quality = "normal"),
                IngredientSlot(listOf("any_fish"), "鱼类", quality = "normal"),
            ),
        )
        val freeJuicer = CookingRecipe(
            id = "梦幻什锦饮",
            name = "梦幻什锦饮",
            category = CookingCategory.FREE,
            appliance = CookingAppliance.JUICER,
            quality = CookingQuality.PURPLE,
            stamina = 8,
            ingredients = listOf(
                IngredientSlot(listOf("any_fish"), "鱼类", quality = "normal"),
            ),
        )
        val catalog = listOf(simpleDish, goldDish, freePot, freeJuicer)

        assertFalse(CookingPlanner.isFreeOnlyDish(simpleDish))
        assertTrue(CookingPlanner.isFreeOnlyDish(freePot))
        assertTrue(CookingPlanner.isFreeOnlyDish(freeJuicer))

        // maxQuality=PURPLE 时排除金星菜；榨汁机仅有鱼类时不可探索；总库存 2 蘑菇 + 1 鱼足够探索 菌菇汤 + 梦幻什锦砂锅
        val plan = CookingPlanner.buildAutoExplorePlan(
            catalog = catalog,
            inventory = mapOf("mushroom" to 2, "any_fish" to 1),
            masteredIds = emptySet(),
            collectedIds = emptySet(),
            maxQuality = CookingQuality.PURPLE,
        )
        assertEquals(listOf("菌菇汤", "梦幻什锦砂锅"), plan.entries.map { it.recipeId })
        assertTrue(plan.entries.all { it.rounds == 1 })
        assertFalse(plan.fallbackToSelectedOnMissing)

        // 仅剩 1 蘑菇时，先探索常规菜 菌菇汤 后库存耗尽，不再排入 梦幻什锦砂锅
        val tightPlan = CookingPlanner.buildAutoExplorePlan(
            catalog = catalog,
            inventory = mapOf("mushroom" to 1, "any_fish" to 1),
            maxQuality = CookingQuality.PURPLE,
        )
        assertEquals(listOf("菌菇汤"), tightPlan.entries.map { it.recipeId })

        // 已收录在图鉴的自由烹饪什锦菜不再重复探索
        val collectedPlan = CookingPlanner.buildAutoExplorePlan(
            catalog = catalog,
            inventory = mapOf("mushroom" to 5, "any_fish" to 5),
            collectedIds = setOf("梦幻什锦砂锅"),
            maxQuality = CookingQuality.PURPLE,
        )
        assertEquals(listOf("菌菇汤"), collectedPlan.entries.map { it.recipeId })
    }
}
