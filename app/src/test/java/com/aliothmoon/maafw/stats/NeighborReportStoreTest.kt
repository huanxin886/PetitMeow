package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryStore
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class NeighborReportStoreTest {

    @After
    fun tearDown() {
        NeighborReportBus.resetForTest()
    }

    @Test
    fun dailyReportEventIngestsMergesAndPersistsAcrossReload() {
        val dir = Files.createTempDirectory("neighbor_rpt_store").toFile()
        try {
            val fixedMs = 1_775_980_800_000L
            val store = NeighborReportStore(
                storageDir = dir,
                clock = { fixedMs },
                zoneId = ZoneId.of("UTC"),
            )

            val rawJson = """
                {
                  "phase": "neighbor_daily_report",
                  "day_key": "2026-04-12",
                  "rows": [
                    {
                      "neighbor_id": "rebella",
                      "neighbor_name": "Rebella",
                      "request": {"status": "accepted", "reason_code": "ok"},
                      "chat": {"status": "done", "reason_code": "ok"},
                      "gift": {"status": "done", "item_name": "Goldstone"},
                      "special": {"status": "limit", "reason_code": "stones_exhausted", "stone_count": 3},
                      "companion": {"status": "done"}
                    },
                    {
                      "neighbor_id": "yunguo",
                      "neighbor_name": "Yunguo",
                      "request": {"status": "skipped"},
                      "chat": {"status": "done"},
                      "gift": {"status": "pending"},
                      "special": {"status": "unavailable"},
                      "companion": {"status": "pending"}
                    }
                  ]
                }
            """.trimIndent()

            val ok = store.onMetric(
                ParsedMetricPayload(phase = PHASE_NEIGHBOR_DAILY_REPORT, rawJson = rawJson),
            )
            assertTrue(ok)

            // 二次局部上报（仅更新 yunguo 送礼），不应抹空已有 chat=done 或 request=no_refresh
            val patchJson = """
                {
                  "phase": "neighbor_daily_report",
                  "day_key": "2026-04-12",
                  "rows": [
                    {
                      "neighbor_id": "yunguo",
                      "chat": {"status": "pending"},
                      "gift": {"status": "done", "item_name": "Apple"}
                    }
                  ]
                }
            """.trimIndent()
            assertTrue(
                store.onMetric(ParsedMetricPayload(phase = PHASE_NEIGHBOR_DAILY_REPORT, rawJson = patchJson)),
            )

            // 落盘后重载核对
            val reloaded = NeighborReportStore(storageDir = dir, clock = { fixedMs }, zoneId = ZoneId.of("UTC"))
            val rows = reloaded.snapshot().rowsForDay("2026-04-12")
            assertEquals(2, rows.size)

            val rebella = rows.first { it.neighborId == "rebella" }
            assertEquals(NeighborTaskStatus.ACCEPTED, rebella.request.taskStatus)
            assertEquals(NeighborTaskStatus.DONE, rebella.chat.taskStatus)
            assertEquals("Goldstone", rebella.gift.itemName)
            assertEquals(NeighborTaskStatus.LIMIT_REACHED, rebella.special.taskStatus)
            assertEquals(3, rebella.special.stoneCount)

            val yunguo = rows.first { it.neighborId == "yunguo" }
            assertEquals(NeighborTaskStatus.NOT_REFRESHED, yunguo.request.taskStatus)
            assertEquals(NeighborTaskStatus.DONE, yunguo.chat.taskStatus)
            assertEquals(NeighborTaskStatus.DONE, yunguo.gift.taskStatus)
            assertEquals("Apple", yunguo.gift.itemName)

            val counts = reloaded.snapshot().statusCountsForDay("2026-04-12")
            assertEquals(1, counts[NeighborTaskStatus.ACCEPTED])
            assertEquals(1, counts[NeighborTaskStatus.NOT_REFRESHED])
            assertEquals(1, counts[NeighborTaskStatus.LIMIT_REACHED])
            assertEquals(5, counts[NeighborTaskStatus.DONE])
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun manualCorrectionSupportsRevisionConflictAndRebellaStoneCount() {
        val dir = Files.createTempDirectory("neighbor_rpt_manual").toFile()
        try {
            val store = NeighborReportStore(storageDir = dir, clock = { 1000L }, zoneId = ZoneId.of("UTC"))
            val rev0 = store.snapshot().revision

            // 正常手工修正热贝尔开石 2 次
            val r1 = store.applyManualCorrection(
                dayKey = "2026-04-12",
                neighborId = "rebella",
                kind = NeighborTaskKind.SPECIAL,
                newStatus = NeighborTaskStatus.DONE,
                stoneCount = 2,
                expectedRevision = rev0,
            )
            assertEquals(ManualCorrectionResult.OK, r1)
            val cell1 = store.snapshot().rowsForDay("2026-04-12").single().special
            assertEquals(2, cell1.stoneCount)
            assertEquals(NeighborTaskStatus.DONE, cell1.taskStatus)
            assertTrue(cell1.manualOverride)

            // 过期 revision 触发乐观锁冲突
            val conflict = store.applyManualCorrection(
                dayKey = "2026-04-12",
                neighborId = "rebella",
                kind = NeighborTaskKind.SPECIAL,
                newStatus = NeighborTaskStatus.PENDING,
                stoneCount = 0,
                expectedRevision = rev0,
            )
            assertEquals(ManualCorrectionResult.CONFLICT, conflict)

            // 无能力友邻（云果）拒绝修正 special 单元格
            val invalid = store.applyManualCorrection(
                dayKey = "2026-04-12",
                neighborId = "yunguo",
                kind = NeighborTaskKind.SPECIAL,
                newStatus = NeighborTaskStatus.DONE,
                expectedRevision = store.snapshot().revision,
            )
            assertEquals(ManualCorrectionResult.INVALID_INPUT, invalid)

            // 使用最新 revision 重置为 0 次
            val reset = store.applyManualCorrection(
                dayKey = "2026-04-12",
                neighborId = "rebella",
                kind = NeighborTaskKind.SPECIAL,
                newStatus = NeighborTaskStatus.PENDING,
                stoneCount = 0,
                expectedRevision = store.snapshot().revision,
            )
            assertEquals(ManualCorrectionResult.OK, reset)
            assertEquals(NeighborTaskStatus.PENDING, store.snapshot().rowsForDay("2026-04-12").single().special.taskStatus)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun observedFeedbackCrudAndAccountDirectoryIsolation() {
        val root = Files.createTempDirectory("neighbor_rpt_accounts").toFile()
        try {
            val dirA = File(root, "acct_aaaaaaaaaaaaaaaa")
            val dirB = File(root, "acct_bbbbbbbbbbbbbbbb")

            NeighborReportBus.initialize(storageDir = dirA, clock = { 2000L })
            assertTrue(
                NeighborReportBus.addObservedFeedback(
                    dayKey = "2026-04-12",
                    neighborId = "medowlyn",
                    kind = NeighborFeedbackKind.OVERLAP_HIT,
                    itemName = "CloudCookie",
                    note = "Credited to white tag",
                ),
            )
            assertEquals(1, NeighborReportBus.state.value.feedbackForDay("2026-04-12").size)

            // 切到账号 B 后完全隔离
            NeighborReportBus.switchStorageDir(dirB)
            assertTrue(NeighborReportBus.state.value.feedbackForDay("2026-04-12").isEmpty())

            // 切回账号 A 完整恢复并可删除单条反馈
            NeighborReportBus.switchStorageDir(dirA)
            val fbList = NeighborReportBus.state.value.feedbackForDay("2026-04-12")
            assertEquals(1, fbList.size)
            assertTrue(NeighborReportBus.removeObservedFeedback(fbList.single().id))
            assertTrue(NeighborReportBus.state.value.feedbackForDay("2026-04-12").isEmpty())

            // 文件名绝不含明文 UID
            val files = dirA.listFiles().orEmpty().map { it.name }
            assertTrue(NeighborReportStore.FILE_NAME in files)
            assertFalse(files.any { it.contains("123456789") })
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun prefScanMetricEventSyncsPreferenceStoreAndDirectoryWithoutOverwritingUnknowns() {
        val root = Files.createTempDirectory("neighbor_pref_sync").toFile()
        try {
            val reportDir = File(root, "report")
            val prefDir = File(root, "prefs")
            val dirStoreDir = File(root, "dir")
            val prefStore = NeighborPreferenceStore(storageDir = prefDir, clock = { 5000L })
            val directoryStore = NeighborDirectoryStore(rootDir = dirStoreDir, clock = { 5000L })
            val acctKey = "acct_0123456789abcdef"

            // 预先手工记录一条未被本次扫描覆盖的条目，验证扫描同步不会误清空未上报键
            assertTrue(prefStore.setPreference(acctKey, "yunguo", GiftReaction.LIKE, "#existing_tag", true))

            // 初始化前先推入事件，验证 pendingBeforeInit 队列重放
            val scanJson = """
                {
                  "phase": "neighbor_pref_scan_result",
                  "neighbors_scanned": 2,
                  "neighbors_unclear": 0,
                  "complete_coverage": false,
                  "results": {
                    "yunguo": {
                      "love": {"30161": true, "30109": false},
                      "dislike": {"#black": true}
                    },
                    "mianduoli": {
                      "love": {"50000": true}
                    }
                  },
                  "settled": {
                    "yunguo": true,
                    "mianduoli": false
                  }
                }
            """.trimIndent()
            NeighborReportBus.onMetric(
                ParsedMetricPayload(phase = PHASE_NEIGHBOR_PREF_SCAN_RESULT, rawJson = scanJson),
            )

            NeighborReportBus.initialize(
                storageDir = reportDir,
                preferenceStoreProvider = { prefStore },
                directoryStoreProvider = { directoryStore },
                accountKeyProvider = { acctKey },
                clock = { 5000L },
            )

            assertEquals(true, prefStore.getPreference(acctKey, "yunguo", GiftReaction.LOVE, "30161"))
            assertEquals(false, prefStore.getPreference(acctKey, "yunguo", GiftReaction.LOVE, "30109"))
            assertEquals(true, prefStore.getPreference(acctKey, "yunguo", GiftReaction.DISLIKE, "#black"))
            assertEquals(true, prefStore.getPreference(acctKey, "yunguo", GiftReaction.LIKE, "#existing_tag"))
            // 别名 slug mianduoli 自动归一为图鉴规范 ID medowlyn
            assertEquals(true, prefStore.getPreference(acctKey, "medowlyn", GiftReaction.LOVE, "50000"))
            assertNull(prefStore.getPreference(acctKey, "mianduoli", GiftReaction.LOVE, "50000"))

            val dirState = directoryStore.load(acctKey)
            assertTrue(dirState.isSettled("yunguo"))
            assertFalse(dirState.isSettled("medowlyn"))

            val scanSummary = NeighborReportBus.state.value.lastPrefScan
            assertNotNull(scanSummary)
            assertEquals(2, scanSummary?.neighborsScanned)
            assertEquals(4, scanSummary?.entriesApplied)
            assertEquals(2, scanSummary?.settledApplied)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun mergeCellPreservesManualOverrideAgainstSubsequentDailyReportMetrics() {
        val dir = Files.createTempDirectory("neighbor_rpt_manual_protect").toFile()
        try {
            val store = NeighborReportStore(storageDir = dir, clock = { 3000L }, zoneId = ZoneId.of("UTC"))
            val rev0 = store.snapshot().revision

            // 1. 用户手工修正热贝尔 special=2 颗（manualOverride=true）并将 chat 重置为 pending（manualOverride=true）
            assertEquals(
                ManualCorrectionResult.OK,
                store.applyManualCorrection(
                    dayKey = "2026-04-12",
                    neighborId = "rebella",
                    kind = NeighborTaskKind.SPECIAL,
                    newStatus = NeighborTaskStatus.DONE,
                    stoneCount = 2,
                    expectedRevision = rev0,
                ),
            )
            assertEquals(
                ManualCorrectionResult.OK,
                store.applyManualCorrection(
                    dayKey = "2026-04-12",
                    neighborId = "rebella",
                    kind = NeighborTaskKind.CHAT,
                    newStatus = NeighborTaskStatus.PENDING,
                    expectedRevision = store.snapshot().revision,
                ),
            )

            // 2. 随后自动上报日报声称 special=limit(3) 与 chat=done、gift=done
            val incomingJson = """
                {
                  "phase": "neighbor_daily_report",
                  "day_key": "2026-04-12",
                  "rows": [
                    {
                      "neighbor_id": "rebella",
                      "neighbor_name": "Rebella",
                      "chat": {"status": "done", "reason_code": "ok"},
                      "gift": {"status": "done", "item_name": "Goldstone"},
                      "special": {"status": "limit", "reason_code": "stones_exhausted", "stone_count": 3}
                    }
                  ]
                }
            """.trimIndent()
            assertTrue(
                store.onMetric(ParsedMetricPayload(phase = PHASE_NEIGHBOR_DAILY_REPORT, rawJson = incomingJson)),
            )

            // 3. 手工修正的 special 与 chat 必须完整保留，未手工覆盖的 gift 正常合并
            val row = store.snapshot().rowsForDay("2026-04-12").single()
            assertTrue(row.special.manualOverride)
            assertEquals(NeighborTaskStatus.DONE, row.special.taskStatus)
            assertEquals(2, row.special.stoneCount)
            assertTrue(row.chat.manualOverride)
            assertEquals(NeighborTaskStatus.PENDING, row.chat.taskStatus)
            assertFalse(row.gift.manualOverride)
            assertEquals(NeighborTaskStatus.DONE, row.gift.taskStatus)
            assertEquals("Goldstone", row.gift.itemName)
        } finally {
            dir.deleteRecursively()
        }
    }
}
