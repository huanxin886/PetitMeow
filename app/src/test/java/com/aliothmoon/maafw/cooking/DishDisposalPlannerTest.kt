package com.aliothmoon.maafw.cooking

import com.aliothmoon.maafw.runner.parsePetitMetricLine
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DishDisposalPlannerTest {

    @After
    fun tearDown() {
        DishDisposalScanBridge.resetForTest()
    }

    private fun sampleDishes(): List<ScannedDishSlot> = listOf(
        // 便宜体力菜：60 / 30 = 2.0 碎钱/体力
        ScannedDishSlot(name = "菌菇汤", unitPrice = 60, stamina = 30, count = 4, slotIndex = 0),
        // 同菜不同售价档：120 / 30 = 4.0 碎钱/体力
        ScannedDishSlot(name = "菌菇汤", unitPrice = 120, stamina = 30, count = 3, slotIndex = 1),
        // 高价普通菜：250 / 50 = 5.0 碎钱/体力
        ScannedDishSlot(name = "海鲜烩饭", unitPrice = 250, stamina = 50, count = 2, slotIndex = 2),
        // 增益料理：300 / 40 = 7.5 碎钱/体力（默认硬保护）
        ScannedDishSlot(name = "炒鲜蔬", unitPrice = 300, stamina = 40, count = 2, isBuff = true, slotIndex = 3),
        // 奇迹盛宴：500 / 80 = 6.25 碎钱/体力（默认硬保护）
        ScannedDishSlot(name = "奇迹盛宴丰年饭", unitPrice = 500, stamina = 80, count = 1, isMiracle = true, slotIndex = 4),
    )

    @Test
    fun `ratio mode sells high coins-per-stamina dishes while protecting buff and miracle`() {
        val cfg = DishDisposalConfig(
            mode = DishDisposalMode.RATIO,
            ratioThreshold = 3.5,
            protectBuff = true,
            protectMiracle = true,
        )
        val plan = DishDisposalPlanner.plan(sampleDishes(), cfg)

        // 应卖出：菌菇汤@120 (3份=360) + 海鲜烩饭@250 (2份=500) => 5份, 860金币
        // 应保留：菌菇汤@60 (4份=120体) + 炒鲜蔬(保护,2份=80体) + 奇迹盛宴(保护,1份=80体) => 280体
        assertEquals(5, plan.sellCount)
        assertEquals(860, plan.sellCoins)
        assertEquals(280, plan.keptStamina)
        assertEquals(3, plan.protectedDishCount)
        assertFalse(plan.staminaShortage)
        assertFalse(plan.hasManualOverrides)

        val soupGroup = plan.groups.first { it.name == "菌菇汤" }
        assertTrue(soupGroup.hasMultiplePrices)
        assertEquals(2, soupGroup.tiers.size)
        assertEquals(60, soupGroup.tiers[0].unitPrice)
        assertEquals(0, soupGroup.tiers[0].sellCount)
        assertEquals(120, soupGroup.tiers[1].unitPrice)
        assertEquals(3, soupGroup.tiers[1].sellCount)

        // 预选列表不含受保护菜
        assertTrue(plan.preselectItems.none { it.name == "炒鲜蔬" || it.name == "奇迹盛宴丰年饭" })
    }

    @Test
    fun `reserve mode keeps cheapest stamina dishes first and flags shortage when insufficient`() {
        // 受保护菜已提供 80 + 80 = 160 体力；目标保留 260 体力 => 还需 100 体力
        // 最便宜的未保护菜是 菌菇汤@60 (30体/份)：需要 ceil(100/30)=4 份正好凑 120 体力 -> 总保留 280 体力
        // 其余更高价档位（菌菇汤@120 3份 + 海鲜烩饭@250 2份）全部卖出
        val cfg = DishDisposalConfig(
            mode = DishDisposalMode.RESERVE,
            reserveStaminaTarget = 260,
            protectBuff = true,
            protectMiracle = true,
        )
        val plan = DishDisposalPlanner.plan(sampleDishes(), cfg)
        assertEquals(280, plan.keptStamina)
        assertEquals(5, plan.sellCount)
        assertEquals(860, plan.sellCoins)
        assertFalse(plan.staminaShortage)

        // 若目标保留体力超过全部库存总和（470 体力），应全部保留且标记 shortage
        val hugeCfg = cfg.copy(reserveStaminaTarget = 999)
        val shortPlan = DishDisposalPlanner.plan(sampleDishes(), hugeCfg)
        assertEquals(0, shortPlan.sellCount)
        assertEquals(0, shortPlan.sellCoins)
        assertEquals(shortPlan.totalStamina, shortPlan.keptStamina)
        assertTrue(shortPlan.staminaShortage)
    }

    @Test
    fun `manual overrides adjust per-price tier and cannot bypass buff or miracle protection`() {
        val soupCheapKey = DishDisposalPlanner.tierKey("菌菇汤", 60)
        val soupHighKey = DishDisposalPlanner.tierKey("菌菇汤", 120)
        val buffKey = DishDisposalPlanner.tierKey("炒鲜蔬", 300)
        val miracleKey = DishDisposalPlanner.tierKey("奇迹盛宴丰年饭", 500)

        val cfg = DishDisposalConfig(
            mode = DishDisposalMode.RATIO,
            ratioThreshold = 3.5,
            protectBuff = true,
            protectMiracle = true,
            manualOverrides = mapOf(
                soupCheapKey to 2,   // 手动从 0 调到 2
                soupHighKey to 99,   // 超出库存自动钳位到 3
                buffKey to 2,        // 增益菜硬保护：必须被强制忽略
                miracleKey to 1,     // 奇迹盛宴硬保护：必须被强制忽略
            ),
        )
        val plan = DishDisposalPlanner.plan(sampleDishes(), cfg)
        val soup = plan.groups.first { it.name == "菌菇汤" }
        assertEquals(2, soup.tiers[0].sellCount)
        assertTrue(soup.tiers[0].isManualOverride)
        assertEquals(3, soup.tiers[1].sellCount)
        assertTrue(soup.tiers[1].isManualOverride)

        val buffGroup = plan.groups.first { it.name == "炒鲜蔬" }
        assertTrue(buffGroup.isProtected)
        assertEquals(0, buffGroup.totalSell)

        val miracleGroup = plan.groups.first { it.name == "奇迹盛宴丰年饭" }
        assertTrue(miracleGroup.isProtected)
        assertEquals(0, miracleGroup.totalSell)

        // 关闭保护后，增益与奇迹菜才允许被售出
        val unlockedPlan = DishDisposalPlanner.plan(
            sampleDishes(),
            cfg.copy(protectBuff = false, protectMiracle = false),
        )
        assertEquals(2, unlockedPlan.groups.first { it.name == "炒鲜蔬" }.totalSell)
        assertEquals(1, unlockedPlan.groups.first { it.name == "奇迹盛宴丰年饭" }.totalSell)
    }

    @Test
    fun `recipe catalog backfills stamina and buff or miracle protection flags`() {
        val catalog = mapOf(
            "炒鲜蔬" to CookingRecipe(
                id = "炒鲜蔬",
                name = "炒鲜蔬",
                category = CookingCategory.SIMPLE,
                appliance = CookingAppliance.POT,
                quality = CookingQuality.NORMAL,
                stamina = 40,
                ingredients = emptyList(),
                buffFamily = "sow",
                buffLabel = "sow_1",
            ),
            "奇迹盛宴丰年饭" to CookingRecipe(
                id = "奇迹盛宴丰年饭",
                name = "奇迹盛宴丰年饭",
                category = CookingCategory.MIRACLE,
                appliance = CookingAppliance.POT,
                quality = CookingQuality.GOLD,
                stamina = 80,
                ingredients = emptyList(),
            ),
        )
        // 即使 C++ 扫描事件未填充 is_buff/is_miracle/stamina，本地目录也会保守补全并触发硬保护
        val raw = listOf(
            ScannedDishSlot(name = "炒鲜蔬", unitPrice = 300, stamina = 0, count = 2, isBuff = false, slotIndex = 0),
            ScannedDishSlot(name = "奇迹盛宴丰年饭", unitPrice = 500, stamina = 0, count = 1, isMiracle = false, slotIndex = 1),
        )
        val plan = DishDisposalPlanner.plan(
            dishes = raw,
            config = DishDisposalConfig(mode = DishDisposalMode.RATIO, ratioThreshold = 1.0),
            recipesByName = catalog,
        )
        assertEquals(0, plan.sellCount)
        assertEquals(160, plan.keptStamina)
        assertEquals(3, plan.protectedDishCount)
    }

    @Test
    fun `serializePreselectPlanJson always locks auto_confirm_sell false`() {
        val cfg = DishDisposalConfig(mode = DishDisposalMode.RATIO, ratioThreshold = 3.5)
        val plan = DishDisposalPlanner.plan(sampleDishes(), cfg)
        val jsonText = DishDisposalPlanner.serializePreselectPlanJson(plan, cfg, scanId = "scan_42")
        val root = AppJson.Lenient.parseToJsonElement(jsonText) as JsonObject
        assertEquals("preselect", (root["mode"] as JsonPrimitive).contentOrNull)
        assertEquals(false, (root["auto_confirm_sell"] as JsonPrimitive).booleanOrNull)
        assertEquals(true, (root["protect_buff"] as JsonPrimitive).booleanOrNull)
        assertEquals(true, (root["protect_miracle"] as JsonPrimitive).booleanOrNull)
        assertEquals("scan_42", (root["scan_id"] as JsonPrimitive).contentOrNull)
        val items = root["items"] as JsonArray
        assertEquals(2, items.size)
        val first = items[0] as JsonObject
        assertEquals("菌菇汤", (first["name"] as JsonPrimitive).contentOrNull)
        assertEquals(120, (first["unit_price"] as JsonPrimitive).intOrNull)
        assertEquals(3, (first["sell_count"] as JsonPrimitive).intOrNull)
    }

    @Test
    fun `scan bridge parses metric line and updates scan, progress, and preselect flows`() {
        val progressLine =
            """@@PETIT:METRIC@@ {"task":"PetitGlenSellDishes","phase":"glen_dish_scan_progress","scan_id":"s1","page":1,"slots_scanned":8,"dishes_found":6,"skipped_count":2}"""
        val progressPayload = parsePetitMetricLine(progressLine)
        assertNotNull(progressPayload)
        DishDisposalScanBridge.onMetric(progressPayload!!)
        assertEquals(8, DishDisposalScanBridge.scanProgress.value?.slotsScanned)
        assertEquals(6, DishDisposalScanBridge.scanProgress.value?.dishesFound)

        val resultLine =
            """@@PETIT:METRIC@@ {"task":"PetitGlenSellDishes","phase":"glen_dish_scan_result","schema_version":1,"scan_id":"s1","skipped_count":2,"truncated":false,"dishes":[{"name":"菌菇汤","unit_price":120,"stamina":30,"count":3,"is_buff":false,"is_miracle":false,"slot_index":0,"unit_prices":[120,120,120]},{"name":"炒鲜蔬","unit_price":300,"stamina":40,"count":1,"is_buff":true,"is_miracle":false,"slot_index":1}]}"""
        val resultPayload = parsePetitMetricLine(resultLine)
        assertNotNull(resultPayload)
        DishDisposalScanBridge.onMetric(resultPayload!!)

        val snapshot = DishDisposalScanBridge.latestScan.value
        assertNotNull(snapshot)
        assertEquals("s1", snapshot!!.scanId)
        assertEquals(2, snapshot.skippedCount)
        assertEquals(2, snapshot.dishes.size)
        assertEquals(listOf(120, 120, 120), snapshot.dishes[0].unitPrices)
        assertTrue(snapshot.dishes[1].isBuff)
        assertNull(DishDisposalScanBridge.scanProgress.value)

        val preselectLine =
            """@@PETIT:METRIC@@ {"task":"PetitGlenSellDishes","phase":"glen_dish_preselect_result","scan_id":"s1","selected_slots":1,"selected_portions":3,"estimated_coins":360,"skipped_protected":1,"skipped_mismatch":0,"skipped_mixed_price_manual":2,"sold_clicked":false}"""
        DishDisposalScanBridge.onMetric(parsePetitMetricLine(preselectLine)!!)
        val preselect = DishDisposalScanBridge.lastPreselectResult.value
        assertNotNull(preselect)
        assertEquals(3, preselect!!.selectedPortions)
        assertEquals(360, preselect.estimatedCoins)
        assertEquals(2, preselect.skippedMixedPriceManual)
        assertFalse(preselect.soldClicked)

        DishDisposalScanBridge.clear()
        assertNull(DishDisposalScanBridge.latestScan.value)
        assertNull(DishDisposalScanBridge.lastPreselectResult.value)
    }

    @Test
    fun `multi-slot same price folds UI tier but emits per-slot preselect items with exact slot prices`() {
        val dishes = listOf(
            ScannedDishSlot(
                name = "菌菇汤",
                unitPrice = 120,
                stamina = 30,
                count = 2,
                slotIndex = 0,
                unitPrices = listOf(120, 120),
                slotUnitPrices = listOf(120, 120),
            ),
            ScannedDishSlot(
                name = "菌菇汤",
                unitPrice = 120,
                stamina = 30,
                count = 3,
                slotIndex = 3,
                unitPrices = listOf(120, 120, 120),
                slotUnitPrices = listOf(120, 120, 120),
            ),
        )
        // 手动覆盖待售 4 份：UI 仍按 (菌菇汤, 120) 折为 1 档，但 C++ 下发拆为槽0(2份) + 槽3(2份，原格3份价格完整保留)
        val tierKey = DishDisposalPlanner.tierKey("菌菇汤", 120)
        val cfg = DishDisposalConfig(
            mode = DishDisposalMode.RATIO,
            ratioThreshold = 3.0,
            manualOverrides = mapOf(tierKey to 4),
        )
        val plan = DishDisposalPlanner.plan(dishes, cfg)

        assertEquals(1, plan.groups.size)
        assertEquals(1, plan.groups[0].tiers.size)
        assertEquals(5, plan.groups[0].tiers[0].ownedCount)
        assertEquals(4, plan.groups[0].tiers[0].sellCount)
        assertEquals(listOf(0, 3), plan.groups[0].tiers[0].slotIndices)

        assertEquals(2, plan.preselectItems.size)
        assertEquals(
            DishPreselectPlanItem(
                name = "菌菇汤",
                unitPrice = 120,
                sellCount = 2,
                slotIndex = 0,
                expectedUnitPrices = listOf(120, 120),
                mixedPrice = false,
            ),
            plan.preselectItems[0],
        )
        assertEquals(
            DishPreselectPlanItem(
                name = "菌菇汤",
                unitPrice = 120,
                sellCount = 2,
                slotIndex = 3,
                expectedUnitPrices = listOf(120, 120, 120),
                mixedPrice = false,
            ),
            plan.preselectItems[1],
        )
    }

    @Test
    fun `mixed-price slot preselects only safe prefix and skips slots blocked by kept front portion`() {
        // 槽1: [150, 150, 60]（高价在前，保留低价在后）-> RATIO 3.5 下卖 150 留 60，安全前缀 = 2
        // 槽4: [60, 150, 150]（保留低价在前，高价在后）-> 安全前缀 = 0，必须跳过不得误选 60
        // 槽7: [120, 150, 120]（两档均 >= 3.5）-> 全部混价安全档，合并预选 3 份
        val slot1Prices = listOf(150, 150, 60)
        val slot4Prices = listOf(60, 150, 150)
        val slot7Prices = listOf(120, 150, 120)
        val dishes = listOf(
            ScannedDishSlot("菌菇汤", 150, 30, 2, slotIndex = 1, unitPrices = listOf(150, 150), slotUnitPrices = slot1Prices, mixedPrice = true),
            ScannedDishSlot("菌菇汤", 60, 30, 1, slotIndex = 1, unitPrices = listOf(60), slotUnitPrices = slot1Prices, mixedPrice = true),
            ScannedDishSlot("菌菇汤", 60, 30, 1, slotIndex = 4, unitPrices = listOf(60), slotUnitPrices = slot4Prices, mixedPrice = true),
            ScannedDishSlot("菌菇汤", 150, 30, 2, slotIndex = 4, unitPrices = listOf(150, 150), slotUnitPrices = slot4Prices, mixedPrice = true),
            ScannedDishSlot("海鲜烩饭", 120, 30, 2, slotIndex = 7, unitPrices = listOf(120, 120), slotUnitPrices = slot7Prices, mixedPrice = true),
            ScannedDishSlot("海鲜烩饭", 150, 30, 1, slotIndex = 7, unitPrices = listOf(150), slotUnitPrices = slot7Prices, mixedPrice = true),
        )
        val cfg = DishDisposalConfig(mode = DishDisposalMode.RATIO, ratioThreshold = 3.5)
        val plan = DishDisposalPlanner.plan(dishes, cfg)

        assertEquals(listOf(4), plan.skippedMixedPriceSlotIndices)
        assertEquals(2, plan.preselectItems.size)
        assertEquals(
            DishPreselectPlanItem(
                name = "菌菇汤",
                unitPrice = 150,
                sellCount = 2,
                slotIndex = 1,
                expectedUnitPrices = slot1Prices,
                mixedPrice = true,
            ),
            plan.preselectItems[0],
        )
        assertEquals(
            DishPreselectPlanItem(
                name = "海鲜烩饭",
                unitPrice = 120,
                sellCount = 3,
                slotIndex = 7,
                expectedUnitPrices = slot7Prices,
                mixedPrice = true,
            ),
            plan.preselectItems[1],
        )

        val serialized = DishDisposalPlanner.serializePreselectPlanJson(plan, cfg, scanId = "s_mix")
        val root = AppJson.Lenient.parseToJsonElement(serialized) as JsonObject
        assertEquals(false, (root["auto_confirm_sell"] as JsonPrimitive).booleanOrNull)
        val items = root["items"] as JsonArray
        assertEquals(2, items.size)
        assertEquals(true, ((items[0] as JsonObject)["mixed_price"] as JsonPrimitive).booleanOrNull)
    }
}
