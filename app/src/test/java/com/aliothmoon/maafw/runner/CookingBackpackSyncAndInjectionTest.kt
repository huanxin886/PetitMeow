package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.cooking.ALL_FISH_RESERVE_KEY
import com.aliothmoon.maafw.cooking.COOKING_KEEP_ALL
import com.aliothmoon.maafw.cooking.COOKING_PLAN_FIELD_NAME
import com.aliothmoon.maafw.cooking.COOKING_PLAN_OPTION
import com.aliothmoon.maafw.cooking.CookingAppliance
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingPlanDocument
import com.aliothmoon.maafw.cooking.CookingPlanEntry
import com.aliothmoon.maafw.cooking.CookingPlanIngredient
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.IngredientGroup
import com.aliothmoon.maafw.cooking.IngredientGroupItem
import com.aliothmoon.maafw.cooking.IngredientReserveRule
import com.aliothmoon.maafw.cooking.NO_STAR_LEVEL
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.InputFieldDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import java.io.File
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.BeforeClass
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 覆盖 C++ ↔ Kotlin 实时背包同步总线（`CookingBackpackSyncBus`）与 `RunPlanBuilder` 自动做菜策略注入。
 */
class CookingBackpackSyncAndInjectionTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    companion object {
        private lateinit var baseDefinition: ProjectDefinition

