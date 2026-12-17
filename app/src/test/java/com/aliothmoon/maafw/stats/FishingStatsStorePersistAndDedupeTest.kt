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
}
