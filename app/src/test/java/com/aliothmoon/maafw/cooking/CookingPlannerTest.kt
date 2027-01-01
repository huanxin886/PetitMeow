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

    @Test
    fun `round-trip preserves entry ingredients and mastered alongside target_count and rounds`() {
        val raw = """
            {
              "version": 1,
              "entries": [
                {
                  "recipe_id": "苹果派",
                  "recipe_name": "苹果派",
                  "appliance": "oven",
                  "rounds": 2,
                  "mastered": true,
                  "ingredients": [
                    {"name": "苹果", "count": 2},
                    {"name": "小麦", "count": 1},
                    {"name": "", "count": 3},
                    {"name": "坏项", "count": 0}
                  ]
                },
                {
                  "recipe_id": "菌菇汤",
                  "appliance": "pot",
                  "rounds": 1,
                  "mastered": false
                }
              ]
            }
        """.trimIndent()
        val parsed = CookingPlanner.parsePlanDocument(raw)
        assertEquals(2, parsed.entries.size)
        assertEquals(true, parsed.entries[0].mastered)
        assertEquals(
            listOf(CookingPlanIngredient("苹果", 2), CookingPlanIngredient("小麦", 1)),
            parsed.entries[0].ingredients,
        )
        assertEquals(false, parsed.entries[1].mastered)
        assertTrue(parsed.entries[1].ingredients.isEmpty())

        val reserialized = CookingPlanner.serializePlanDocument(parsed)
        assertTrue(reserialized.contains("\"target_count\":2"))
        assertTrue(reserialized.contains("\"rounds\":2"))
        assertTrue(reserialized.contains("\"mastered\":true"))
        assertTrue(reserialized.contains("\"mastered\":false"))
        assertTrue(reserialized.contains("\"ingredients\""))

        val reparsed = CookingPlanner.parsePlanDocument(reserialized)
        assertEquals(parsed.entries[0].ingredients, reparsed.entries[0].ingredients)
        assertEquals(true, reparsed.entries[0].mastered)
        assertEquals(false, reparsed.entries[1].mastered)
    }

    @Test
    fun `hasExplicitCrabGuard distinguishes omitted from explicit true and false`() {
        val omittedRaw = """{"version":1,"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val omitted = CookingPlanner.parsePlanDocument(omittedRaw)
        assertFalse(omitted.hasExplicitCrabGuard)
        assertTrue(omitted.crabGuardEnabled)
        assertFalse(CookingPlanner.serializePlanDocument(omitted).contains("crab_guard_enabled"))

        val explicitTrueRaw = """{"version":1,"crab_guard_enabled":true,"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val explicitTrue = CookingPlanner.parsePlanDocument(explicitTrueRaw)
        assertTrue(explicitTrue.hasExplicitCrabGuard)
        assertTrue(explicitTrue.crabGuardEnabled)
        val serializedTrue = CookingPlanner.serializePlanDocument(explicitTrue)
        assertTrue(serializedTrue.contains("\"crab_guard_enabled\":true"))

        val explicitFalseRaw = """{"version":1,"crabGuardEnabled":false,"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val explicitFalse = CookingPlanner.parsePlanDocument(explicitFalseRaw)
        assertTrue(explicitFalse.hasExplicitCrabGuard)
        assertFalse(explicitFalse.crabGuardEnabled)
        assertTrue(CookingPlanner.serializePlanDocument(explicitFalse).contains("\"crab_guard_enabled\":false"))
    }

    @Test
    fun `evaluateRecipeAgainstInventory avoids double-counting paired token and label aliases`() {
        val catalog = loadRepoCatalog()
        val soup = catalog.first { it.name == "菌菇汤" }
        // 同一种食材同时以英文 token（mushroom）与中文标签（蘑菇）入表时，不得把 2 个蘑菇误算为 4 个
        val (craftable, missing) = CookingPlanner.evaluateRecipeAgainstInventory(
            soup,
            mapOf("mushroom" to 2, "蘑菇" to 2),
        )
        assertEquals(1, craftable)
        assertTrue(missing.isEmpty())
    }

    @Test
    fun `excludedItems round-trip preserves order deduplication and tri-state explicit semantics`() {
        val omittedRaw = """{"version":1,"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val omitted = CookingPlanner.parsePlanDocument(omittedRaw)
        assertFalse(omitted.hasExplicitExcludedItems)
        assertTrue(omitted.excludedItems.isEmpty())
        assertFalse(CookingPlanner.serializePlanDocument(omitted).contains("excluded_items"))

        val explicitEmptyRaw = """{"version":1,"excluded_items":[],"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val explicitEmpty = CookingPlanner.parsePlanDocument(explicitEmptyRaw)
        assertTrue(explicitEmpty.hasExplicitExcludedItems)
        assertTrue(explicitEmpty.excludedItems.isEmpty())
        val serializedEmpty = CookingPlanner.serializePlanDocument(explicitEmpty)
        assertTrue(serializedEmpty.contains("\"excluded_items\":[]"))

        val doc = CookingPlanDocument(
            entries = listOf(CookingPlanEntry(recipeId = "时鱼汤", appliance = CookingAppliance.POT, rounds = 2)),
            excludedItems = listOf(" 30161 ", "41001", "30161", ""),
            hasExplicitExcludedItems = true,
        )
        val raw = CookingPlanner.serializePlanDocument(doc)
        assertTrue(raw.contains("\"excluded_items\":[\"30161\",\"41001\"]"))

        val roundTrip = CookingPlanner.parsePlanDocument(raw)
        assertTrue(roundTrip.hasExplicitExcludedItems)
        assertEquals(listOf("30161", "41001"), roundTrip.excludedItems)

        val camelRaw = """{"version":1,"excludedItems":["43065"," 30161 ","43065"],"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val camelParsed = CookingPlanner.parsePlanDocument(camelRaw)
        assertTrue(camelParsed.hasExplicitExcludedItems)
        assertEquals(listOf("43065", "30161"), camelParsed.excludedItems)
    }

    @Test
    fun `PR 1690 and 1881 estimateRecipeRounds respects quality thresholds and unmastered single-portion ramp`() {
        val catalog = loadRepoCatalog()
        val profFile = listOf(
            File("app/src/main/assets/data/cuisine_proficiency.json"),
            File("src/main/assets/data/cuisine_proficiency.json"),
        ).first { it.isFile }
        val thresholds = CookingPlanner.loadProficiencyThresholdsFromFile(profFile)
        assertEquals(5, thresholds.normal)
        assertEquals(null, thresholds.purple)
        assertEquals(3, thresholds.gold)

        val byName = catalog.associateBy { it.name }
        val normalDish = byName.getValue("和煦花果茶")
        val goldDish = byName.getValue("梦幻双色升鱼筵")
        val purpleDish = byName.getValue("四时蔬果汤")
        val freeDish = catalog.first { it.category == CookingCategory.FREE }

        // Matches upstream tests/fixtures/cooking/proficiency.json exactly:
        assertEquals(RecipeRoundEstimate(6, RoundBound.ABOUT), CookingPlanner.estimateRecipeRounds(normalDish, 8, 1, thresholds))
        assertEquals(RecipeRoundEstimate(4, RoundBound.ABOUT), CookingPlanner.estimateRecipeRounds(goldDish, 8, 1, thresholds))
        assertEquals(RecipeRoundEstimate(3, RoundBound.MOST), CookingPlanner.estimateRecipeRounds(goldDish, 3, 1, thresholds))
        assertEquals(RecipeRoundEstimate(8, RoundBound.ABOUT), CookingPlanner.estimateRecipeRounds(purpleDish, 8, 1, thresholds))

        // Mastered (>= 2) always batches 5 per round with EXACT bound.
        assertEquals(RecipeRoundEstimate(2, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(normalDish, 8, 2, thresholds))
        assertEquals(RecipeRoundEstimate(2, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(goldDish, 8, 2, thresholds))
        assertEquals(RecipeRoundEstimate(2, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(purpleDish, 8, 2, thresholds))

        // Unknown proficiency (null) assumes unmastered ramp; 0/1/unlimited/free behave accurately.
        assertEquals(RecipeRoundEstimate(5, RoundBound.MOST), CookingPlanner.estimateRecipeRounds(normalDish, 5, null, thresholds))
        assertEquals(RecipeRoundEstimate(7, RoundBound.ABOUT), CookingPlanner.estimateRecipeRounds(normalDish, 12, null, thresholds))
        assertEquals(RecipeRoundEstimate(1, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(normalDish, 1, null, thresholds))
        assertEquals(RecipeRoundEstimate(0, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(normalDish, 0, 1, thresholds))
        assertEquals(null, CookingPlanner.estimateRecipeRounds(normalDish, COOKING_UNLIMITED_PORTIONS, 1, thresholds))
        assertEquals(RecipeRoundEstimate(12, RoundBound.EXACT), CookingPlanner.estimateRecipeRounds(freeDish, 12, 1, thresholds))
    }
}
