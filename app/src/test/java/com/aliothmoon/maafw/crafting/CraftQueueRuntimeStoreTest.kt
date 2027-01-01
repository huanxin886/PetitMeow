package com.aliothmoon.maafw.crafting

import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.runner.BackpackSyncBus
import com.aliothmoon.maafw.runner.PETIT_METRIC_PREFIX
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import java.io.File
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
 * 家具自动制作队列运行时仓库与 [BackpackSyncBus] 单元测试（上游 PR #1609 / #1635）：
 * 覆盖 `NotedCraft` 跨重启幂等扣减、`atLeastCrafts` / `moveCraft` / `1..999` 钳制 / `100` 种上限、
 * `switchDir` 分账与 `.bak` 恢复，以及 `BackpackSyncBus` 合法/畸形/跨账号载荷护栏。
 */
class CraftQueueRuntimeStoreTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        BackpackSyncBus.resetForTest()
    }

    @Test
    fun `atLeastCrafts moveCraft setCraftCount clamp 1 to 999 and enforce 100 distinct kinds`() {
        val dir = tempFolder.newFolder("craft_ops")
        val store = CraftQueueRuntimeStore(dir, clock = { 1_000L })

        // atLeastCrafts：新项追加队尾、重复项取最大值、0 件不入队、超出 999 钳制
        assertTrue(store.atLeastCrafts("a", 2).isSuccess)
        assertTrue(store.atLeastCrafts("b", 5).isSuccess)
        assertTrue(store.atLeastCrafts("zero", 0).isSuccess)
        assertTrue(
            store.atLeastCrafts(
                listOf(
                    CraftQueueEntry("c", 1),
                    CraftQueueEntry("a", 3),
                    CraftQueueEntry("b", 1),
                    CraftQueueEntry("d", 5000),
                ),
            ).isSuccess,
        )
        assertEquals(
            listOf(
                CraftQueueEntry("a", 3),
                CraftQueueEntry("b", 5),
                CraftQueueEntry("c", 1),
                CraftQueueEntry("d", MAX_CRAFT_COUNT),
            ),
            store.state.value.entries,
        )

        // moveCraft：合法位移交换位置，越界或不存在保持原序
        assertTrue(store.moveCraft("b", -1).isSuccess)
        assertEquals(listOf("b", "a", "c", "d"), store.state.value.entries.map { it.id })
        assertTrue(store.moveCraft("b", -1).isSuccess)
        assertEquals(listOf("b", "a", "c", "d"), store.state.value.entries.map { it.id })
        assertTrue(store.moveCraft("missing", 1).isSuccess)
        assertEquals(listOf("b", "a", "c", "d"), store.state.value.entries.map { it.id })

        // setCraftCount：0 钳制为 1，超大值钳制为 999，不存在项不新增
        assertTrue(store.setCraftCount("a", 0).isSuccess)
        assertTrue(store.setCraftCount("c", 2000).isSuccess)
        assertTrue(store.setCraftCount("ghost", 10).isSuccess)
        assertEquals(1, store.state.value.entries.first { it.id == "a" }.count)
        assertEquals(MAX_CRAFT_COUNT, store.state.value.entries.first { it.id == "c" }.count)
        assertFalse(store.state.value.entries.any { it.id == "ghost" })

        // removeCraft & clear
        assertTrue(store.removeCraft("d").isSuccess)
        assertEquals(listOf("b", "a", "c"), store.state.value.entries.map { it.id })
        assertTrue(store.clear().isSuccess)
        assertTrue(store.state.value.entries.isEmpty())

        // 满 100 种上限：120 种批量导入仅保留前 100 种；满队列后新品种拒绝，已有品种仍可提升件数
        val batch120 = (1..120).map { CraftQueueEntry("item_$it", 1) }
        assertTrue(store.atLeastCrafts(batch120).isSuccess)
        assertEquals(MAX_CRAFT_KINDS, store.state.value.entries.size)

        assertTrue(
            store.atLeastCrafts(listOf(CraftQueueEntry("new_101", 3), CraftQueueEntry("item_7", 4))).isSuccess,
        )
        assertEquals(MAX_CRAFT_KINDS, store.state.value.entries.size)
        assertFalse(store.state.value.entries.any { it.id == "new_101" })
        assertEquals(4, store.state.value.entries.first { it.id == "item_7" }.count)
    }

    @Test
    fun `NotedCraft applyCraftReport deducts idempotently across reloads and restarts with zero double deduction`() {
        val dir = tempFolder.newFolder("craft_idempotent")
        val session = "a".repeat(32)
        val store1 = CraftQueueRuntimeStore(dir, clock = { 10_000L })

        assertTrue(
            store1.atLeastCrafts(
                listOf(CraftQueueEntry("1383", 5), CraftQueueEntry("2098", 2)),
            ).isSuccess,
        )
        assertTrue(store1.beginSession(session, "run-1").isSuccess)

        // 1. 首次进度报告：1383 做好 2 件 -> 队列剩余 3 件，unsettled.taken["1383"] = 2
        val progress1 = listOf(
            CraftReportLine(id = "1383", name = "灿烂月亮椅", count = 5, made = 2, state = CraftReportLine.STATE_WORKING),
            CraftReportLine(id = "2098", name = "灿烂星双人椅", count = 2, made = 0, state = CraftReportLine.STATE_WAITING),
        )
        assertTrue(store1.applyCraftReport(session, "run-1", progress1, finished = false).isSuccess)
        assertEquals(
            listOf(CraftQueueEntry("1383", 3), CraftQueueEntry("2098", 2)),
            store1.state.value.entries,
        )
        assertEquals(mapOf("1383" to 2), store1.state.value.unsettled?.taken)

        // 2. 模拟进程重启：重新实例化并重放相同报告 -> 差量为 0，绝不重复扣减
        val storeAfterRestart1 = CraftQueueRuntimeStore(dir, clock = { 11_000L })
        assertEquals(
            listOf(CraftQueueEntry("1383", 3), CraftQueueEntry("2098", 2)),
            storeAfterRestart1.state.value.entries,
        )
        assertTrue(storeAfterRestart1.applyCraftReport(session, "run-1", progress1, finished = false).isSuccess)
        assertEquals(
            listOf(CraftQueueEntry("1383", 3), CraftQueueEntry("2098", 2)),
            storeAfterRestart1.state.value.entries,
        )

        // 3. 终态报告：1383 累计 4 件（增量 2），2098 累计 2 件（增量 2，归零移出），会话迁入 settled
        val finalReport = listOf(
            CraftReportLine(id = "1383", name = "灿烂月亮椅", count = 5, made = 4, state = CraftReportLine.STATE_SHORT),
            CraftReportLine(id = "2098", name = "灿烂星双人椅", count = 2, made = 2, state = CraftReportLine.STATE_DONE),
        )
        assertTrue(storeAfterRestart1.applyCraftReport(session, "run-1", finalReport, finished = true).isSuccess)
        assertEquals(listOf(CraftQueueEntry("1383", 1)), storeAfterRestart1.state.value.entries)
        assertNull(storeAfterRestart1.state.value.unsettled)
        assertEquals(NotedCraft(session, "run-1", mapOf("1383" to 4, "2098" to 2)), storeAfterRestart1.state.value.settled)

        // 4. 再次重启并重复投递终态报告与过期低计数报告 -> 保持 1 件不动，零二次扣减
        val storeAfterRestart2 = CraftQueueRuntimeStore(dir, clock = { 12_000L })
        assertTrue(storeAfterRestart2.applyCraftReport(session, "run-1", finalReport, finished = true).isSuccess)
        assertTrue(storeAfterRestart2.applyCraftReport(session, "run-1", progress1, finished = false).isSuccess)
        assertEquals(listOf(CraftQueueEntry("1383", 1)), storeAfterRestart2.state.value.entries)
    }

    @Test
    fun `switchDir isolates accounts and recovers from backup on corruption`() {
        val acctA = tempFolder.newFolder("craft_acct_a")
        val acctB = tempFolder.newFolder("craft_acct_b")
        val store = CraftQueueRuntimeStore(acctA)

        assertTrue(store.atLeastCrafts("1383", 2).isSuccess)
        assertTrue(store.atLeastCrafts("2098", 3).isSuccess)

        val stateB = store.switchDir(acctB)
        assertTrue(stateB.entries.isEmpty())
        assertTrue(store.atLeastCrafts("145000", 1).isSuccess)

        val backA = store.switchDir(acctA)
        assertEquals(listOf(CraftQueueEntry("1383", 2), CraftQueueEntry("2098", 3)), backA.entries)

        val primary = File(acctA, CraftQueueRuntimeStore.CRAFT_QUEUE_RUNTIME_FILE_NAME)
        val backup = File(acctA, "${CraftQueueRuntimeStore.CRAFT_QUEUE_RUNTIME_FILE_NAME}.bak")
        assertTrue(backup.isFile)
        primary.writeText("{corrupt", Charsets.UTF_8)

        val recovered = CraftQueueRuntimeStore(acctA)
        assertFalse(recovered.isPersistBlocked)
        assertEquals(listOf(CraftQueueEntry("1383", 2)), recovered.state.value.entries)
    }

    @Test
    fun `BackpackSyncBus parses valid scan and craft payloads skips malformed entries and enforces account match`() {
        val dir = tempFolder.newFolder("sync_bus")
        val backpackStore = BackpackInventoryStore(dir, clock = { 20_000L })
        val craftStore = CraftQueueRuntimeStore(dir, clock = { 20_000L })
        assertTrue(craftStore.atLeastCrafts("1383", 4).isSuccess)

        var activeAccount: String? = "CN:500000001"
        BackpackSyncBus.initialize(
            backpackStoreProvider = { backpackStore },
            craftQueueStoreProvider = { craftStore },
            activeAccountKeyProvider = { activeAccount },
        )

        // 1. 合法多页签扫描同步（含 C++ 页签名 Clothes / Other、null 数量与夹杂畸形条目）
        val validScanJson = """
            {
              "phase": "backpack_scan_sync",
              "account_key": "CN:500000001",
              "sections": {
                "planting": { "items": { "30104": 15, "30128": null, "bad_neg": -3, "bad_str": "9" }, "unknown": 0, "whole": true },
                "Clothes": { "items": { "7": 1 }, "unknown": 1, "whole": false },
                "Other": { "items": [{ "id": 29013, "count": 2 }, { "id": 29013, "count": 3 }], "unknown": 0 },
                "unknown_tab": { "items": { "1": 1 }, "unknown": 0 }
              }
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onMetricJson(BackpackSyncBus.PHASE_BACKPACK_SCAN_SYNC, validScanJson))
        assertEquals(mapOf("30104" to 15, "30128" to null), backpackStore.state.value[BagSectionId.PLANTING]?.items)
        assertEquals(mapOf("7" to 1), backpackStore.state.value[BagSectionId.CLOTHING]?.items)
        assertEquals(1, backpackStore.state.value[BagSectionId.CLOTHING]?.unknown)
        assertEquals(mapOf("29013" to 5), backpackStore.state.value[BagSectionId.OTHERS]?.items)

        // 2. 账号不匹配 -> 静默拒收且不污染活跃账号库存
        val wrongAccountScan = """
            {
              "phase": "backpack_scan_sync",
              "account_key": "CN:500000002",
              "section": "planting",
              "items": { "30104": 999 },
              "unknown": 0,
              "whole": true
            }
        """.trimIndent()
        assertFalse(BackpackSyncBus.onBackpackScanSync(wrongAccountScan))
        assertEquals(15, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))

        // 3. 合法制作队列同步（兼容 queue 键、跳过畸形行、幂等重放）
        val craftSyncLine =
            """$PETIT_METRIC_PREFIX {"phase":"craft_queue_sync","account_key":"CN:500000001","session":"sess-01","run":"run-9","status":"running","queue":[{"id":"1383","name":"灿烂月亮椅","count":4,"made":2,"state":"working"},{"id":"bad","made":-1,"state":"working"},{"id":"999","made":1,"state":"dancing"}]}"""
        val parsedMetric = parsePetitMetricLine(craftSyncLine)
        assertNotNull(parsedMetric)
        BackpackSyncBus.onMetric(parsedMetric!!)
        assertEquals(listOf(CraftQueueEntry("1383", 2)), craftStore.state.value.entries)
        assertEquals("sess-01", craftStore.state.value.unsettled?.session)

        // 重复投递同一行 -> 幂等无变化
        BackpackSyncBus.onMetric(parsedMetric)
        assertEquals(listOf(CraftQueueEntry("1383", 2)), craftStore.state.value.entries)

        // 终态同步（账号切换导致不匹配时拒收，切回原账号后正常收尾）
        activeAccount = "CN:500000002"
        val finalCraftJson = """
            {
              "phase": "craft_queue_sync",
              "account_key": "CN:500000001",
              "session": "sess-01",
              "run": "run-9",
              "status": "succeeded",
              "lines": [{ "id": "1383", "count": 4, "made": 3, "state": "short", "lacking": { "陨星矿石": 10 } }]
            }
        """.trimIndent()
        assertFalse(BackpackSyncBus.onCraftQueueSync(finalCraftJson))
        assertEquals(2, craftStore.state.value.entries.first().count)

        activeAccount = "CN:500000001"
        assertTrue(BackpackSyncBus.onCraftQueueSync(finalCraftJson))
        assertEquals(listOf(CraftQueueEntry("1383", 1)), craftStore.state.value.entries)
        assertNull(craftStore.state.value.unsettled)
        assertEquals(mapOf("1383" to 3), craftStore.state.value.settled?.taken)

        // 4. 畸形 JSON、空载荷、未知 phase 均安全返回 false 不抛异常
        assertFalse(BackpackSyncBus.onMetricJson(BackpackSyncBus.PHASE_BACKPACK_SCAN_SYNC, "{not_valid_json"))
        assertFalse(BackpackSyncBus.onMetricJson(BackpackSyncBus.PHASE_CRAFT_QUEUE_SYNC, """{"session":"s1"}"""))
        assertFalse(BackpackSyncBus.onMetricJson("unrelated_phase", """{"sections":{}}"""))
    }

    @Test
    fun `BackpackSyncBus terminal finished true settles active craft session`() {
        val dir = tempFolder.newFolder("craft_terminal_finished")
        val craftStore = CraftQueueRuntimeStore(dir, clock = { 30_000L })
        assertTrue(craftStore.atLeastCrafts("1383", 5).isSuccess)

        BackpackSyncBus.initialize(
            backpackStoreProvider = { null },
            craftQueueStoreProvider = { craftStore },
            activeAccountKeyProvider = { "acct_0123456789abcdef" },
        )

        // 运行中指标：finished=false, status="running"，保持 unsettled
        val runningJson = """
            {
              "phase": "craft_queue_sync",
              "account_key": "acct_0123456789abcdef",
              "session": "sess-term-01",
              "finished": false,
              "status": "running",
              "queue": [{ "id": "1383", "name": "橡木椅子", "count": 5, "made": 2, "state": "working" }]
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onCraftQueueSync(runningJson))
        assertEquals(listOf(CraftQueueEntry("1383", 3)), craftStore.state.value.entries)
        assertEquals("sess-term-01", craftStore.state.value.unsettled?.session)
        assertNull(craftStore.state.value.settled)

        // 终态指标：finished=true（且不依赖 status 文本），立即收尾迁入 settled 并清空 unsettled
        val finishedJson = """
            {
              "phase": "craft_queue_sync",
              "account_key": "",
              "session": "sess-term-01",
              "finished": true,
              "queue": [{ "id": "1383", "name": "橡木椅子", "count": 5, "made": 5, "state": "done" }]
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onCraftQueueSync(finishedJson))
        assertTrue(craftStore.state.value.entries.isEmpty())
        assertNull(craftStore.state.value.unsettled)
        assertEquals(NotedCraft("sess-term-01", "", mapOf("1383" to 5)), craftStore.state.value.settled)
    }

    @Test
    fun `delayed report for older settled session neither double deducts nor clobbers active session`() {
        val dir = tempFolder.newFolder("craft_delayed_recent_settled")
        val store = CraftQueueRuntimeStore(dir, clock = { 40_000L })
        assertTrue(store.atLeastCrafts("1383", 12).isSuccess)

        // S1 收尾（扣 2 -> 剩 10）
        assertTrue(store.beginSession("S1", "run-1").isSuccess)
        assertTrue(
            store.applyCraftReport(
                session = "S1",
                run = "run-1",
                lines = listOf(CraftReportLine(id = "1383", count = 12, made = 2, state = CraftReportLine.STATE_SHORT)),
                finished = true,
            ).isSuccess,
        )
        assertEquals(listOf(CraftQueueEntry("1383", 10)), store.state.value.entries)
        assertNull(store.state.value.unsettled)
        assertEquals("S1", store.state.value.settled?.session)

        // S2 收尾（扣 3 -> 剩 7）
        assertTrue(store.beginSession("S2", "run-2").isSuccess)
        assertTrue(
            store.applyCraftReport(
                session = "S2",
                run = "run-2",
                lines = listOf(CraftReportLine(id = "1383", count = 10, made = 3, state = CraftReportLine.STATE_SHORT)),
                finished = true,
            ).isSuccess,
        )
        assertEquals(listOf(CraftQueueEntry("1383", 7)), store.state.value.entries)
        assertNull(store.state.value.unsettled)
        assertEquals("S2", store.state.value.settled?.session)

        // S3 活跃进行中（扣 1 -> 剩 6）
        assertTrue(store.beginSession("S3", "run-3").isSuccess)
        assertTrue(
            store.applyCraftReport(
                session = "S3",
                run = "run-3",
                lines = listOf(CraftReportLine(id = "1383", count = 7, made = 1, state = CraftReportLine.STATE_WORKING)),
                finished = false,
            ).isSuccess,
        )
        val expectedS3 = NotedCraft("S3", "run-3", mapOf("1383" to 1))
        assertEquals(listOf(CraftQueueEntry("1383", 6)), store.state.value.entries)
        assertEquals(expectedS3, store.state.value.unsettled)

        // 迟到的 S1 重复终态/进度报告：不得重复扣减 S1，且必须保持活跃会话 S3 完好无损
        assertTrue(
            store.applyCraftReport(
                session = "S1",
                run = "run-1",
                lines = listOf(CraftReportLine(id = "1383", count = 12, made = 2, state = CraftReportLine.STATE_SHORT)),
                finished = true,
            ).isSuccess,
        )
        assertTrue(
            store.applyCraftReport(
                session = "S1",
                run = "run-1",
                lines = listOf(CraftReportLine(id = "1383", count = 12, made = 2, state = CraftReportLine.STATE_WORKING)),
                finished = false,
            ).isSuccess,
        )
        assertEquals(listOf(CraftQueueEntry("1383", 6)), store.state.value.entries)
        assertEquals(expectedS3, store.state.value.unsettled)
        assertEquals("S2", store.state.value.settled?.session)

        // 迟到的 S1 携带尾部正增量（2 -> 3）：仅扣减 +1 差量（6 -> 5），同时仍保持 S3 不受影响
        assertTrue(
            store.applyCraftReport(
                session = "S1",
                run = "run-1",
                lines = listOf(CraftReportLine(id = "1383", count = 12, made = 3, state = CraftReportLine.STATE_SHORT)),
                finished = true,
            ).isSuccess,
        )
        assertEquals(listOf(CraftQueueEntry("1383", 5)), store.state.value.entries)
        assertEquals(expectedS3, store.state.value.unsettled)
        assertEquals(3, store.state.value.recentSettled.first { it.session == "S1" }.taken["1383"])

        // 未匹配会话的终态报告（finished=true）绝不得覆写或清空当前活跃的 S3
        assertTrue(
            store.applyCraftReport(
                session = "S0-unseen",
                run = "run-0",
                lines = emptyList(),
                finished = true,
            ).isSuccess,
        )
        assertEquals(expectedS3, store.state.value.unsettled)

        // 开启 S4 切离活跃的 S3：S3 必须自动归档到 recentSettled，后续 S3 迟到报告不会双扣也不会覆写 S4
        assertTrue(store.beginSession("S4", "run-4").isSuccess)
        assertEquals("S4", store.state.value.unsettled?.session)
        assertTrue(store.state.value.recentSettled.any { it.session == "S3" && it.taken["1383"] == 1 })

        val reloaded = CraftQueueRuntimeStore(dir, clock = { 41_000L })
        assertTrue(
            reloaded.applyCraftReport(
                session = "S3",
                run = "run-3",
                lines = listOf(CraftReportLine(id = "1383", count = 7, made = 1, state = CraftReportLine.STATE_WORKING)),
                finished = false,
            ).isSuccess,
        )
        assertEquals(listOf(CraftQueueEntry("1383", 5)), reloaded.state.value.entries)
        assertEquals("S4", reloaded.state.value.unsettled?.session)
    }
}
