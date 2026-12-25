package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * L0-4 `ProcessLiveness` 零 fork 优先路径与 `StaleFrameGuard` 指数退避探活单测：
 * - 应用存活在可见进程表时零 `pidof` fork，且 9 种真值表组合与旧版两路判活 100% 等价；
 * - 静止界面探活按 1s -> 2s -> 4s -> 8s -> 15s 指数退避；遇进程死亡/新帧到达/切包立即复位 1s 保证快速置黑。
 */
class StaleFrameGuardLivenessTest {

    @Test
    fun `ProcessLiveness skips fork pidof whenever visible in process table and preserves full truth table`() {
        var pidofCalls = 0
        val aliveWhenInTable = ProcessLiveness.probe(
            packageName = "com.example.game",
            checkProcessTable = { true },
            checkPidof = {
                pidofCalls++
                ProcessLiveness.DEAD
            },
        )
        assertEquals(ProcessLiveness.ALIVE, aliveWhenInTable)
        assertEquals("进程表已见存活时必须零 fork pidof", 0, pidofCalls)

        // 校验全部 9 种 (table x pidof) 组合与原「pidof 优先再查 table」真值表完全一致
        fun legacyTruthTable(table: Boolean?, pidof: ProcessLiveness): ProcessLiveness {
            if (pidof == ProcessLiveness.ALIVE) return ProcessLiveness.ALIVE
            return when (table) {
                true -> ProcessLiveness.ALIVE
                false -> pidof
                null -> ProcessLiveness.UNKNOWN
            }
        }
        for (table in listOf(true, false, null)) {
            for (pidof in ProcessLiveness.entries) {
                val expected = legacyTruthTable(table, pidof)
                val actual = ProcessLiveness.probe(
                    packageName = "com.example.game",
                    checkProcessTable = { table },
                    checkPidof = { pidof },
                )
                assertEquals("table=$table pidof=$pidof", expected, actual)
            }
        }
    }

    @Test
    fun `LivenessProbeBackoff backs off exponentially on alive and resets on dead, new frame, or package switch`() {
        val backoff = LivenessProbeBackoff(initialIntervalMs = 1_000L, maxIntervalMs = 15_000L)
        val pkg = "com.example.game"

        // 首检立即可查；确认存活后退避到 2s
        assertTrue(backoff.shouldProbe(nowMs = 1_000L, packageName = pkg))
        backoff.recordResult(nowMs = 1_000L, packageName = pkg, alive = true)
        assertEquals(2_000L, backoff.currentIntervalMs())

        // 未满 2s 不触发探活
        assertFalse(backoff.shouldProbe(nowMs = 2_999L, packageName = pkg))
        assertTrue(backoff.shouldProbe(nowMs = 3_000L, packageName = pkg))
        backoff.recordResult(nowMs = 3_000L, packageName = pkg, alive = true)
        assertEquals(4_000L, backoff.currentIntervalMs())

        assertFalse(backoff.shouldProbe(nowMs = 6_999L, packageName = pkg))
        assertTrue(backoff.shouldProbe(nowMs = 7_000L, packageName = pkg))
        backoff.recordResult(nowMs = 7_000L, packageName = pkg, alive = true)
        assertEquals(8_000L, backoff.currentIntervalMs())

        assertTrue(backoff.shouldProbe(nowMs = 15_000L, packageName = pkg))
        backoff.recordResult(nowMs = 15_000L, packageName = pkg, alive = true)
        assertEquals(15_000L, backoff.currentIntervalMs())

        // 达到上限 15s 后保持封顶
        assertFalse(backoff.shouldProbe(nowMs = 29_999L, packageName = pkg))
        assertTrue(backoff.shouldProbe(nowMs = 30_000L, packageName = pkg))
        backoff.recordResult(nowMs = 30_000L, packageName = pkg, alive = true)
        assertEquals(15_000L, backoff.currentIntervalMs())

        // 探测到进程死亡：立即复位 1s 间隔以便第二拍快速确认置黑
        backoff.recordResult(nowMs = 45_000L, packageName = pkg, alive = false)
        assertEquals(1_000L, backoff.currentIntervalMs())
        assertFalse(backoff.shouldProbe(nowMs = 45_999L, packageName = pkg))
        assertTrue(backoff.shouldProbe(nowMs = 46_000L, packageName = pkg))

        // 退避后再遇新帧（reset）或切换目标包名，立即复位 1s 首检
        backoff.recordResult(nowMs = 46_000L, packageName = pkg, alive = true)
        backoff.recordResult(nowMs = 48_000L, packageName = pkg, alive = true)
        assertEquals(4_000L, backoff.currentIntervalMs())

        assertTrue(backoff.shouldProbe(nowMs = 48_100L, packageName = "com.example.other"))
        assertEquals(1_000L, backoff.currentIntervalMs())

        backoff.recordResult(nowMs = 48_100L, packageName = "com.example.other", alive = true)
        assertEquals(2_000L, backoff.currentIntervalMs())
        backoff.reset()
        assertEquals(1_000L, backoff.currentIntervalMs())
        assertTrue(backoff.shouldProbe(nowMs = 48_200L, packageName = "com.example.other"))
    }
}
