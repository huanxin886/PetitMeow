package com.aliothmoon.maafw.ui.cooking

import com.aliothmoon.maafw.cooking.ALL_FISH_RESERVE_KEY
import com.aliothmoon.maafw.cooking.COOKING_KEEP_ALL
import com.aliothmoon.maafw.cooking.COOKING_PLAN_FIELD_NAME
import com.aliothmoon.maafw.cooking.COOKING_PLAN_OPTION
import com.aliothmoon.maafw.cooking.COOKING_UNLIMITED_PORTIONS
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingCategory
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.CookingPlanDocument
import com.aliothmoon.maafw.cooking.CookingPlanEntry
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.CookingQuality
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.CookingRecipeDetail
import com.aliothmoon.maafw.cooking.IngredientGroup
import com.aliothmoon.maafw.cooking.IngredientGroupItem
import com.aliothmoon.maafw.cooking.IngredientReserveRule
import com.aliothmoon.maafw.cooking.IngredientSlot
import com.aliothmoon.maafw.cooking.MAX_COOKING_PLAN_ENTRIES
import com.aliothmoon.maafw.domain.InputFieldState
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.ResolvedConfiguredTask
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.ui.findActiveAutoCookingTarget
import com.aliothmoon.maafw.ui.options.summarizeCookingBackpackStatus
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** 覆盖菜谱工作台 <-> 做菜规划编辑器双向联动纯逻辑与状态摘要。 */
class RecipeWorkbenchToPlanHelperTest {

    private val apple = CookingItemSpec("30161", "苹果", "Apple", quality = 0, sellPrices = listOf(2, 2, 2))
    private val carp = CookingItemSpec("41002", "草鱼", "Grass Carp", quality = 0, sellPrices = listOf(14, 16, 18))
    private val crab = CookingItemSpec(
        id = "43065",
        name = "梭子蟹",
        enName = "Blue Crab",
        quality = 1,
        sellPrices = listOf(30, 36, 42),
    )

    private val detailsCatalog = CookingDetailsCatalog(
        recipes = mapOf(
            "苹果特饮" to CookingRecipeDetail(slotItems = listOf(listOf("30161"), listOf("30161"))),
            "苹果派" to CookingRecipeDetail(slotItems = listOf(listOf("30161"), listOf("30161"))),
            "海鲜烩" to CookingRecipeDetail(slotItems = listOf(listOf("43065"))),
            "鲜鱼汤" to CookingRecipeDetail(slotItems = listOf(listOf("41002"))),
        ),
        itemsById = listOf(apple, carp, crab).associateBy { it.id },
    )

    private val appleDrink = CookingRecipe(
        id = "苹果特饮",
        name = "苹果特饮",
        category = CookingCategory.SIGNATURE,
        appliance = CookingAppliance.JUICER,
        quality = CookingQuality.PURPLE,
        stamina = 60,
        ingredients = listOf(
            IngredientSlot(listOf("30161"), "苹果"),
            IngredientSlot(listOf("30161"), "苹果"),
        ),
    )

    private val applePie = CookingRecipe(
        id = "苹果派",
        name = "苹果派",
        category = CookingCategory.SIMPLE,
        appliance = CookingAppliance.OVEN,
        quality = CookingQuality.NORMAL,
        stamina = 45,
        ingredients = listOf(
            IngredientSlot(listOf("30161"), "苹果"),
            IngredientSlot(listOf("30161"), "苹果"),
        ),
    )

    private val seafoodStew = CookingRecipe(
        id = "海鲜烩",
        name = "海鲜烩",
        category = CookingCategory.SIMPLE,
        appliance = CookingAppliance.POT,
        quality = CookingQuality.NORMAL,
        stamina = 50,
        ingredients = listOf(
            IngredientSlot(listOf("any_seafood"), "海鲜", isCategory = true),
        ),
    )

    private val fishSoup = CookingRecipe(
        id = "鲜鱼汤",
        name = "鲜鱼汤",
        category = CookingCategory.SIMPLE,
        appliance = CookingAppliance.POT,
        quality = CookingQuality.NORMAL,
        stamina = 35,
        ingredients = listOf(
            IngredientSlot(listOf("any_fish"), "鱼类", isCategory = true),
        ),
    )

