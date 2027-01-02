package com.aliothmoon.maafw.crafting

import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.HeldCount
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.runner.BackpackSyncBus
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
 * 自动制作按批配方核验扣料入库结算引擎单元测试（对齐上游 PR #1941 `backpack.rs` / `craft.rs` / `settlement.rs`）：
 * 覆盖幂等防重扣与跨重启后缀推进、迟到扫描 `COVERED`、并发手动改库 `REVIEW`、同名配方 swap-remove 一次性消费边界、
 * 3 星食材单星唯一性校验、未知基数下界 `minimum` 与 `BackpackSyncBus` 端到端接线。
 */
class CraftSettlementEngineTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        BackpackSyncBus.resetForTest()
    }

    private fun testCatalog(): CraftMaterialCatalog = CraftMaterialCatalog.fromJson(
        """
        {
          "materials": {
            "30104": "碎木",
            "30128": "石制",
            "30215": "小麦",
            "41006": "食蚊鱼"
          },
          "items": [
            {"id": 1101, "name": "手工图桌", "craft": {"30104": 5}},
            {"id": 1836, "name": "旷野木栅栏", "craft": {"30104": 3}},
            {"id": 1411, "name": "守耕稻草人", "craft": {"30104": 10, "30215": 5}},
            {"id": 1977, "name": "鱼形沙包", "craft": {"30104": 5, "30128": 5, "41006": 1}}
          ]
        }
        """.trimIndent(),
    )

    @Test
    fun `verifyBatchMaterials uses swap-remove one-time consumption and rejects mismatched or duplicated names`() {
        // 构造含两个不同 ID 但同名材料 "竹子" 的合成配方，验证 swap-remove 绝不重复消费同一条观测行
        val dupNameCatalog = CraftMaterialCatalog(
            itemsById = mapOf(
                "9001" to CraftableFurnitureItem(
                    id = "9001",
                    name = "双竹屏风",
                    craft = linkedMapOf("30109" to 5, "30999" to 5),
                ),
            ),
            rawMaterialNames = mapOf("30109" to "竹子", "30999" to "竹子"),
            priceSpecsById = emptyMap(),
        )

        // 仅含一条 "竹子" + 一条无关材料 -> 第一槽消费 "竹子" 并 swap-remove 后，第二槽匹配失败必须返回 null
        val singleDuplicateBatch = CraftBatchReport(
            id = "9001",
            made = 2,
            startUs = 100L,
            endUs = 101L,
            materials = listOf(
                CraftMaterialReading("竹子", 5, 20),
                CraftMaterialReading("碎木", 5, 99),
            ),
        )
        assertNull(CraftSettlementEngine.verifyBatchMaterials(singleDuplicateBatch, dupNameCatalog, "双竹屏风"))

        // 含两条独立 "竹子" 读数 -> 两条各自一次性消费且保留各自 held
        val twoDistinctReadings = CraftBatchReport(
            id = "9001",
            made = 2,
            startUs = 100L,
            endUs = 101L,
            materials = listOf(
                CraftMaterialReading("竹子", 5, 20),
                CraftMaterialReading("竹子", 5, 12),
            ),
        )
        val debits = CraftSettlementEngine.verifyBatchMaterials(twoDistinctReadings, dupNameCatalog, "双竹屏风")
        assertNotNull(debits)
        assertEquals(
            listOf(
                CraftBatchDebit("30109", 10, 20),
                CraftBatchDebit("30999", 10, 12),
            ),
            debits,
        )

        // 配方单价 need 不一致或家具名称不符 -> 严格拒绝返回 null
        val catalog = testCatalog()
        val wrongNeed = CraftBatchReport("1101", 1, 100L, 101L, listOf(CraftMaterialReading("碎木", 4, 888)))
        assertNull(CraftSettlementEngine.verifyBatchMaterials(wrongNeed, catalog, "手工图桌"))
        val wrongPieceName = CraftBatchReport("1101", 1, 100L, 101L, listOf(CraftMaterialReading("碎木", 5, 50)))
        assertNull(CraftSettlementEngine.verifyBatchMaterials(wrongPieceName, catalog, "别的家具"))
    }

    @Test
    fun `settleReport is idempotent across reloads replays only new suffix and rejects outdated session`() {
        val dir = tempFolder.newFolder("craft_idempotent_settle")
        val store = BackpackInventoryStore(dir, clock = { 1_000L })
        val catalog = testCatalog()

        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 30, nowMs = 1_000L, nowUs = 100L).isSuccess)
        assertTrue(store.editSingleItem(BagSectionId.FURNITURE, "1101", 1, nowMs = 1_000L, nowUs = 100L).isSuccess)

        val b1 = CraftBatchReport("1101", 2, startUs = 110L, endUs = 111L, materials = listOf(CraftMaterialReading("碎木", 5)))
        val b2 = CraftBatchReport("1101", 2, startUs = 112L, endUs = 113L, materials = listOf(CraftMaterialReading("碎木", 5)))

        val line1 = listOf(CraftReportLine("1101", "手工图桌", count = 5, made = 2, state = CraftReportLine.STATE_DONE))
        val line2 = listOf(CraftReportLine("1101", "手工图桌", count = 5, made = 4, state = CraftReportLine.STATE_DONE))

        // 第 1 批结算：碎木 30 -> 20，手工图桌 1 -> 3
        val r1 = CraftSettlementEngine.settleReport("sess-1", line1, listOf(b1), catalog, store, nowMs = 1_100L)
        assertTrue(r1.isSuccess)
        assertFalse(r1.needsReview)
        assertEquals(1, r1.appliedBatches)
        assertEquals(20, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(3, store.state.value[BagSectionId.FURNITURE]?.items?.get("1101"))

        // 模拟进程重启重载后重放完全相同的报告 -> 零双扣零双入库
        val reloaded = BackpackInventoryStore(dir, clock = { 1_200L })
        val replay1 = CraftSettlementEngine.settleReport("sess-1", line1, listOf(b1), catalog, reloaded, nowMs = 1_200L)
        assertTrue(replay1.isSuccess)
        assertTrue(replay1.skippedAsReplay)
        assertEquals(0, replay1.appliedBatches)
        assertEquals(20, reloaded.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(3, reloaded.state.value[BagSectionId.FURNITURE]?.items?.get("1101"))

        // 累积报告追加第 2 批 -> 仅扣第 2 批后缀：碎木 20 -> 10，手工图桌 3 -> 5
        val r2 = CraftSettlementEngine.settleReport("sess-1", line2, listOf(b1, b2), catalog, reloaded, nowMs = 1_300L)
        assertTrue(r2.isSuccess)
        assertEquals(1, r2.appliedBatches)
        assertEquals(10, reloaded.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(5, reloaded.state.value[BagSectionId.FURNITURE]?.items?.get("1101"))
        assertEquals(2, reloaded.state.value.balances.applied[CraftSettlementEngine.SOURCE_CRAFT]?.batches)

        // 旧会话时间窗早于游标 endUs=113 -> 必须返回 OUTDATED 且不改动库存
        val staleBatch = CraftBatchReport("1101", 1, startUs = 105L, endUs = 106L, materials = listOf(CraftMaterialReading("碎木", 5)))
        val staleLine = listOf(CraftReportLine("1101", "手工图桌", count = 1, made = 1, state = CraftReportLine.STATE_DONE))
        val outdated = CraftSettlementEngine.settleReport("old-sess", staleLine, listOf(staleBatch), catalog, reloaded, nowMs = 1_400L)
        assertEquals(CraftSettlementError.OUTDATED, outdated.error)
        assertEquals(10, reloaded.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(5, reloaded.state.value[BagSectionId.FURNITURE]?.items?.get("1101"))
    }

    @Test
    fun `late scan Covered skips safely and concurrent manual edit Review preserves stock`() {
        val dir = tempFolder.newFolder("craft_covered_review")
        val store = BackpackInventoryStore(dir, clock = { 2_000L })
        val catalog = testCatalog()

        // 手动校准碎木 = 25（calibratedUs = 200）
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 25, nowMs = 2_000L, nowUs = 200L).isSuccess)
        assertTrue(
            store.applyScanResult(
                section = BagSectionId.FURNITURE,
                items = emptyMap(),
                unknown = 0,
                whole = true,
                nowMs = 2_000L,
                observedAtUs = 200L,
            ).isSuccess,
        )

        // 批次 1 在校准前 [50, 51]（Covered，跳过不扣），批次 2 在校准后 [210, 211]（Apply，扣 5 入 1）
        val batches = listOf(
            CraftBatchReport("1101", 1, 50L, 51L, listOf(CraftMaterialReading("碎木", 5))),
            CraftBatchReport("1101", 1, 210L, 211L, listOf(CraftMaterialReading("碎木", 5))),
        )
        val lines = listOf(CraftReportLine("1101", "手工图桌", count = 2, made = 2, state = CraftReportLine.STATE_DONE))
        val coveredOutcome = CraftSettlementEngine.settleReport("sess-cov", lines, batches, catalog, store, nowMs = 2_100L)
        assertTrue(coveredOutcome.isSuccess)
        assertFalse(coveredOutcome.needsReview)
        assertEquals(20, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(1, store.state.value[BagSectionId.FURNITURE]?.items?.get("1101"))

        // 并发手动改库在 t=300 将碎木改为 12，新批次区间 [295, 305] 与 300 重叠 -> REVIEW 且保留 12 不误扣
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 12, nowMs = 2_200L, nowUs = 300L).isSuccess)
        val overlapBatch = listOf(
            CraftBatchReport("1101", 1, 295L, 305L, listOf(CraftMaterialReading("碎木", 5))),
        )
        val overlapLine = listOf(CraftReportLine("1101", "手工图桌", count = 1, made = 1, state = CraftReportLine.STATE_DONE))
        val reviewOutcome = CraftSettlementEngine.settleReport("sess-ovl", overlapLine, overlapBatch, catalog, store, nowMs = 2_300L)
        assertTrue(reviewOutcome.isSuccess)
        assertTrue(reviewOutcome.needsReview)
        assertEquals(12, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
    }

    @Test
    fun `table pre-batch held reading replaces outdated bag while later gift delta preserves gift and undo`() {
        val dir = tempFolder.newFolder("craft_held_vs_gift")
        val store = BackpackInventoryStore(dir, clock = { 3_000L })
        val catalog = testCatalog()

        // 1. 工作台观测到碎木 669（旧背包只有 558）-> 采信工作台读数扣 3*2=6 得 663，calibratedUs=startUs
        assertTrue(store.editSingleItem(BagSectionId.PLANTING, "30104", 558, nowMs = 3_000L, nowUs = 100L).isSuccess)
        assertTrue(store.editSingleItem(BagSectionId.FURNITURE, "1836", 5, nowMs = 3_000L, nowUs = 100L).isSuccess)

        val fenceBatch = listOf(
            CraftBatchReport("1836", 2, 110L, 111L, listOf(CraftMaterialReading("碎木", 3, 669))),
        )
        val fenceLine = listOf(CraftReportLine("1836", "旷野木栅栏", count = 2, made = 2, state = CraftReportLine.STATE_DONE))
        val res1 = CraftSettlementEngine.settleReport("fence", fenceLine, fenceBatch, catalog, store, nowMs = 3_100L)
        assertTrue(res1.isSuccess)
        assertFalse(res1.needsReview)
        assertEquals(663, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(7, store.state.value[BagSectionId.FURNITURE]?.items?.get("1836"))
        assertEquals(110L, store.state.value.balances.calibratedFor("30104")[0])

        // 2. 在新批次 [120, 121] 发生后、报告到达前，用户先送礼 -1（adjustedUs = 130 > 121）
        // 报告里带旧表读数 held = 900 -> 因 adjustedUs > endUs，丢弃 held 改按当前余量 662 扣 5 = 657，保留可撤销赠礼
        assertTrue(store.applyItemDelta(BagSectionId.PLANTING, "30104", -1, nowMs = 3_200L, nowUs = 130L).isSuccess)
        assertEquals(662, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))

        val delayedBatch = listOf(
            CraftBatchReport("1101", 1, 120L, 121L, listOf(CraftMaterialReading("碎木", 5, 900))),
        )
        val delayedLine = listOf(CraftReportLine("1101", "手工图桌", count = 1, made = 1, state = CraftReportLine.STATE_DONE))
        val res2 = CraftSettlementEngine.settleReport("after-gift", delayedLine, delayedBatch, catalog, store, nowMs = 3_300L)
        assertTrue(res2.isSuccess)
        assertFalse(res2.needsReview)
        assertEquals(657, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        // 撤回赠礼 +1 -> 658
        assertTrue(store.applyItemDelta(BagSectionId.PLANTING, "30104", +1, nowMs = 3_400L, nowUs = 140L).isSuccess)
        assertEquals(658, store.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
    }

    @Test
    fun `mixed recipe debits unambiguous single-star fish and skips multi-star ambiguity with review`() {
        val dir = tempFolder.newFolder("craft_mixed_stars")
        val backpackStore = BackpackInventoryStore(dir, clock = { 4_000L })
        val cookingStore = CookingBackpackStore(dir, clock = { 4_000L })
        val catalog = testCatalog()

        assertTrue(backpackStore.editSingleItem(BagSectionId.PLANTING, "30104", 20, nowMs = 4_000L, nowUs = 100L).isSuccess)
        assertTrue(backpackStore.editSingleItem(BagSectionId.PLANTING, "30128", 15, nowMs = 4_000L, nowUs = 100L).isSuccess)
        // 食蚊鱼 41006 同时有 1★=1 和 2★=2 -> 工作台不报星级，无法确定扣哪星 -> 保留鱼库存并标记 needsReview
        assertTrue(cookingStore.replaceInventory(mapOf("41006" to listOf(1, 2, 0)), complete = true).isSuccess)

        val line = listOf(CraftReportLine("1977", "鱼形沙包", count = 1, made = 1, state = CraftReportLine.STATE_DONE))
        val mixedBatch = listOf(
            CraftBatchReport(
                id = "1977",
                made = 1,
                startUs = 200L,
                endUs = 201L,
                materials = listOf(
                    CraftMaterialReading("碎木", 5, 40),
                    CraftMaterialReading("碎石", 5, null),
                    CraftMaterialReading("食蚊鱼", 1, 3),
                ),
            ),
        )
        val rMixed = CraftSettlementEngine.settleReport("mixed", line, mixedBatch, catalog, backpackStore, cookingStore, nowMs = 4_100L)
        assertTrue(rMixed.isSuccess)
        assertTrue(rMixed.needsReview)
        // 鱼库存保持 [1, 2, 0] 不误扣；碎木按表读数 40-5=35，碎石按余额 15-5=10
        assertEquals(listOf(1, 2, 0), cookingStore.state.value.ingredients["41006"])
        assertEquals(35, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(10, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30128"))

        // 改为仅 2★ 有 2 条，但表读数报 4（总数不符 -> 可能有别星级入包）-> 仍拒绝扣鱼并标 review
        assertTrue(cookingStore.replaceInventory(mapOf("41006" to listOf(0, 2, 0)), complete = true).isSuccess)
        val mismatchFish = listOf(
            CraftBatchReport(
                id = "1977",
                made = 1,
                startUs = 300L,
                endUs = 301L,
                materials = listOf(
                    CraftMaterialReading("碎木", 5, 35),
                    CraftMaterialReading("碎石", 5, null),
                    CraftMaterialReading("食蚊鱼", 1, 4),
                ),
            ),
        )
        val rMismatch = CraftSettlementEngine.settleReport("changed", line, mismatchFish, catalog, backpackStore, cookingStore, nowMs = 4_200L)
        assertTrue(rMismatch.needsReview)
        assertEquals(listOf(0, 2, 0), cookingStore.state.value.ingredients["41006"])

        // 仅 2★ 有 2 条且表读数严格为 2 -> 唯一星级无歧义，精准扣 2★ 剩 [0, 1, 0] 且 needsReview=false
        val exactFish = listOf(
            CraftBatchReport(
                id = "1977",
                made = 1,
                startUs = 400L,
                endUs = 401L,
                materials = listOf(
                    CraftMaterialReading("碎木", 5, 30),
                    CraftMaterialReading("碎石", 5, null),
                    CraftMaterialReading("食蚊鱼", 1, 2),
                ),
            ),
        )
        val rExact = CraftSettlementEngine.settleReport("known", line, exactFish, catalog, backpackStore, cookingStore, nowMs = 4_300L)
        assertTrue(rExact.isSuccess)
        assertFalse(rExact.needsReview)
        assertEquals(listOf(0, 1, 0), cookingStore.state.value.ingredients["41006"])
        assertEquals(25, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(HeldCount.ZERO, catalog.heldCount(backpackStore.bagShelves(), "30128"))
    }

    @Test
    fun `unknown furniture base stays lower-bound minimum and BackpackSyncBus settles batches end-to-end`() {
        val dir = tempFolder.newFolder("craft_bus_e2e")
        val backpackStore = BackpackInventoryStore(dir, clock = { 5_000L })
        val cookingStore = CookingBackpackStore(dir, clock = { 5_000L })
        val queueStore = CraftQueueRuntimeStore(dir, clock = { 5_000L })
        val catalog = testCatalog()

        assertTrue(queueStore.atLeastCrafts("1411", 2).isSuccess)
        BackpackSyncBus.initialize(
            backpackStoreProvider = { backpackStore },
            craftQueueStoreProvider = { queueStore },
            activeAccountKeyProvider = { "CN:500000001" },
            cookingStoreProvider = { cookingStore },
            materialCatalogProvider = { catalog },
        )

        // 家具页从未扫描，工作台连续做出 2 件守耕稻草人（消耗碎木+单星小麦），经 BackpackSyncBus 实时结算
        val payload = """
            {
              "phase": "craft_queue_sync",
              "account_key": "CN:500000001",
              "session": "straw-sess",
              "run": "run-1",
              "status": "succeeded",
              "finished": true,
              "queue": [
                { "id": "1411", "name": "守耕稻草人", "count": 2, "made": 2, "state": "done" }
              ],
              "batches": [
                {
                  "id": "1411", "made": 1, "start_us": 10, "end_us": 11,
                  "materials": [["小麦", 5, 15], ["碎木", 10, 100]]
                },
                {
                  "id": "1411", "made": 1, "start_us": 20, "end_us": 21,
                  "materials": [["碎木", 10, 83], ["小麦", 5, 5]]
                }
              ]
            }
        """.trimIndent()
        assertTrue(BackpackSyncBus.onCraftQueueSync(payload))

        // 制作队列清零、碎木=73、小麦=0、成品 1411 记为下界至少 2 件（HeldCount(2, UNBOUNDED)）
        assertTrue(queueStore.state.value.entries.isEmpty())
        assertFalse(queueStore.state.value.lastReviewMaterials)
        assertEquals(73, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(listOf(0), cookingStore.state.value.ingredients["30215"])
        assertEquals(20L, backpackStore.state.value.balances.calibratedFor("30215")[0])
        assertEquals(2, backpackStore.state.value[BagSectionId.FURNITURE]?.items?.get("1411"))
        assertTrue("1411" in backpackStore.state.value[BagSectionId.FURNITURE]!!.minimum)
        assertEquals(HeldCount.atLeast(2), catalog.heldCount(backpackStore.bagShelves(), "1411"))

        val outcome = BackpackSyncBus.lastCraftSettlement.value
        assertNotNull(outcome)
        assertTrue(outcome!!.isSuccess)
        assertFalse(outcome.needsReview)
        assertEquals(2, outcome.appliedBatches)

        // 重放同一总线消息 -> 幂等零双扣
        assertTrue(BackpackSyncBus.onCraftQueueSync(payload))
        assertEquals(73, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(2, backpackStore.state.value[BagSectionId.FURNITURE]?.items?.get("1411"))
        assertTrue(BackpackSyncBus.lastCraftSettlement.value!!.skippedAsReplay)

        // 后续手动核对家具数量后清除 minimum 下界标记，变为确定值 (7, 7)
        assertTrue(backpackStore.editSingleItem(BagSectionId.FURNITURE, "1411", 7, nowMs = 5_100L, nowUs = 30L).isSuccess)
        assertFalse("1411" in backpackStore.state.value[BagSectionId.FURNITURE]!!.minimum)
        assertEquals(HeldCount.exact(7), catalog.heldCount(backpackStore.bagShelves(), "1411"))
    }

    @Test
    fun `cookingStore persist failure writes review true back to persisted cursor so replays still warn`() {
        val backpackDir = tempFolder.newFolder("craft_cursor_backpack")
        val corruptCookingDir = tempFolder.newFolder("craft_cursor_corrupt_cooking")
        // 主备双损坏使 CookingBackpackStore 进入 fail-closed 写保护，模拟主背包已成功提交但料理仓库落盘失败
        File(corruptCookingDir, CookingBackpackStore.BACKPACK_FILE_NAME).writeText("{corrupt", Charsets.UTF_8)
        File(corruptCookingDir, "${CookingBackpackStore.BACKPACK_FILE_NAME}.bak").writeText("{corrupt_bak", Charsets.UTF_8)

        val backpackStore = BackpackInventoryStore(backpackDir, clock = { 6_000L })
        val blockedCookingStore = CookingBackpackStore(corruptCookingDir, clock = { 6_000L })
        assertTrue(blockedCookingStore.isPersistBlocked)

        val catalog = testCatalog()
        val lines = listOf(CraftReportLine("1411", "守耕稻草人", count = 1, made = 1, state = CraftReportLine.STATE_DONE))
        val batches = listOf(
            CraftBatchReport(
                id = "1411",
                made = 1,
                startUs = 500L,
                endUs = 501L,
                materials = listOf(
                    CraftMaterialReading("小麦", 5, 15),
                    CraftMaterialReading("碎木", 10, 100),
                ),
            ),
        )

        // 首次结算：主背包碎木与成品落盘，但 cookingStore 写盘失败 -> 必须回写游标 review=true
        val first = CraftSettlementEngine.settleReport(
            session = "sess-cook-fail",
            lines = lines,
            batches = batches,
            catalog = catalog,
            backpackStore = backpackStore,
            cookingStore = blockedCookingStore,
            nowMs = 6_100L,
        )
        assertTrue(first.isSuccess)
        assertTrue(first.needsReview)
        assertEquals(1, first.appliedBatches)
        assertEquals(90, backpackStore.state.value[BagSectionId.PLANTING]?.items?.get("30104"))
        assertEquals(true, backpackStore.state.value.balances.applied[CraftSettlementEngine.SOURCE_CRAFT]?.review)

        // 模拟进程重启重载主背包并重放同一报告：命中 skip >= batches.size 但游标持久化 review=true，仍持续告警
        val reloaded = BackpackInventoryStore(backpackDir, clock = { 6_200L })
        assertEquals(true, reloaded.state.value.balances.applied[CraftSettlementEngine.SOURCE_CRAFT]?.review)
        val replay = CraftSettlementEngine.settleReport(
            session = "sess-cook-fail",
            lines = lines,
            batches = batches,
            catalog = catalog,
            backpackStore = reloaded,
            cookingStore = blockedCookingStore,
            nowMs = 6_200L,
        )
        assertTrue(replay.isSuccess)
        assertTrue(replay.skippedAsReplay)
        assertEquals(0, replay.appliedBatches)
        assertTrue(replay.needsReview)
    }

    @Test
    fun `MaaFwApp wires lazy CraftMaterialCatalog and CookingBackpackStore into BackpackSyncBus`() {
        val candidates = listOf(
            File("src/main/java/com/aliothmoon/maafw/MaaFwApp.kt"),
            File("app/src/main/java/com/aliothmoon/maafw/MaaFwApp.kt"),
        )
        val appSource = candidates.firstOrNull(File::isFile)?.readText(Charsets.UTF_8)
            ?: error("Cannot locate MaaFwApp.kt")
        assertTrue(appSource.contains("fun getOrCreateCraftMaterialCatalog()"))
        assertTrue(appSource.contains("cookingStoreProvider = ::getOrCreateCookingBackpackStore"))
        assertTrue(appSource.contains("materialCatalogProvider = ::getOrCreateCraftMaterialCatalog"))
    }
}