        @JvmStatic
        @BeforeClass
        fun loadFixture() {
            val result = ProjectLoader(
                DirectoryProjectSource(File("src/test/fixtures/PI/M9A")),
            ).load()
            baseDefinition = (result as ProjectLoadResult.Ready).definition
        }
    }

    @After
    fun tearDown() {
        CookingBackpackSyncBus.resetForTest()
    }

    private fun cookingDefinition(): ProjectDefinition {
        val baseTask = baseDefinition.task("启动游戏")!!
        val cookTask = baseTask.copy(
            name = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
            entry = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
            optionNames = listOf(COOKING_PLAN_OPTION, "Cooking_MaxBatch"),
            pipelineOverride = JsonObject(
                mapOf(
                    RunPlanBuilder.AUTO_COOKING_TASK_ENTRY to JsonObject(
                        mapOf(
                            "custom_action_param" to JsonObject(
                                mapOf("mode" to JsonPrimitive("auto_cook")),
                            ),
                        ),
                    ),
                ),
            ),
        )
        val planOption = OptionDefinition.Input(
            name = COOKING_PLAN_OPTION,
            label = "Cooking Plan",
            description = null,
            fields = listOf(
                InputFieldDefinition(
                    name = COOKING_PLAN_FIELD_NAME,
                    label = "Plan",
                    default = "",
                    pipelineType = PipelineType.StringType,
                    verify = null,
                    patternMessage = null,
                    description = null,
                ),
            ),
            pipelineOverride = JsonObject(
                mapOf(
                    RunPlanBuilder.AUTO_COOKING_TASK_ENTRY to JsonObject(
                        mapOf(
                            "custom_action_param" to JsonObject(
                                mapOf(COOKING_PLAN_FIELD_NAME to JsonPrimitive("{$COOKING_PLAN_FIELD_NAME}")),
                            ),
                        ),
                    ),
                ),
            ),
        )
        val maxBatchOption = OptionDefinition.Switch(
            name = "Cooking_MaxBatch",
            label = "Max Batch",
            description = null,
            cases = listOf(
                OptionCaseDefinition(
                    name = "Yes",
                    label = "Yes",
                    description = null,
                    pipelineOverride = JsonObject(
                        mapOf(
                            RunPlanBuilder.AUTO_COOKING_TASK_ENTRY to JsonObject(
                                mapOf(
                                    "custom_action_param" to JsonObject(
                                        mapOf("auto_max_batch" to JsonPrimitive(true)),
                                    ),
                                ),
                            ),
                        ),
                    ),
                    childOptionNames = emptyList(),
                ),
                OptionCaseDefinition(
                    name = "No",
                    label = "No",
                    description = null,
                    pipelineOverride = JsonObject(
                        mapOf(
                            RunPlanBuilder.AUTO_COOKING_TASK_ENTRY to JsonObject(
                                mapOf(
                                    "custom_action_param" to JsonObject(
                                        mapOf("auto_max_batch" to JsonPrimitive(false)),
                                    ),
                                ),
                            ),
                        ),
                    ),
                    childOptionNames = emptyList(),
                ),
            ),
            defaultCase = "Yes",
        )
        return baseDefinition.copy(
            tasks = baseDefinition.tasks + cookTask,
            options = baseDefinition.options + mapOf(
                COOKING_PLAN_OPTION to planOption,
                "Cooking_MaxBatch" to maxBatchOption,
            ),
        )
    }

    private fun configWith(vararg tasks: ConfiguredTask): UserConfiguration {
        val id = RunConfigurationId("cook-test")
        return UserConfiguration(
            initialized = true,
            activeResourceName = "官服",
            configurations = listOf(RunConfiguration(id, "CookTest", tasks.toList())),
            activeConfigurationId = id,
        )
    }

    @Test
    fun `LiveRunMetricsBus dispatches replace merge and consumed metrics to CookingBackpackStore`() {
        val dir = tempFolder.newFolder("acct_live")
        val store = CookingBackpackStore(dir)
        CookingBackpackSyncBus.initialize { store }

        // 1) replace 全量扫描写回（含星级数组、无星级单元素数组与 unresolved 留痕）
        val replaceLine =
            """@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"replace","complete":true,"items":{"41002":[10,4,2],"30161":[8]},"unresolved":[{"material_id":"41002","stars":1,"row":0,"col":2,"reason":"uncertain"}]}"""
        val replacePayload = parsePetitMetricLine(replaceLine)!!
        LiveRunMetricsBus.recordMetric(replacePayload)

        val afterReplace = store.state.value
        assertEquals(CookingBackpackState.COVERAGE_FULL, afterReplace.coverage)
        assertEquals(listOf(10, 4, 2), afterReplace.ingredients["41002"])
        assertEquals(listOf(8), afterReplace.ingredients["30161"])
        assertEquals(1, afterReplace.unresolved.size)
        assertEquals("41002", afterReplace.unresolved.first().materialId)
        assertEquals(2, afterReplace.unresolved.first().col)

        // 2) merge 增量刷新：更新 41002 1★ 并清除对应 unresolved，同时引入新食材局部星级保留 unreadLevels
        val mergeLine =
            """@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"merge","readings":{"41002":{"1":7},"41003":{"2":5}}}"""
        LiveRunMetricsBus.recordMetric(parsePetitMetricLine(mergeLine)!!)

        val afterMerge = store.state.value
        assertEquals(listOf(7, 4, 2), afterMerge.ingredients["41002"])
        assertEquals(listOf(0, 5, 0), afterMerge.ingredients["41003"])
        assertTrue(afterMerge.unresolved.isEmpty())

        // 3) cooking_consumed 烹后自动扣减：仅扣已核实星级且夹紧至 0
        val consumedLine =
            """@@PETIT:METRIC@@ {"phase":"cooking_consumed","recipe_id":"tomato_egg","dishes":5,"used":{"41002":{"1":5},"30161":{"0":12}}}"""
        LiveRunMetricsBus.recordMetric(parsePetitMetricLine(consumedLine)!!)

        val afterConsumed = store.state.value
        assertEquals(listOf(2, 4, 2), afterConsumed.ingredients["41002"])
        assertEquals(listOf(0), afterConsumed.ingredients["30161"])
    }

    @Test
    fun `CookingBackpackSyncBus guards against malformed negative and star-schema-mismatched payloads`() {
        val dir = tempFolder.newFolder("acct_guard")
        val store = CookingBackpackStore(dir)
        CookingBackpackSyncBus.initialize { store }

        // 初始写入合法数据：30161 为无星级 [10]，41002 为三星级 [5, 2, 1]
        assertTrue(
            store.replaceInventory(
                mapOf("30161" to listOf(10), "41002" to listOf(5, 2, 1)),
                complete = true,
            ).isSuccess,
        )

        // replace 缺少 items 字段 -> 绝不清空既有库存
        LiveRunMetricsBus.recordMetric(
            parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"replace","complete":true}""")!!,
        )
        assertEquals(listOf(10), store.state.value.ingredients["30161"])

        // merge 中混入负值、混合 0+1 星级、星级模式不匹配（30161 为无星级却传来 1★）与合法更新 41002:{"2":6}
        val mixedMerge =
            """@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"merge","readings":{"30161":{"1":3},"bad_neg":{"1":-4},"bad_mix":{"0":1,"1":2},"41002":{"2":6}}}"""
        LiveRunMetricsBus.recordMetric(parsePetitMetricLine(mixedMerge)!!)

        val state = store.state.value
        assertEquals(listOf(10), state.ingredients["30161"])
        assertNull(state.ingredients["bad_neg"])
        assertNull(state.ingredients["bad_mix"])
        assertEquals(listOf(5, 6, 1), state.ingredients["41002"])

        // cooking_consumed 负值与非法星级不崩溃且不影响合法项
        val mixedConsumed =
            """@@PETIT:METRIC@@ {"phase":"cooking_consumed","used":{"41002":{"1":-3},"30161":{"0":4}}}"""
        LiveRunMetricsBus.recordMetric(parsePetitMetricLine(mixedConsumed)!!)
        assertEquals(listOf(5, 6, 1), store.state.value.ingredients["41002"])
        assertEquals(listOf(6), store.state.value.ingredients["30161"])
    }

    @Test
    fun `CookingBackpackSyncBus follows account switchDir and phases do not clobber active UI stage`() {
        val acctA = tempFolder.newFolder("acct_a")
        val acctB = tempFolder.newFolder("acct_b")
        val store = CookingBackpackStore(acctA)
        CookingBackpackSyncBus.initialize { store }

        LiveRunMetricsBus.recordMetric(
            parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"replace","items":{"30161":[9]}}""")!!,
        )
        assertEquals(listOf(9), store.state.value.ingredients["30161"])

        // 切账号后写入仅落入账号 B，账号 A 数据保持独立
        store.switchDir(acctB)
        LiveRunMetricsBus.recordMetric(
            parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"replace","items":{"30161":[3]}}""")!!,
        )
        assertEquals(listOf(3), store.state.value.ingredients["30161"])
        assertEquals(listOf(9), store.switchDir(acctA).ingredients["30161"])

        // LiveRunMetricsAccumulator 不应被侧信道同步 phase 覆盖当前界面阶段
        val acc = LiveRunMetricsAccumulator()
        acc.beginRun("run-1")
        acc.mergeMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_loop","step_count":2}""")!!)
        assertEquals("cooking_loop", acc.snapshot().phase)

        acc.mergeMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_inventory_sync","mode":"merge","readings":{"30161":{"0":4}}}""")!!)
        acc.mergeMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"cooking_consumed","dishes":1,"used":{"30161":{"0":1}}}""")!!)
        assertEquals("cooking_loop", acc.snapshot().phase)
    }

    @Test
    fun `RunPlanBuilder injects crabGuard reserves and ingredientGroups into PetitAutoCooking preserving user plan`() {
        val def = cookingDefinition()
        val userDoc = CookingPlanDocument(
            entries = listOf(
                CookingPlanEntry(
                    recipeId = "时鱼汤",
                    appliance = CookingAppliance.POT,
                    rounds = 4,
                    recipeName = "时鱼汤",
                ),
            ),
            reserves = mapOf(
                "30161" to IngredientReserveRule(keep = mapOf(NO_STAR_LEVEL to 3)),
            ),
            maxStars = 2,
            crabGuardEnabled = true,
            fallbackToSelected = false,
            exploreUnmastered = true,
        )
        val userPlanJson = CookingPlanner.serializePlanDocument(userDoc)
        val backpackState = CookingBackpackState(
            reserves = mapOf(
                ALL_FISH_RESERVE_KEY to IngredientReserveRule(keep = mapOf(2 to 2, 3 to COOKING_KEEP_ALL)),
                "30161" to IngredientReserveRule(keep = mapOf(NO_STAR_LEVEL to 9)),
            ),
            ingredientGroups = listOf(
                IngredientGroup("u-cheap", "CheapFish", listOf(IngredientGroupItem("41002", 2))),
            ),
            crabGuardEnabled = false,
        )

        val result = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to userPlanJson)),
                        "Cooking_MaxBatch" to OptionValue.SingleCase("Yes"),
                    ),
                ),
            ),
            cookingBackpackState = backpackState,
        )

        assertTrue("Expected Success, got $result", result is RunPlanResult.Success)
        val runtimeTask = (result as RunPlanResult.Success).plan.tasks.single()
        val cap = runtimeTask.pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject

        // 保留深合并的既有参数（mode / auto_max_batch），不发生整对象覆写丢失
        assertEquals("auto_cook", cap["mode"]!!.jsonPrimitive.content)
        assertEquals(true, cap["auto_max_batch"]!!.jsonPrimitive.boolean)
        // 顶层注入 crab_guard_enabled
        assertEquals(false, cap["crab_guard_enabled"]!!.jsonPrimitive.boolean)

        val mergedPlanRaw = cap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content
        val mergedDoc = CookingPlanner.parsePlanDocument(mergedPlanRaw)
        assertEquals(1, mergedDoc.entries.size)
        assertEquals("时鱼汤", mergedDoc.entries.single().recipeId)
        assertEquals(4, mergedDoc.entries.single().rounds)
        assertEquals(2, mergedDoc.maxStars)
        assertEquals(false, mergedDoc.fallbackToSelected)
        assertEquals(true, mergedDoc.exploreUnmastered)
        assertFalse(mergedDoc.crabGuardEnabled)
        // 仓库权威保留规则被注入，同时计划内显式保留项不被覆盖
        assertEquals(COOKING_KEEP_ALL, mergedDoc.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(3))
        assertEquals(2, mergedDoc.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(2))
        assertEquals(3, mergedDoc.reserves["30161"]?.keepAt(NO_STAR_LEVEL))
        assertEquals(listOf("u-cheap"), mergedDoc.ingredientGroups.map { it.id })
    }

    @Test
    fun `RunPlanBuilder injects top-level crabGuard on empty plan without fabricating empty cooking_plan JSON`() {
        val def = cookingDefinition()
        val backpackState = CookingBackpackState(
            reserves = mapOf(ALL_FISH_RESERVE_KEY to IngredientReserveRule(keep = mapOf(3 to COOKING_KEEP_ALL))),
            crabGuardEnabled = false,
        )
        val result = RunPlanBuilder.build(
            definition = def,
            config = configWith(ConfiguredTask(taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY, enabled = true)),
            cookingBackpackState = backpackState,
        )
        assertTrue(result is RunPlanResult.Success)
        val cap = (result as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject

        assertEquals(false, cap["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertEquals("", cap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content)
        assertEquals("auto_cook", cap["mode"]!!.jsonPrimitive.content)
    }

    @Test
    fun `RunPlanBuilder preserves malformed cooking_plan JSON fail-closed while still injecting top-level crabGuard`() {
        val def = cookingDefinition()
        val brokenJson = "{not-valid-json"
        val result = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to brokenJson)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(crabGuardEnabled = false),
        )
        assertTrue(result is RunPlanResult.Success)
        val cap = (result as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(brokenJson, cap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content)
        assertEquals(false, cap["crab_guard_enabled"]!!.jsonPrimitive.boolean)
    }

    @Test
    fun `RunPlanBuilder preserves entry ingredients mastered and explicit crab_guard_enabled across backpack injection`() {
        val def = cookingDefinition()
        val explicitTruePlan = """
            {
              "version": 1,
              "crab_guard_enabled": true,
              "entries": [
                {
                  "recipe_id": "苹果派",
                  "recipe_name": "苹果派",
                  "appliance": "oven",
                  "rounds": 2,
                  "mastered": true,
                  "ingredients": [{"name": "苹果", "count": 2}, {"name": "小麦", "count": 1}]
                }
              ]
            }
        """.trimIndent()
        val result = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to explicitTruePlan)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(
                reserves = mapOf(ALL_FISH_RESERVE_KEY to IngredientReserveRule(keep = mapOf(3 to COOKING_KEEP_ALL))),
                crabGuardEnabled = false,
            ),
        )
        assertTrue(result is RunPlanResult.Success)
        val cap = (result as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        val mergedRaw = cap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content
        assertTrue("Explicit crab_guard_enabled=true must remain emitted", mergedRaw.contains("\"crab_guard_enabled\":true"))

        val mergedDoc = CookingPlanner.parsePlanDocument(mergedRaw)
        assertTrue(mergedDoc.hasExplicitCrabGuard)
        assertTrue(mergedDoc.crabGuardEnabled)
        assertEquals(COOKING_KEEP_ALL, mergedDoc.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(3))
        val entry = mergedDoc.entries.single()
        assertEquals(true, entry.mastered)
        assertEquals(
            listOf(CookingPlanIngredient("苹果", 2), CookingPlanIngredient("小麦", 1)),
            entry.ingredients,
        )

        // 计划显式声明 crab_guard_enabled=false 时也不被 backpackState.crabGuardEnabled=true 覆盖
        val explicitFalsePlan = """{"version":1,"crab_guard_enabled":false,"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val resFalse = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to explicitFalsePlan)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(crabGuardEnabled = true),
        )
        assertTrue(resFalse is RunPlanResult.Success)
        val mergedFalseRaw = (resFalse as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content
        val mergedFalseDoc = CookingPlanner.parsePlanDocument(mergedFalseRaw)
        assertTrue(mergedFalseDoc.hasExplicitCrabGuard)
        assertFalse(mergedFalseDoc.crabGuardEnabled)
    }

    @Test
    fun `RunPlanBuilder injects excluded_items on empty plan and applies tri-state merge on cooking_plan`() {
        val def = cookingDefinition()

        // 1. 空计划：顶层必须透传 excluded_items，且不伪造空 cooking_plan JSON
        val emptyPlanRes = RunPlanBuilder.build(
            definition = def,
            config = configWith(ConfiguredTask(taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY, enabled = true)),
            cookingBackpackState = CookingBackpackState(excludedItems = listOf("30161", "41001")),
        )
        assertTrue(emptyPlanRes is RunPlanResult.Success)
        val emptyCap = (emptyPlanRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(listOf("30161", "41001"), emptyCap["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content })
        assertEquals("", emptyCap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content)

        // 2. 非空计划未声明 excluded_items -> 继承账号级 excludedItems 到计划 JSON 与顶层
        val omittedPlan = """{"version":1,"entries":[{"recipe_id":"时鱼汤","rounds":2}]}"""
        val inheritedRes = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to omittedPlan)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(excludedItems = listOf("30161", "41001")),
        )
        assertTrue(inheritedRes is RunPlanResult.Success)
        val inheritedCap = (inheritedRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(listOf("30161", "41001"), inheritedCap["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content })
        val inheritedDoc = CookingPlanner.parsePlanDocument(inheritedCap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content)
        assertTrue(inheritedDoc.hasExplicitExcludedItems)
        assertEquals(listOf("30161", "41001"), inheritedDoc.excludedItems)

        // 3. 非空计划显式指定非空 excluded_items -> 尊重计划显式列表不被账号覆盖
        val explicitNonEmptyPlan = """{"version":1,"excluded_items":["43065"],"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val explicitNonEmptyRes = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to explicitNonEmptyPlan)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(excludedItems = listOf("30161")),
        )
        assertTrue(explicitNonEmptyRes is RunPlanResult.Success)
        val explicitNonEmptyDoc = CookingPlanner.parsePlanDocument(
            (explicitNonEmptyRes as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
                .jsonObject["custom_action_param"]!!.jsonObject[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content,
        )
        assertTrue(explicitNonEmptyDoc.hasExplicitExcludedItems)
        assertEquals(listOf("43065"), explicitNonEmptyDoc.excludedItems)

        // 4. 非空计划显式指定空数组 excluded_items=[] -> 尊重显式清空覆盖，序列化保留 "excluded_items":[]
        val explicitEmptyPlan = """{"version":1,"excluded_items":[],"entries":[{"recipe_id":"时鱼汤","rounds":1}]}"""
        val explicitEmptyRes = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to explicitEmptyPlan)),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(excludedItems = listOf("30161", "41001")),
        )
        assertTrue(explicitEmptyRes is RunPlanResult.Success)
        val explicitEmptyRaw = (explicitEmptyRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content
        assertTrue(explicitEmptyRaw.contains("\"excluded_items\":[]"))
        val explicitEmptyDoc = CookingPlanner.parsePlanDocument(explicitEmptyRaw)
        assertTrue(explicitEmptyDoc.hasExplicitExcludedItems)
        assertTrue(explicitEmptyDoc.excludedItems.isEmpty())

        // 5. 畸形计划 JSON 保持原样交由 C++ fail-closed，但顶层 excluded_items 仍照常透传
        val brokenPlanRes = RunPlanBuilder.build(
            definition = def,
            config = configWith(
                ConfiguredTask(
                    taskName = RunPlanBuilder.AUTO_COOKING_TASK_ENTRY,
                    enabled = true,
                    optionValues = mapOf(
                        COOKING_PLAN_OPTION to OptionValue.Inputs(mapOf(COOKING_PLAN_FIELD_NAME to "{broken")),
                    ),
                ),
            ),
            cookingBackpackState = CookingBackpackState(excludedItems = listOf("30161")),
        )
        assertTrue(brokenPlanRes is RunPlanResult.Success)
        val brokenCap = (brokenPlanRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()[RunPlanBuilder.AUTO_COOKING_TASK_ENTRY]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals("{broken", brokenCap[COOKING_PLAN_FIELD_NAME]!!.jsonPrimitive.content)
        assertEquals(listOf("30161"), brokenCap["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content })
    }
}