    @Test
    fun `computeDefaultAddRounds scales cleanly with craftable dish count`() {
        assertEquals(1, computeDefaultAddRounds(null))
        assertEquals(1, computeDefaultAddRounds(0))
        assertEquals(1, computeDefaultAddRounds(1))
        assertEquals(1, computeDefaultAddRounds(5))
        assertEquals(2, computeDefaultAddRounds(6))
        assertEquals(2, computeDefaultAddRounds(10))
        assertEquals(3, computeDefaultAddRounds(11))
        assertEquals(3, computeDefaultAddRounds(100))
    }

    @Test
    fun `addRecipeToCookingPlanDocument appends increments preserves metadata and enforces max limit`() {
        // 1) 空计划新增
        val first = addRecipeToCookingPlanDocument(null, appleDrink, roundsToAdd = 2)
        assertTrue(first is CookingPlanMutationResult.Updated)
        val firstUpd = first as CookingPlanMutationResult.Updated
        assertTrue(firstUpd.addedNew)
        assertEquals(1, firstUpd.document.entries.size)
        assertEquals("苹果特饮", firstUpd.entry.recipeId)
        assertEquals(2, firstUpd.entry.rounds)

        // 2) 保留既有文档级策略，并累加同名菜谱轮数
        val docWithPolicy = CookingPlanner.serializePlanDocument(
            CookingPlanDocument(
                entries = listOf(CookingPlanEntry("苹果特饮", CookingAppliance.JUICER, 2)),
                maxStars = 2,
                fallbackToSelected = false,
                exploreUnmastered = true,
            ),
        )
        val second = addRecipeToCookingPlanDocument(docWithPolicy, appleDrink, roundsToAdd = 3)
        val secondUpd = second as CookingPlanMutationResult.Updated
        assertFalse(secondUpd.addedNew)
        assertEquals(5, secondUpd.entry.rounds)
        val parsedSecond = CookingPlanner.parsePlanDocument(secondUpd.serialized)
        assertEquals(2, parsedSecond.maxStars)
        assertEquals(false, parsedSecond.fallbackToSelected)
        assertEquals(true, parsedSecond.exploreUnmastered)

        // 3) 无限 (∞) 条目重复加入仍保持 ∞
        val unlimitedDoc = CookingPlanner.serializePlanDocument(
            CookingPlanDocument(
                entries = listOf(CookingPlanEntry("苹果特饮", CookingAppliance.JUICER, COOKING_UNLIMITED_PORTIONS, unlimited = true)),
            ),
        )
        val unlimitedRes = addRecipeToCookingPlanDocument(unlimitedDoc, appleDrink, roundsToAdd = 2) as CookingPlanMutationResult.Updated
        assertTrue(unlimitedRes.entry.unlimited)
        assertEquals(COOKING_UNLIMITED_PORTIONS, unlimitedRes.entry.rounds)

        // 4) 达到 30 道上限时返回 LimitReached
        val fullDoc = CookingPlanner.serializePlanDocument(
            CookingPlanDocument(
                entries = (1..MAX_COOKING_PLAN_ENTRIES).map { idx ->
                    CookingPlanEntry("dish_$idx", CookingAppliance.POT, 1)
                },
            ),
        )
        val limitRes = addRecipeToCookingPlanDocument(fullDoc, fishSoup, roundsToAdd = 1)
        assertEquals(CookingPlanMutationResult.LimitReached(MAX_COOKING_PLAN_ENTRIES), limitRes)
    }

