package com.aliothmoon.maafw.overlay

import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LiveDebugPanelTest {

    @Test
    fun throttlerEnforces250MsRefreshFloor() {
        val throttler = LiveDebugThrottler(minIntervalMs = 250L)
        assertTrue(throttler.shouldEmit(1000L))
        assertFalse(throttler.shouldEmit(1100L))
        assertFalse(throttler.shouldEmit(1249L))
        assertTrue(throttler.shouldEmit(1250L))
        assertTrue(throttler.shouldEmit(1260L, force = true))
        throttler.reset()
        assertTrue(throttler.shouldEmit(1265L))
    }

    @Test
    fun accumulatorTracksPhaseElapsedAndRecentCastRingBuffer() {
        var now = 10_000L
        val acc = LiveRunMetricsAccumulator(clock = { now })
        acc.beginRun("run-1", startedAtMs = now)

        now = 11_000L
        acc.mergeMetric(ParsedMetricPayload(phase = "fishing_wait_bite", fps = 12.0, biteCc = 0.87))
        assertEquals(11_000L, acc.snapshot().phaseStartedAtMs)

        now = 15_500L
        acc.mergeMetric(
            ParsedMetricPayload(
                phase = "fish_catch",
                fps = 14.0,
                extras = mapOf("fish_name" to "锦鲤", "is_radiant" to "true"),
            ),
        )
        now = 17_000L
        acc.mergeMetric(
            ParsedMetricPayload(
                phase = "cast_result",
                counters = mapOf("escaped" to 1.0, "bite_timeouts" to 0.0, "reel_timeouts" to 0.0),
                extras = mapOf("cast_result" to "escaped"),
            ),
        )

        val ui = buildLiveDebugUiState(acc.snapshot(), nowMs = 20_500L, maxRecentCasts = 5)
        // cast_result 瞬时事件不应重置当前阶段名与阶段耗时起点
        assertEquals("fish_catch", ui.phase)
        assertEquals(5_000L, ui.phaseElapsedMs)
        assertEquals("5.0s", formatLiveDebugElapsed(ui.phaseElapsedMs))
        assertTrue(ui.hasFps)
        assertEquals(14.0, ui.fpsCurrent, 1e-6)
        assertEquals(2, ui.recentCasts.size)
        // 最新在前
        assertEquals("escaped", ui.recentCasts[0].outcome)
        assertEquals("catch", ui.recentCasts[1].outcome)
        assertEquals("锦鲤", ui.recentCasts[1].fishName)
        assertTrue(ui.recentCasts[1].isRadiant)
    }

    @Test
    fun fishCatchPreservesPriorCumulativeEscapeAndTimeoutDeltas() {
        var now = 1_000L
        val acc = LiveRunMetricsAccumulator(clock = { now })
        acc.beginRun("run-delta", startedAtMs = now)

        // 模拟未单独发 cast_result 时，fish_catch 一次带出前序 2 次脱钩 + 1 次等咬超时增量
        now = 5_000L
        acc.mergeMetric(
            ParsedMetricPayload(
                phase = "fish_catch",
                counters = mapOf("escaped" to 2.0, "bite_timeouts" to 1.0, "timeouts" to 1.0),
                extras = mapOf("fish_name" to "青鱼"),
            ),
        )
        val casts = acc.snapshot().recentCastResults
        assertEquals(listOf("escaped", "escaped", "bite_timeout", "catch"), casts.map { it.outcome })
        assertEquals("青鱼", casts.last().fishName)
    }

    @Test
    fun recentCastBufferCapsAtEightEntriesAndFormatsMinutes() {
        var now = 1_000L
        val acc = LiveRunMetricsAccumulator(clock = { now })
        acc.beginRun("run-2", startedAtMs = now)
        for (i in 1..12) {
            now += 1_000L
            acc.mergeMetric(
                ParsedMetricPayload(
                    phase = "fish_catch",
                    extras = mapOf("fish_name" to "鱼$i"),
                ),
            )
        }
        assertEquals(8, acc.snapshot().recentCastResults.size)
        assertEquals("鱼12", acc.snapshot().recentCastResults.last().fishName)
        assertEquals("2m 05s", formatLiveDebugElapsed(125_000L))
    }
}
