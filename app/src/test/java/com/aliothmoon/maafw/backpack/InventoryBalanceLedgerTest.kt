package com.aliothmoon.maafw.backpack

import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.runner.BackpackSyncBus
import java.io.File
import java.util.concurrent.Callable
import java.util.concurrent.Executors
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 每物品每星级微秒双时间戳账本单元测试（对齐上游 PR #1937 `balance.rs` / `test_cooking_calibration.py`）：
 * 覆盖单调微秒时钟并发唯一性、`decide()` 全分支（`APPLY` / `COVERED` / `REVIEW`）、`decideAddition()`、
 * 旧版 v1 存档无缝升级、迟到扫描防覆写并发改库，以及赠礼增量仅推进 `adjustedUs` 不移动 `calibratedUs`。
 */
class InventoryBalanceLedgerTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        BackpackSyncBus.resetForTest()
    }

    @Test
    fun `InventoryMicrosecondClock issues strictly increasing unique timestamps across concurrent threads`() {
        val pool = Executors.newFixedThreadPool(4)
        try {
            val tasks = List(4) {
                Callable {
                    val seq = List(1_000) { InventoryMicrosecondClock.nowUs() }
                    assertTrue(seq.zipWithNext().all { (a, b) -> a < b })
                    seq
                }
            }
            val all = pool.invokeAll(tasks).flatMap { it.get() }
            assertEquals(4_000, all.size)
            assertEquals(4_000, all.toSet().size)
        } finally {
            pool.shutdownNow()
        }

        // overUs / overUsIso：1 秒内的新鲜扫描取单调 now，历史遗留扫描保留其真实早期时间
        val before = InventoryMicrosecondClock.nowUs()
        assertTrue(InventoryMicrosecondClock.overUs(System.currentTimeMillis()) > before)
        assertTrue(InventoryMicrosecondClock.overUsIso("not-a-timestamp") > before)
        assertEquals(
            1_798_156_801_000_000L,
            InventoryMicrosecondClock.overUsIso("2026-12-25T00:00:01Z"),
        )
    }

    @Test
    fun `decide evaluates Apply Covered Review across calibration adjustment overlap and multi-star bounds`() {
        val cal = mapOf("41002" to listOf(200L, 0L, 0L))
        val adj = mapOf("41002" to listOf(350L, 0L, 0L))

        // 1. 严格晚于校准点 -> APPLY
        assertEquals(
            BalanceDecision.APPLY,
            InventoryBalanceLedger.decide(cal, null, "41002", 0..0, startUs = 201L, endUs = 210L),
        )
        // 未校准过的 2 星（mark = 0 < 100）-> APPLY
        assertEquals(
            BalanceDecision.APPLY,
            InventoryBalanceLedger.decide(cal, null, "41002", 1..1, startUs = 100L, endUs = 150L),
        )
        // cached=true 且 mark == endUs -> APPLY
        assertEquals(
            BalanceDecision.APPLY,
            InventoryBalanceLedger.decide(cal, null, "41002", 0..0, startUs = 150L, endUs = 200L, cached = true),
        )

        // 2. 严格早于校准点（迟到操作已被新校准覆盖）-> COVERED
        assertEquals(
            BalanceDecision.COVERED,
            InventoryBalanceLedger.decide(cal, null, "41002", 0..0, startUs = 100L, endUs = 150L),
        )

        // 3. 区间重叠 / 边界重合（cached=false） / 非法时间窗 / 未知星级横跨已校准与未校准星级 -> REVIEW
        for ((star, start, end) in listOf(
            Triple(0, 100L, 150L), // 3 星鱼未知星级：1★ 被 200 覆盖而 2★/3★ 为 0 -> REVIEW
            Triple(1, 200L, 210L), // mark == startUs -> REVIEW
            Triple(1, 150L, 200L), // mark == endUs (cached=false) -> REVIEW
            Triple(1, 180L, 220L), // 校准点落在区间内部 -> REVIEW
            Triple(1, 230L, 210L), // startUs > endUs 倒挂 -> REVIEW
            Triple(1, 0L, 100L),   // startUs == 0 非法 -> REVIEW
        )) {
            assertEquals(
                "Expected REVIEW for star=$star [$start, $end]",
                BalanceDecision.REVIEW,
                InventoryBalanceLedger.decideForStar(cal, null, "41002", star = star, totalLevels = 3, startUs = start, endUs = end),
            )
        }

        // 4. 较晚的 adjustedUs 拦截迟到读数（传 adjustedUs -> COVERED），但不拦截独立扣减（adjustedUs = null -> APPLY）
        assertEquals(
            BalanceDecision.COVERED,
            InventoryBalanceLedger.decide(cal, adj, "41002", 0..0, startUs = 300L, endUs = 320L),
        )
        assertEquals(
            BalanceDecision.APPLY,
            InventoryBalanceLedger.decide(cal, null, "41002", 0..0, startUs = 330L, endUs = 340L),
        )

        // 5. decideAddition 综合单物品 calibratedUs 与整页 wholeUs
        val balances = InventoryBalances(
            calibratedUs = mapOf("1101" to listOf(100L, 0L, 0L)),
            wholeUs = mapOf(BagSectionId.FURNITURE.key to 500L),
        )
        assertEquals(
            BalanceDecision.COVERED,
            InventoryBalanceLedger.decideAddition(balances, "1101", BagSectionId.FURNITURE, 200L, 210L),
        )
        assertEquals(
            BalanceDecision.REVIEW,
            InventoryBalanceLedger.decideAddition(balances, "1101", BagSectionId.FURNITURE, 490L, 510L),
        )
        assertEquals(
            BalanceDecision.APPLY,
            InventoryBalanceLedger.decideAddition(balances, "1101", BagSectionId.FURNITURE, 501L, 505L),
        )
    }

    @Test
    fun `legacy v1 JSON without balances upgrades seamlessly and preserves calibrated markers across deletion and deltas`() {
        val dir = tempFolder.newFolder("acct_legacy_upgrade")
        val legacyJson = """
            {
              "schemaVersion": 1,
              "sections": {
                "planting": {
                  "items": { "30104": 18 },
                  "unknown": 0,
                  "whole": true,
                  "source": "scan",
                  "updatedAtMs": 1000,
                  "carried": {},
                  "carriedAtMs": null,
                  "edited": {}
                }
              },
              "updatedAtMs": 1000
            }
        """.trimIndent()
        File(dir, BackpackInventoryStore.BACKPACK_INVENTORY_FILE_NAME).writeText(legacyJson, Charsets.UTF_8)

        var micro = 1_000L
        val store = BackpackInventoryStore(dir, clock = { 2_000L }, microClock = { ++micro })
        assertFalse(store.isPersistBlocked)
        assertEquals(18, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertTrue(store.state.value.balances.calibratedUs.isEmpty())

        // 手动改库推进 calibratedUs，且清零删除后校准时间戳依然保留在账本中
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 12, nowMs = 2_100L, nowUs = 2_000L).isSuccess)
        assertEquals(2_000L, store.state.value.balances.calibratedFor("30104")[0])

        // 赠礼增量仅推进 adjustedUs，绝不移动 calibratedUs
        assertTrue(store.applyItemDelta(BagSectionId.PLANTING, "30104", -1, nowMs = 2_200L, nowUs = 2_500L).isSuccess)
        assertEquals(11, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(2_000L, store.state.value.balances.calibratedFor("30104")[0])
        assertEquals(2_500L, store.state.value.balances.adjustedFor("30104")[0])

        // 迟到扫描（startedAtUs = 1500 < 2500）：不得覆写扫描期间已变更的 30104，但仍正常写入其他项 30128
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.PLANTING,
                items = mapOf("30104" to 99, "30128" to 40),
                unknown = 0,
                whole = true,
                nowMs = 2_300L,
                startedAtUs = 1_500L,
                observedAtUs = 2_600L,
            ).isSuccess,
        )
        assertEquals(11, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(40, store.state.value[BagSectionId.PLANTING]?.items?.get("30128"))
        assertEquals(2_600L, store.state.value.balances.calibratedFor("30128")[0])

        // 手动清零删除 30104 -> items 移除，但 calibratedUs 仍推进并在重载后留存
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 0, nowMs = 2_400L, nowUs = 3_000L).isSuccess)
        val reloaded = BackpackInventoryStore(dir)
        assertFalse("30104" in reloaded.state.value[BagSectionId.PLANTING]!!.items)
        assertEquals(3_000L, reloaded.state.value.balances.calibratedFor("30104")[0])
        val catalog = CraftMaterialCatalog.fromJson("""{"materials":{"30104":"碎木"},"items":[]}""")
        assertEquals(HeldCount.ZERO, catalog.heldCount(reloaded.bagShelves(), "30104"))
    }

    @Test
    fun `BackpackSyncBus propagates started_at_us and observed_at_us to protect concurrent edits`() {
        val dir = tempFolder.newFolder("acct_bus_scan_us")
        val store = BackpackInventoryStore(dir, clock = { 5_000L })
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 7, nowMs = 5_000L, nowUs = 500L).isSuccess)

        BackpackSyncBus.initialize(
            backpackStoreProvider = { store },
            activeAccountKeyProvider = { "CN:100000001" },
        )

        val lateScan = """
            {
              "phase": "backpack_scan_sync",
              "account_key": "CN:100000001",
              "section": "planting",
              "started_at_us": 400,
              "observed_at_us": 600,
              "unknown": 0,
              "whole": true,
              "items": { "30104": 50, "30128": 12 }
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onBackpackScanSync(lateScan))
        // 30104 在扫描启动后(500 >= 400)被手改过，不被迟到扫描覆写；30128 正常校准为 600
        assertEquals(7, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(12, store.state.value[BagSectionId.PLANTING]?.items?.get("30128"))
        assertEquals(600L, store.state.value.balances.calibratedFor("30128")[0])
    }
}