    @Test
    fun `buildInventoryCookingPlanDocument deducts paired id-name keys without double-counting and respects crab guard`() {
        // 模拟 usableStockMap 同时写入 ID 与中文名键：仅 4 个苹果（够做 2 份苹果特饮，扣完后不够再做苹果派）
        val usableInventory = mapOf(
            "30161" to 4,
            "苹果" to 4,
            "43065" to 6,
            "梭子蟹" to 6,
            "41002" to 7,
            "草鱼" to 7,
        )

        // 开启螃蟹护栏：排除海鲜烩，苹果用完给苹果特饮后不再重复排入苹果派，同时排入鲜鱼汤（7 份 -> 2 轮）
        val entriesGuarded = buildRecipeEntries(
            recipes = listOf(appleDrink, applePie, seafoodStew, fishSoup),
            detailsCatalog = detailsCatalog,
            usableInventory = usableInventory,
            crabGuardEnabled = true,
        )
        val guardedPlan = buildInventoryCookingPlanDocument(
            entries = entriesGuarded,
            usableInventory = usableInventory,
            crabGuardEnabled = true,
        )
        assertNotNull(guardedPlan)
        assertEquals(listOf("苹果特饮", "鲜鱼汤"), guardedPlan!!.entries.map { it.recipeId })
        assertEquals(listOf(1, 2), guardedPlan.entries.map { it.rounds })

        // 关闭螃蟹护栏：海鲜烩进入规划
        val entriesUnguarded = buildRecipeEntries(
            recipes = listOf(seafoodStew),
            detailsCatalog = detailsCatalog,
            usableInventory = usableInventory,
            crabGuardEnabled = false,
        )
        val unguardedPlan = buildInventoryCookingPlanDocument(
            entries = entriesUnguarded,
            usableInventory = usableInventory,
            crabGuardEnabled = false,
        )
        assertNotNull(unguardedPlan)
        assertEquals(listOf("海鲜烩"), unguardedPlan!!.entries.map { it.recipeId })
        assertEquals(2, unguardedPlan.entries.single().rounds)

        // 空库存返回 null
        assertNull(buildInventoryCookingPlanDocument(entriesGuarded, emptyMap(), crabGuardEnabled = true))
    }

    @Test
    fun `buildRecipeEntries does not double-count craftableDishes on dual-key usableStockMap`() {
        // 4 个苹果（ID + 中文名双键）对 2 苹果/份的苹果特饮只能做 2 份（严禁 2× 膨胀为 4 份）；
        // 5 条草鱼（双键）对 1 鱼/份的鲜鱼汤只能做 5 份（严禁 2× 膨胀为 10 份导致默认加入轮数误算为 2 轮）。
        val usableInventory = mapOf(
            "30161" to 4,
            "苹果" to 4,
            "41002" to 5,
            "草鱼" to 5,
            "43065" to 3,
            "梭子蟹" to 3,
        )
        val entriesGuarded = buildRecipeEntries(
            recipes = listOf(appleDrink, fishSoup, seafoodStew),
            detailsCatalog = detailsCatalog,
            usableInventory = usableInventory,
            crabGuardEnabled = true,
        )
        val byName = entriesGuarded.associateBy { it.recipe.name }
        assertEquals(2, byName.getValue("苹果特饮").craftableDishes)
        assertEquals(5, byName.getValue("鲜鱼汤").craftableDishes)
        assertEquals(0, byName.getValue("海鲜烩").craftableDishes)
        assertEquals(1, computeDefaultAddRounds(byName.getValue("鲜鱼汤").craftableDishes))

        val entriesUnguarded = buildRecipeEntries(
            recipes = listOf(seafoodStew),
            detailsCatalog = detailsCatalog,
            usableInventory = usableInventory,
            crabGuardEnabled = false,
        )
        assertEquals(3, entriesUnguarded.single().craftableDishes)
    }

    @Test
    fun `mergeAppliedCookingPlanDocument preserves existing document flags`() {
        val existing = CookingPlanner.serializePlanDocument(
            CookingPlanDocument(
                entries = listOf(CookingPlanEntry("旧菜谱", CookingAppliance.POT, 1)),
                maxStars = 2,
                fallbackToSelected = false,
                exploreUnmastered = true,
            ),
        )
        val generated = CookingPlanDocument(
            entries = listOf(CookingPlanEntry("鲜鱼汤", CookingAppliance.POT, 2)),
        )
        val mergedRaw = mergeAppliedCookingPlanDocument(existing, generated)
        val parsed = CookingPlanner.parsePlanDocument(mergedRaw)
        assertEquals(listOf("鲜鱼汤"), parsed.entries.map { it.recipeId })
        assertEquals(2, parsed.maxStars)
        assertEquals(false, parsed.fallbackToSelected)
        assertEquals(true, parsed.exploreUnmastered)
    }

