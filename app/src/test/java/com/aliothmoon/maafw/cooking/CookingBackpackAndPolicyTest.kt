package com.aliothmoon.maafw.cooking

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * Wave 4B 自动做菜策略与账号维度背包持久化单元测试：
 * 覆盖 #1507 分账切换、#1492/#1516 增量盘点与烹后写回、#1494 多鱼逐星保留、#1446 食材组、#1601 螃蟹护栏、#1633 利润试算。
 */
class CookingBackpackAndPolicyTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun loadBundledDetails(): CookingDetailsCatalog {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            val candidate = File(dir, "app/src/main/assets/data/cooking_details.json")
            if (candidate.isFile) return CookingDetailsCatalog.fromFile(candidate)
            dir = dir.parentFile ?: return@repeat
        }
        error("Cannot locate cooking_details.json")
    }

    @Test
    fun `account-scoped backpack store isolates accounts across switchDir and persists atomically`() {
        val acctA = tempFolder.newFolder("acct_a")
        val acctB = tempFolder.newFolder("acct_b")
        var now = 1000L
        val store = CookingBackpackStore(acctA, clock = { now })

        // 账号 A 写入草鱼 1★/2★/3★ 库存、all_fish 保留、自定义食材组与关闭螃蟹护栏
        assertTrue(store.replaceInventory(mapOf("41002" to listOf(10, 4, 2)), complete = true).isSuccess)
        assertTrue(
            store.updateReserve(
                ALL_FISH_RESERVE_KEY,
                IngredientReserveRule(keep = mapOf(2 to 2, 3 to COOKING_KEEP_ALL)),
            ).isSuccess,
        )
        assertTrue(
            store.upsertIngredientGroup(
                IngredientGroup("u-cheap", "便宜鱼", listOf(IngredientGroupItem("41002", 2))),
            ).isSuccess,
        )
        assertTrue(store.setCrabGuardEnabled(false).isSuccess)

        // 切换至账号 B -> 独立空状态，互不串账
        now = 2000L
        val stateB = store.switchDir(acctB)
        assertTrue(stateB.ingredients.isEmpty())
        assertTrue(stateB.crabGuardEnabled)
        assertTrue(stateB.ingredientGroups.isEmpty())
        assertTrue(store.setIngredientCount("30161", NO_STAR_LEVEL, 8, starred = false).isSuccess)

        // 切回账号 A -> 完整恢复持久化数据
        val stateA = store.switchDir(acctA)
        assertEquals(listOf(10, 4, 2), stateA.ingredients["41002"])
        assertEquals(COOKING_KEEP_ALL, stateA.reserves[ALL_FISH_RESERVE_KEY]?.keepAt(3))
        assertEquals(1, stateA.ingredientGroups.size)
        assertFalse(stateA.crabGuardEnabled)

        // 结合多鱼保留策略计算可用库存：1★ 10 + 2★ (4-2=2) + 3★ (∞保留=0) = 12
        val details = loadBundledDetails()
        val usable = store.usableStockMap(details)
        assertEquals(12, usable["41002"])
        assertEquals(12, usable["草鱼"])
    }

    @Test
    fun `partial picker merge preserves unread levels and post-cook consume only deducts verified stock`() {
        val dir = tempFolder.newFolder("acct_partial")
        val store = CookingBackpackStore(dir)

        // 局部盘点仅读取 1★=5 与 2★=0，3★ 保持未盘点状态（区别于确认零库存）
        assertTrue(store.mergeInventoryLevels(mapOf("41002" to mapOf(1 to 5, 2 to 0))).isSuccess)
        val afterMerge = store.state.value
        assertEquals(listOf(5, 0, 0), afterMerge.ingredients["41002"])
        assertEquals(listOf(3), afterMerge.unreadLevels["41002"])

        // 烹后写回：1★ 扣 2（剩 3），未盘点的 3★ 跳过不扣，不存在的食材跳过
        val consumed = store.consumeIngredients(
            mapOf(
                "41002" to mapOf(1 to 2, 3 to 4),
                "99999" to mapOf(0 to 3),
            ),
        )
        assertTrue(consumed.isSuccess)
        assertEquals(mapOf("41002" to 2), consumed.getOrThrow())
        assertEquals(listOf(3, 0, 0), store.state.value.ingredients["41002"])

        // 超额消耗夹紧至 0 永不出现负库存
        val clamped = store.consumeIngredients(mapOf("41002" to mapOf(1 to 99)))
        assertTrue(clamped.isSuccess)
        assertEquals(mapOf("41002" to 3), clamped.getOrThrow())
        assertEquals(listOf(0, 0, 0), store.state.value.ingredients["41002"])
    }

    @Test
    fun `dual corruption blocks writes fail-closed until explicit clearAll`() {
        val dir = tempFolder.newFolder("acct_corrupt")
        val main = File(dir, CookingBackpackStore.BACKPACK_FILE_NAME)
        val bak = File(dir, "${CookingBackpackStore.BACKPACK_FILE_NAME}.bak")
        main.writeText("{corrupt", Charsets.UTF_8)
        bak.writeText("{also corrupt", Charsets.UTF_8)

        val store = CookingBackpackStore(dir)
        assertTrue(store.isPersistBlocked)
        assertNotNull(store.lastStorageError.value)
        assertTrue(store.setCrabGuardEnabled(false).isFailure)

        assertTrue(store.clearAll().isSuccess)
        assertFalse(store.isPersistBlocked)
        assertTrue(store.setCrabGuardEnabled(false).isSuccess)
    }

    @Test
    fun `ingredient groups expand deduplicate with tightest maxStars and followPrevious finds matching slot`() {
        val custom = listOf(
            IngredientGroup(
                id = "u-pool",
                name = "日常鱼池",
                items = listOf(IngredientGroupItem("41002", 2), IngredientGroupItem("41003", null)),
            ),
        )
        val presets = mapOf("freshwater_fish" to listOf("41002", "41006"))
        val expanded = CookingIngredientPolicy.expandSlotReferences(
            slotRefs = listOf("group:u-pool", "group:freshwater_fish", "41007"),
            customGroups = custom,
            presetTagMembers = presets,
        )
        assertEquals(listOf("41002", "41003", "41006", "41007"), expanded.map { it.id })
        assertEquals(2, expanded[0].maxStars)

        assertEquals(
            0,
            CookingIngredientPolicy.previousMatchingSlot(
                listOf(listOf("41002", "41003"), listOf("30161"), listOf("41003", "41002")),
                slotIndex = 2,
            ),
        )
        assertEquals(
            -1,
            CookingIngredientPolicy.previousMatchingSlot(
                listOf(listOf("41002"), listOf("30161")),
                slotIndex = 1,
            ),
        )
    }

    @Test
    fun `crab anti-burn guard and stunted crop exclusion match upstream #1601 and #1633`() {
        val details = loadBundledDetails()
        val crab = details.findItem("43065")!! // 梭子蟹
        val stuntedWheat = details.findItem("30214")!! // 瘦小小麦
        val normalWheat = details.findItem("30215")!! // 小麦
        val milk = details.findItem("2000052")!! // 奶 (buyPrice=10, sellPrice=2)

        assertTrue(crab.isCrab)
        assertTrue(stuntedWheat.isStuntedCrop)
        assertFalse(normalWheat.isStuntedCrop)
        assertEquals(10, milk.cookingCostForStar(1))
        assertEquals(2, milk.priceForStar(1))

        val genericSeafoodSlot = IngredientSlot(listOf("any_seafood"), "海鲜", isCategory = true)
        val explicitCrabSlot = IngredientSlot(listOf("crab"), "螃蟹", isCategory = true)

        assertFalse(CookingIngredientPolicy.isCandidateAllowedForSlot(crab, genericSeafoodSlot, CookingAppliance.POT, crabGuardEnabled = true))
        assertTrue(CookingIngredientPolicy.isCandidateAllowedForSlot(crab, genericSeafoodSlot, CookingAppliance.POT, crabGuardEnabled = false))
        assertTrue(CookingIngredientPolicy.isCandidateAllowedForSlot(crab, explicitCrabSlot, CookingAppliance.POT, crabGuardEnabled = true))
        assertFalse(CookingIngredientPolicy.isCandidateAllowedForSlot(crab, explicitCrabSlot, CookingAppliance.JUICER, crabGuardEnabled = false))

        // 材料价估算排除瘦小作物（使用普通小麦 12 而非瘦小小麦 6）
        val bread = CookingRecipe(
            id = "麦香面包",
            name = "麦香面包",
            category = CookingCategory.SIMPLE,
            appliance = CookingAppliance.OVEN,
            quality = CookingQuality.NORMAL,
            stamina = 40,
            ingredients = listOf(IngredientSlot(listOf("any_grain"), "谷物", isCategory = true)),
        )
        val metrics = CookingIngredientPolicy.computeRecipeValue(bread, listOf(listOf(stuntedWheat, normalWheat)))
        assertNotNull(metrics)
        assertEquals(12, metrics!!.cheapestCost)
        assertEquals(14, metrics.perfectSalePrice) // floor((12*12+5)/10) = 14
        assertEquals(2, metrics.cookingProfit)
        assertEquals(40.0 / 12.0, metrics.staminaPerCoin!!, 1e-6)
    }

    @Test
    fun `deferInitialLoad skips constructor disk read until ensureLoaded and preserves disk data on early write`() {
        val dir = tempFolder.newFolder("acct_deferred")
        val seed = CookingBackpackStore(dir)
        assertTrue(seed.replaceInventory(mapOf("41002" to listOf(7, 3, 1)), complete = true).isSuccess)

        val deferred = CookingBackpackStore(dir, deferInitialLoad = true)
        assertFalse(deferred.isLoaded)
        assertTrue(deferred.state.value.ingredients.isEmpty())

        val loaded = deferred.ensureLoaded()
        assertTrue(deferred.isLoaded)
        assertEquals(listOf(7, 3, 1), loaded.ingredients["41002"])

        // 异步首载未完成前触发写操作，必须先补读磁盘再应用修改，绝不将既有库存清空覆写
        val earlyWriter = CookingBackpackStore(dir, deferInitialLoad = true)
        assertFalse(earlyWriter.isLoaded)
        assertTrue(earlyWriter.setCrabGuardEnabled(false).isSuccess)
        assertTrue(earlyWriter.isLoaded)
        assertFalse(earlyWriter.state.value.crabGuardEnabled)
        assertEquals(listOf(7, 3, 1), earlyWriter.state.value.ingredients["41002"])
    }

    @Test
    fun `excludedItems persists deduplicated in order isolates accounts and loads legacy json without field`() {
        val acctA = tempFolder.newFolder("acct_ex_a")
        val acctB = tempFolder.newFolder("acct_ex_b")

        // 老版本 cooking_backpack.json（缺少 excludedItems 字段）反序列化兼容默认空列表
        val legacyFile = File(acctA, CookingBackpackStore.BACKPACK_FILE_NAME)
        legacyFile.writeText(
            """
            {
              "schemaVersion": 1,
              "ingredients": {"30161": [6]},
              "crabGuardEnabled": false,
              "updatedAtMs": 500
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )

        val store = CookingBackpackStore(acctA)
        assertTrue(store.state.value.excludedItems.isEmpty())
        assertEquals(listOf(6), store.state.value.ingredients["30161"])
        assertFalse(store.state.value.crabGuardEnabled)

        // 写入禁用物品：自动去空白、保序去重并落盘持久化
        assertTrue(
            store.setExcludedItems(listOf(" 30161 ", "", "41001", "30161", "  ", "43065")).isSuccess,
        )
        assertEquals(listOf("30161", "41001", "43065"), store.state.value.excludedItems)

        // 切账号隔离，再切回完整恢复
        assertTrue(store.switchDir(acctB).excludedItems.isEmpty())
        val reloadedA = store.switchDir(acctA)
        assertEquals(listOf("30161", "41001", "43065"), reloadedA.excludedItems)

        // 清空持久化正常生效
        assertTrue(store.setExcludedItems(emptyList()).isSuccess)
        assertTrue(CookingBackpackStore(acctA).state.value.excludedItems.isEmpty())
    }
}
