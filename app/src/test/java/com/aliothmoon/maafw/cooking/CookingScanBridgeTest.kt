package com.aliothmoon.maafw.cooking

import com.aliothmoon.maafw.runner.parsePetitMetricLine
import com.aliothmoon.maafw.ui.cooking.RecipeExploreLaunchConfig
import com.aliothmoon.maafw.ui.cooking.RecipeExploreQualityCap
import com.aliothmoon.maafw.ui.cooking.RecipeExploreUiMode
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 覆盖 Wave 4 `CookingScanBridge` 三类结构化事件解析、Store 双向安全写回、
 * StateFlow 摘要/未识别槽位/配方提示更新，以及 `RecipeExploreLaunchConfig` 序列化护栏。
 */
class CookingScanBridgeTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        CookingScanBridge.resetForTest()
    }

    @Test
    fun `inventory scan complete event replaces backpack store and exposes unresolved slots`() {
        val dir = tempFolder.newFolder("acct_inv_complete")
        val backpackStore = CookingBackpackStore(dir)
        val collectionStore = RecipeCollectionStore(dir)
        CookingScanBridge.initialize(
            backpackStoreProvider = { backpackStore },
            collectionStoreProvider = { collectionStore },
        )

        val line =
            """@@PETIT:METRIC@@ {"schema_version":1,"task":"PetitCookingInventoryScan","phase":"cooking_inventory_scan_result","session":"s1","complete":true,"truncated":false,"pages_scanned":3,"named_stacks":4,"items":{"30161":[12],"41002":[6,3,1]},"unresolved":[{"material_id":"41003","name":"鲈鱼","rank":1,"stars":2,"row":2,"col":1,"count":null,"reason":"count_unreadable"}],"warnings":["1 格数量未读清"]}"""
        val payload = requireNotNull(parsePetitMetricLine(line))
        assertTrue(CookingScanBridge.onMetric(payload, nowMs = 1_000L))

        val backpack = backpackStore.state.value
        assertEquals(CookingBackpackState.COVERAGE_FULL, backpack.coverage)
        assertEquals(listOf(12), backpack.ingredients["30161"])
        assertEquals(listOf(6, 3, 1), backpack.ingredients["41002"])
        assertEquals(1, backpack.unresolved.size)
        assertEquals("41003", backpack.unresolved.first().materialId)
        assertEquals("count_unreadable", backpack.unresolved.first().reason)

        val summary = CookingScanBridge.latestInventoryScan.value
        assertNotNull(summary)
        assertTrue(summary!!.complete)
        assertFalse(summary.truncated)
        assertEquals(3, summary.pagesScanned)
        assertEquals(2, summary.itemCount)
        assertEquals(1, CookingScanBridge.unresolvedSlots.value.size)
        assertEquals("鲈鱼", CookingScanBridge.unresolvedSlots.value.first().name)
        assertEquals(summary, CookingScanBridge.snapshot.value.latestInventoryScan)
    }

    @Test
    fun `partial inventory scan merges without wiping existing items and skips star mismatch`() {
        val dir = tempFolder.newFolder("acct_inv_partial")
        val backpackStore = CookingBackpackStore(dir)
        assertTrue(
            backpackStore.replaceInventory(
                items = mapOf("30161" to listOf(10), "41002" to listOf(5, 2, 1)),
                complete = true,
            ).isSuccess,
        )
        CookingScanBridge.initialize(
            backpackStoreProvider = { backpackStore },
            collectionStoreProvider = { null },
        )

        // 局部扫描（complete=false）：更新 41002、新增 41005、对 30161 故意传 3 星数组（应按星级模式冲突跳过），且不清空既有 30161
        val raw =
            """{"schema_version":1,"phase":"cooking_inventory_scan_result","complete":false,"truncated":true,"pages_scanned":2,"items":{"41002":[8,4,2],"41005":[3],"30161":[1,2,3]},"unresolved":[],"warnings":["truncated"]}"""
        assertTrue(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_INVENTORY_SCAN_RESULT, raw, nowMs = 2_000L))

        val state = backpackStore.state.value
        assertEquals(listOf(10), state.ingredients["30161"])
        assertEquals(listOf(8, 4, 2), state.ingredients["41002"])
        assertEquals(listOf(3), state.ingredients["41005"])
        assertTrue(CookingScanBridge.latestInventoryScan.value!!.truncated)

        // 空 items 的扫描事件必须 fail-closed，绝不清空已有库存
        val emptyRaw =
            """{"schema_version":1,"phase":"cooking_inventory_scan_result","complete":true,"items":{},"unresolved":[{"row":0,"col":0,"reason":"icon_unrecognized"}]}"""
        assertTrue(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_INVENTORY_SCAN_RESULT, emptyRaw, nowMs = 3_000L))
        assertEquals(listOf(10), backpackStore.state.value.ingredients["30161"])
        assertEquals(1, CookingScanBridge.unresolvedSlots.value.size)
    }

    @Test
    fun `recipe scan result updates cooking level proficiencies and locked state preserving collection`() {
        val dir = tempFolder.newFolder("acct_recipe_scan")
        val collectionStore = RecipeCollectionStore(dir)
        // 预先标记图鉴收集态与一道将被确认未解锁的菜，验证 collectedIds 严格保留不动
        assertTrue(collectionStore.setCollected("秘制炖肉", true).isSuccess)
        assertTrue(collectionStore.setUnlocked("秘制炖肉", true).isSuccess)

        CookingScanBridge.initialize(
            backpackStoreProvider = { null },
            collectionStoreProvider = { collectionStore },
        )

        val line =
            """@@PETIT:METRIC@@ {"schema_version":1,"task":"PetitCookingRecipeScan","phase":"cooking_recipe_scan_result","cooking_level":8,"tabs_scanned":["simple","secret"],"complete":true,"truncated":false,"unlocked":{"和煦花果茶":4,"时鱼汤":0,"苹果派":null},"mastered":["和煦花果茶"],"pending":["时鱼汤"],"locked":["秘制炖肉"],"notes":[]}"""
        assertTrue(CookingScanBridge.onMetric(requireNotNull(parsePetitMetricLine(line)), nowMs = 4_000L))

        val st = collectionStore.state.value
        assertEquals(8, st.cookingLevel)
        assertTrue(st.isUnlocked("和煦花果茶"))
        assertEquals(4, st.proficiencyOf("和煦花果茶"))
        assertTrue(st.isUnlocked("时鱼汤"))
        assertEquals(0, st.proficiencyOf("时鱼汤"))
        assertTrue(st.isUnlocked("苹果派"))
        assertNull(st.proficiencyOf("苹果派"))
        assertFalse(st.isUnlocked("秘制炖肉"))
        // PR #1902 不变量：图鉴收集标记严禁被菜谱列表未解锁状态清除
        assertTrue(st.isCollected("秘制炖肉"))

        val summary = CookingScanBridge.latestRecipeScan.value
        assertNotNull(summary)
        assertEquals(8, summary!!.cookingLevel)
        assertEquals(3, summary.unlockedCount)
        assertEquals(1, summary.masteredCount)
        assertEquals(1, summary.pendingCount)
        assertEquals(1, summary.lockedCount)
    }

    @Test
    fun `recipe explore hint event updates read-only hints without mutating stores`() {
        val dir = tempFolder.newFolder("acct_hint")
        val backpackStore = CookingBackpackStore(dir)
        val collectionStore = RecipeCollectionStore(dir)
        assertTrue(backpackStore.replaceInventory(mapOf("30161" to listOf(5)), complete = true).isSuccess)
        CookingScanBridge.initialize(
            backpackStoreProvider = { backpackStore },
            collectionStoreProvider = { collectionStore },
        )

        val line =
            """@@PETIT:METRIC@@ {"schema_version":1,"task":"PetitRecipeExplore","phase":"recipe_explore_hint","mode":"hint","max_quality":"blue","reserve":2,"confirm_rare":false,"zero_consumption":true,"total_hints":1,"hints":[{"recipe_id":"和煦花果茶","recipe_name":"和煦花果茶","appliance":"pot","category":"simple","quality":"normal","status":"pending","explorable":true,"recommended_slots":["水果类/鲜花","鲜花"],"missing_or_blocked":[],"note":"zero cost hint"}]}"""
        assertTrue(CookingScanBridge.onMetric(requireNotNull(parsePetitMetricLine(line)), nowMs = 5_000L))

        val hintSummary = CookingScanBridge.latestExploreHints.value
        assertNotNull(hintSummary)
        assertEquals("hint", hintSummary!!.mode)
        assertEquals("blue", hintSummary.maxQuality)
        assertEquals(2, hintSummary.reserve)
        assertFalse(hintSummary.confirmRare)
        assertTrue(hintSummary.zeroConsumption)
        assertEquals(1, hintSummary.hints.size)
        assertEquals("和煦花果茶", hintSummary.hints.first().recipeName)
        assertEquals(listOf("水果类/鲜花", "鲜花"), hintSummary.hints.first().recommendedSlots)

        // 零副作用验证：两个 Store 原封不动
        assertEquals(listOf(5), backpackStore.state.value.ingredients["30161"])
        assertTrue(collectionStore.state.value.unlockedIds.isEmpty())
    }

    @Test
    fun `malformed or unrelated events are safely ignored`() {
        assertFalse(CookingScanBridge.onEventJson("unknown_phase", "{}"))
        assertFalse(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_INVENTORY_SCAN_RESULT, "{bad"))
        assertFalse(
            CookingScanBridge.onEventJson(
                CookingScanBridge.PHASE_RECIPE_SCAN_RESULT,
                """{"phase":"cooking_inventory_scan_result","items":{}}""",
            ),
        )
        assertNull(CookingScanBridge.latestInventoryScan.value)
        assertNull(CookingScanBridge.latestRecipeScan.value)
        assertNull(CookingScanBridge.latestExploreHints.value)
    }

    @Test
    fun `RecipeExploreLaunchConfig serializes all 4 modes with strict safety invariants`() {
        // hint 模式强制关闭 confirm_rare，one_dish=false
        val hintCfg = RecipeExploreLaunchConfig(
            mode = RecipeExploreUiMode.HINT,
            maxQuality = RecipeExploreQualityCap.GOLD,
            reserve = 2,
            maxRuns = 10,
            confirmRare = true,
            rescan = true,
        )
        val hintObj = AppJson.Lenient.parseToJsonElement(hintCfg.toActionParamJson()).jsonObject
        assertEquals("hint", hintObj["mode"]!!.jsonPrimitive.content)
        assertEquals("gold", hintObj["max_quality"]!!.jsonPrimitive.content)
        assertEquals(2, hintObj["reserve"]!!.jsonPrimitive.int)
        assertEquals(false, hintObj["confirm_rare"]!!.jsonPrimitive.boolean)
        assertEquals(false, hintObj["one_dish"]!!.jsonPrimitive.boolean)
        assertEquals(false, hintObj["rescan"]!!.jsonPrimitive.boolean)

        // current 模式强制 max_runs=1 & one_dish=true，且 Blue 品质下强制 confirm_rare=false
        val currentCfg = RecipeExploreLaunchConfig(
            mode = RecipeExploreUiMode.CURRENT,
            maxQuality = RecipeExploreQualityCap.BLUE,
            reserve = -5,
            maxRuns = 20,
            confirmRare = true,
        )
        val curObj = AppJson.Lenient.parseToJsonElement(currentCfg.toActionParamJson()).jsonObject
        assertEquals("current", curObj["mode"]!!.jsonPrimitive.content)
        assertEquals(0, curObj["reserve"]!!.jsonPrimitive.int)
        assertEquals(1, curObj["max_runs"]!!.jsonPrimitive.int)
        assertEquals(true, curObj["one_dish"]!!.jsonPrimitive.boolean)
        assertEquals(false, curObj["confirm_rare"]!!.jsonPrimitive.boolean)

        // catalog 模式 + Purple + confirmRare=true -> 允许 confirm_rare=true & rescan=true，并序列化 excluded_items 与 crab_guard_enabled
        val catalogCfg = RecipeExploreLaunchConfig(
            mode = RecipeExploreUiMode.CATALOG,
            maxQuality = RecipeExploreQualityCap.PURPLE,
            reserve = 3,
            maxRuns = 8,
            confirmRare = true,
            rescan = true,
            excludedItems = setOf(" 30161 ", "41001", "", "30161"),
            crabGuardEnabled = false,
        )
        val catObj = AppJson.Lenient.parseToJsonElement(catalogCfg.toActionParamJson()).jsonObject
        assertEquals("catalog", catObj["mode"]!!.jsonPrimitive.content)
        assertEquals("purple", catObj["max_quality"]!!.jsonPrimitive.content)
        assertEquals(3, catObj["reserve"]!!.jsonPrimitive.int)
        assertEquals(8, catObj["max_runs"]!!.jsonPrimitive.int)
        assertEquals(true, catObj["confirm_rare"]!!.jsonPrimitive.boolean)
        assertEquals(true, catObj["rescan"]!!.jsonPrimitive.boolean)
        assertEquals(false, catObj["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertEquals(
            listOf("30161", "41001"),
            catObj["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content },
        )
        // 默认值校验：crab_guard_enabled=true、excluded_items=[]
        assertEquals(true, hintObj["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertTrue(hintObj["excluded_items"]!!.jsonArray.isEmpty())
    }

    @Test
    fun `cross-account metric events are rejected without mutating state flows or stores`() {
        val dir = tempFolder.newFolder("acct_iso_guard")
        val backpackStore = CookingBackpackStore(dir)
        val collectionStore = RecipeCollectionStore(dir)
        assertTrue(backpackStore.replaceInventory(mapOf("30161" to listOf(9)), complete = true).isSuccess)
        assertTrue(collectionStore.setCookingLevel(5).isSuccess)

        var activeAccount = "acct_aaaaaaaaaaaaaaaa"
        CookingScanBridge.initialize(
            backpackStoreProvider = { backpackStore },
            collectionStoreProvider = { collectionStore },
            activeAccountKeyProvider = { activeAccount },
        )

        val wrongInv =
            """{"schema_version":1,"phase":"cooking_inventory_scan_result","account_key":"acct_bbbbbbbbbbbbbbbb","complete":true,"items":{"41002":[3]},"unresolved":[{"row":0,"col":0,"reason":"count_unreadable"}]}"""
        assertFalse(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_INVENTORY_SCAN_RESULT, wrongInv, nowMs = 1_000L))
        assertNull(CookingScanBridge.latestInventoryScan.value)
        assertTrue(CookingScanBridge.unresolvedSlots.value.isEmpty())
        assertEquals(listOf(9), backpackStore.state.value.ingredients["30161"])
        assertNull(backpackStore.state.value.ingredients["41002"])

        val wrongRecipe =
            """{"schema_version":1,"phase":"cooking_recipe_scan_result","account_key":"acct_bbbbbbbbbbbbbbbb","cooking_level":20,"unlocked":{"时鱼汤":4}}"""
        assertFalse(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_RECIPE_SCAN_RESULT, wrongRecipe, nowMs = 2_000L))
        assertNull(CookingScanBridge.latestRecipeScan.value)
        assertEquals(5, collectionStore.state.value.cookingLevel)
        assertFalse(collectionStore.state.value.isUnlocked("时鱼汤"))

        val wrongHint =
            """{"schema_version":1,"phase":"recipe_explore_hint","account_key":"acct_bbbbbbbbbbbbbbbb","mode":"hint","hints":[{"recipe_id":"和煦花果茶","recipe_name":"和煦花果茶"}]}"""
        assertFalse(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_RECIPE_EXPLORE_HINT, wrongHint, nowMs = 3_000L))
        assertNull(CookingScanBridge.latestExploreHints.value)

        // 切换为匹配账号后正常放行写入
        activeAccount = "acct_bbbbbbbbbbbbbbbb"
        assertTrue(CookingScanBridge.onEventJson(CookingScanBridge.PHASE_INVENTORY_SCAN_RESULT, wrongInv, nowMs = 4_000L))
        assertNotNull(CookingScanBridge.latestInventoryScan.value)
        assertEquals(listOf(3), backpackStore.state.value.ingredients["41002"])
    }
}