    @Test
    fun `findActiveAutoCookingTarget prefers enabled instance and handles missing task gracefully`() {
        assertNull(findActiveAutoCookingTarget(null))

        val otherTask = ResolvedConfiguredTask(
            instanceId = "inst-other",
            taskName = "PetitCoastalFishing",
            label = "Fishing",
            description = null,
            enabled = true,
            applicable = true,
            missingDefinition = false,
            unavailableReason = null,
            options = emptyList(),
        )
        val configNoCook = ResolvedRunConfiguration(
            id = RunConfigurationId("cfg-1"),
            name = "Default",
            isActive = true,
            tasks = listOf(otherTask),
        )
        assertNull(findActiveAutoCookingTarget(configNoCook))

        val disabledCook = ResolvedConfiguredTask(
            instanceId = "inst-disabled",
            taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
            label = "Cooking",
            description = null,
            enabled = false,
            applicable = true,
            missingDefinition = false,
            unavailableReason = null,
            options = emptyList(),
        )
        val enabledCook = ResolvedConfiguredTask(
            instanceId = "inst-enabled",
            taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
            label = "Cooking",
            description = null,
            enabled = true,
            applicable = true,
            missingDefinition = false,
            unavailableReason = null,
            options = listOf(
                OptionEditorState(
                    name = COOKING_PLAN_OPTION,
                    label = "Plan",
                    description = null,
                    kind = OptionKind.Input,
                    depth = 0,
                    value = null,
                    cases = emptyList(),
                    inputs = listOf(
                        InputFieldState(
                            name = COOKING_PLAN_FIELD_NAME,
                            label = "Plan",
                            pipelineType = PipelineType.StringType,
                            value = """{"version":1,"entries":[{"recipe_id":"鲜鱼汤","appliance":"pot","rounds":1}]}""",
                            default = "",
                            verify = null,
                            patternMessage = null,
                            description = null,
                        ),
                    ),
                ),
            ),
        )
        val configWithBoth = configNoCook.copy(tasks = listOf(disabledCook, enabledCook))
        val target = findActiveAutoCookingTarget(configWithBoth)
        assertNotNull(target)
        assertEquals("inst-enabled", target!!.taskInstanceId)
        assertEquals(COOKING_PLAN_FIELD_NAME, target.fieldName)
        assertTrue(target.rawPlan.contains("鲜鱼汤"))
        assertEquals(mapOf(COOKING_PLAN_FIELD_NAME to "new_json"), target.buildUpdatedInputs("new_json"))
    }

    @Test
    fun `summarizeCookingBackpackStatus computes stocked ingredients reserves groups and crabGuard`() {
        val emptySummary = summarizeCookingBackpackStatus(CookingBackpackState())
        assertEquals(0, emptySummary.stockedIngredientCount)
        assertEquals(0, emptySummary.reserveRuleCount)
        assertEquals(0, emptySummary.ingredientGroupCount)
        assertTrue(emptySummary.crabGuardEnabled)
        assertFalse(emptySummary.hasSyncedInventory)

        val activeState = CookingBackpackState(
            ingredients = mapOf(
                "41002" to listOf(5, 0, 1),
                "30161" to listOf(0),
            ),
            reserves = mapOf(
                ALL_FISH_RESERVE_KEY to IngredientReserveRule(keep = mapOf(3 to COOKING_KEEP_ALL)),
                "empty_rule" to IngredientReserveRule(),
            ),
            ingredientGroups = listOf(
                IngredientGroup("u-1", "Fish", listOf(IngredientGroupItem("41002"))),
            ),
            crabGuardEnabled = false,
            updatedAtMs = 12345L,
        )
        val summary = summarizeCookingBackpackStatus(activeState)
        assertEquals(1, summary.stockedIngredientCount)
        assertEquals(1, summary.reserveRuleCount)
        assertEquals(1, summary.ingredientGroupCount)
        assertFalse(summary.crabGuardEnabled)
        assertTrue(summary.hasSyncedInventory)
    }
}
