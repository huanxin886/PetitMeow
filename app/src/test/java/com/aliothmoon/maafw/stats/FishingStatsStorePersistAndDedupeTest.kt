package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class FishingStatsStorePersistAndDedupeTest {

    @Test
    fun duplicateCaptureIdInSameSessionIsIgnoredIdempotently() {
        val dir = Files.createTempDirectory("fishing-dedupe-test").toFile()
        try {
            val store = FishingStatsStore(
                storageDir = dir,
                clock = { 1_765_872_000_000L },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s1", "mode" to "pond"),
                ),
            )
            val catch1 = ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                extras = mapOf(
                    "session_id" to "s1",
                    "mode" to "pond",
                    "capture_id" to "cap-001",
                    "fish_name" to "锦鲤",
                    "is_radiant" to "true",
                ),
                counters = mapOf("catches" to 1.0, "casts" to 1.0, "radiant_catches" to 1.0),
            )
            // 相同 capture_id 重复投递 3 次（含 camelCase captureId 别名）
            store.onMetric(catch1)
            store.onMetric(catch1)
            store.onMetric(
                catch1.copy(
                    extras = mapOf(
                        "session_id" to "s1",
                        "mode" to "pond",
                        "captureId" to "cap-001",
                        "fish_name" to "锦鲤",
                        "is_radiant" to "true",
                    ),
                ),
            )
            // 不同 capture_id 正常累计
            store.onMetric(
                catch1.copy(
                    extras = catch1.extras + ("capture_id" to "cap-002"),
                    counters = mapOf("catches" to 2.0, "casts" to 2.0, "radiant_catches" to 2.0),
                ),
            )
            // 不同场次使用相同 capture_id 不应跨场次误判重复
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s2", "mode" to "pond"),
                ),
            )
            store.onMetric(
                catch1.copy(
                    extras = catch1.extras + ("session_id" to "s2"),
                ),
            )

            val snap = store.snapshot()
            val allSessions = snap.days.values.flatMap { it.sessions }
            val s1 = allSessions.first { it.sessionId == "s1" }
            val s2 = allSessions.first { it.sessionId == "s2" }
            assertEquals(2, s1.catches)
            assertEquals(2, s1.fishCounts["锦鲤"])
            assertEquals(2, s1.radiantFishCounts["锦鲤"])
            assertEquals(1, s2.catches)
            assertEquals(0, store.persistFailureCount)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun onMetricRecordsPersistFailureWhenLedgerCannotBeWritten() {
        val blockerFile = Files.createTempFile("fishing-persist-blocker", ".bin").toFile()
        try {
            // 将普通文件伪装成 storageDir，触发 writeAtomically 失败
            val store = FishingStatsStore(
                storageDir = File(blockerFile.absolutePath),
                clock = { 1_765_872_000_000L },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s_fail", "mode" to "fixed"),
                ),
            )
            assertTrue("Expected persistFailureCount >= 1", store.persistFailureCount >= 1)
        } finally {
            blockerFile.delete()
        }
    }

    @Test
    fun crossDayRolloverFailureRollsBackOldSliceAndAllowsRetry() {
        val parent = Files.createTempDirectory("fishing-rollover-rollback").toFile()
        val storageDir = File(parent, "stats")
        storageDir.mkdirs()
        try {
            // 2026-12-16 05:50 Asia/Shanghai（游戏日 2026-12-15）
            var nowMs = java.time.ZonedDateTime.of(2026, 12, 16, 5, 50, 0, 0, ZoneId.of("Asia/Shanghai"))
                .toInstant().toEpochMilli()
            val store = FishingStatsStore(
                storageDir = storageDir,
                clock = { nowMs },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s_roll", "mode" to "pond"),
                ),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf(
                        "session_id" to "s_roll",
                        "mode" to "pond",
                        "capture_id" to "cap-d1",
                        "fish_name" to "锦鲤",
                    ),
                    counters = mapOf("catches" to 1.0, "casts" to 1.0),
                ),
            )

            // 跨越 06:00 边界到 06:05，并制造落盘失败（用同名文件替换 storageDir）
            nowMs = java.time.ZonedDateTime.of(2026, 12, 16, 6, 5, 0, 0, ZoneId.of("Asia/Shanghai"))
                .toInstant().toEpochMilli()
            storageDir.deleteRecursively()
            storageDir.createNewFile()

            val day2Catch = ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                extras = mapOf(
                    "session_id" to "s_roll",
                    "mode" to "pond",
                    "capture_id" to "cap-d2",
                    "fish_name" to "草鱼",
                ),
                counters = mapOf("catches" to 2.0, "casts" to 2.0),
            )
            store.onMetric(day2Catch)

            // 落盘失败后必须完整回滚旧片并置 rolloverBlocked=true，且不锁死 cap-d2
            assertTrue("rolloverBlocked should be true after persist failure", store.isRolloverBlocked("s_roll"))
            assertTrue("persistFailureCount should increment", store.persistFailureCount >= 1)
            val snapAfterFail = store.snapshot()
            val sessionsAfterFail = snapAfterFail.days.values.flatMap { it.sessions }
            assertEquals("No new slice should be committed on rollover persist failure", 1, sessionsAfterFail.size)
            assertEquals(FishingSessionRecord.STATUS_RUNNING, sessionsAfterFail[0].status)
            assertEquals(false, sessionsAfterFail[0].rolloverSplit)
            assertEquals(1, sessionsAfterFail[0].catches)

            // 恢复目录后重投 cap-d2，应正常封口旧片并开启新片
            storageDir.delete()
            storageDir.mkdirs()
            store.onMetric(day2Catch)

            assertEquals(false, store.isRolloverBlocked("s_roll"))
            val snapAfterRetry = store.snapshot()
            val sessionsAfterRetry = snapAfterRetry.days.values.flatMap { it.sessions }
            assertEquals("Retry after storage recovery should complete rollover", 2, sessionsAfterRetry.size)
            val oldSlice = sessionsAfterRetry.first { it.sessionId == "s_roll" }
            val newSlice = sessionsAfterRetry.first { it.sessionId != "s_roll" }
            assertEquals(FishingSessionRecord.STATUS_COMPLETED, oldSlice.status)
            assertEquals(true, oldSlice.rolloverSplit)
            assertEquals(1, oldSlice.catches)
            assertEquals(1, newSlice.catches)
            assertEquals(1, newSlice.fishCounts["草鱼"])
        } finally {
            parent.deleteRecursively()
        }
    }

    @Test
    fun onMetricPersistFailureRollsBackMemoryAndRolloverStampsRevision() {
        val dir = Files.createTempDirectory("fishing-rollback-rev").toFile()
        try {
            var nowMs = java.time.ZonedDateTime.of(2026, 12, 16, 5, 50, 0, 0, ZoneId.of("Asia/Shanghai"))
                .toInstant().toEpochMilli()
            val store = FishingStatsStore(
                storageDir = dir,
                clock = { nowMs },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "s_rb", "mode" to "pond", "run_id" to "run-rb"),
                ),
            )
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf(
                        "session_id" to "s_rb",
                        "mode" to "pond",
                        "capture_id" to "cap-1",
                        "fish_name" to "锦鲤",
                        "run_id" to "run-rb",
                    ),
                    counters = mapOf("catches" to 1.0, "casts" to 1.0),
                ),
            )
            assertEquals(1, store.snapshot().totalCatches)

            // 替换 ledger.json 为目录触发写盘失败 -> 内存与 capture_id 去重表均应回滚
            val ledgerFile = File(dir, FishingStatsStore.LEDGER_FILE_NAME)
            assertTrue(ledgerFile.delete())
            assertTrue(ledgerFile.mkdir())
            val catch2 = ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                extras = mapOf(
                    "session_id" to "s_rb",
                    "mode" to "pond",
                    "capture_id" to "cap-2",
                    "fish_name" to "草鱼",
                    "run_id" to "run-rb",
                ),
                counters = mapOf("catches" to 2.0, "casts" to 2.0),
            )
            store.onMetric(catch2)
            assertEquals(1, store.snapshot().totalCatches)
            assertTrue(store.persistFailureCount >= 1)

            // 恢复后同 capture_id 重投应成功入账
            assertTrue(ledgerFile.delete())
            store.onMetric(catch2)
            assertEquals(2, store.snapshot().totalCatches)

            // 跨 06:00 切分：旧片封口携带递增 revision 与 runId，且磁盘重载后与内存完全一致
            nowMs = java.time.ZonedDateTime.of(2026, 12, 16, 6, 10, 0, 0, ZoneId.of("Asia/Shanghai"))
                .toInstant().toEpochMilli()
            store.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    extras = mapOf(
                        "session_id" to "s_rb",
                        "mode" to "pond",
                        "capture_id" to "cap-3",
                        "fish_name" to "鲫鱼",
                        "run_id" to "run-rb",
                    ),
                    counters = mapOf("catches" to 3.0, "casts" to 3.0),
                ),
            )
            val memOld = store.snapshot().allSessions.first { it.sessionId == "s_rb" }
            val reloaded = FishingStatsStore(storageDir = dir, clock = { nowMs }, zoneId = ZoneId.of("Asia/Shanghai"))
            val diskOld = reloaded.snapshot().allSessions.first { it.sessionId == "s_rb" }
            assertEquals(memOld.revision, diskOld.revision)
            assertTrue(diskOld.revision >= 4L)
            assertEquals("run-rb", diskOld.runId)
        } finally {
            dir.deleteRecursively()
        }
    }
}
