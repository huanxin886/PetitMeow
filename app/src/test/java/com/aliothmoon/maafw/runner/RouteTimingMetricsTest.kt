package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.i18n.UiText
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class RouteTimingMetricsTest {
    private val prefix = "@@PETIT:METRIC@@ "

    @Test
    fun routeSnapshotsReplaceAndNeverJoinOrdinaryCounters() {
        val acc = LiveRunMetricsAccumulator(clock = { 100L })
        acc.beginRun("run-one")
        acc.onTaskStarted("FixedFishing")
        acc.onAgentStdoutLine(prefix + """{"counters":{"existing":12}}""")
        val first = prefix + """{"task":"PetitFixedFishing","event":"route_phase_snapshot","counters":{"fishing_ms":800,"fishing_count":1,"phone":123}}"""
        repeat(2) { assertTrue(acc.onAgentStdoutLine(first)) }
        assertEquals(mapOf("fishing_ms" to 800.0, "fishing_count" to 1.0), acc.snapshot().routeTimingCounters)
        assertEquals(mapOf("existing" to 12.0), acc.snapshot().counters)
        acc.onAgentStdoutLine(prefix + """{"event":"route_phase_snapshot","counters":{"reel_ms":700,"capture_ms":-1,"fishing_count":1.2,"anything":444}}""")
        assertEquals(mapOf("reel_ms" to 700.0), acc.snapshot().routeTimingCounters)
        assertEquals("FixedFishing", acc.snapshot().activeTaskName)
        acc.onTaskStarted("RiverFishing")
        assertTrue(acc.snapshot().routeTimingCounters.isEmpty())
        acc.beginRun("run-two")
        assertTrue(acc.snapshot().routeTimingCounters.isEmpty())
    }

    @Test
    fun stallEvidenceDoesNotLeakIntoOrdinaryMetrics() {
        val acc = LiveRunMetricsAccumulator()
        acc.beginRun("run")
        acc.onTaskStarted("CoastalFishing")
        acc.onAgentStdoutLine(
            prefix + """{"task":"PetitCoastalFishing","event":"route_stall_begin","stall_id":"234","stall_reason":"movement_no_progress","stall_frame_hash":"test-hash"}""",
        )
        assertTrue(acc.snapshot().counters.isEmpty())
        assertTrue(acc.snapshot().routeTimingCounters.isEmpty())
    }

    @Test
    fun composerShowsOneFinalSummaryAndStallStateButNotMachinePayload() {
        val composer = RunLogComposer(onMetric = null)
        val raw = prefix + """{"event":"route_phase_snapshot","route_final":false,"counters":{"navigation_ms":200,"navigation_count":1,"navigation_max_ms":200}}"""
        val ctx = RunLogContext()
        fun compose(s: String, id: Long) = composer.compose(RunnerEvent.AgentOutput(s, fromStderr = false), id, id, ctx)
        assertNull(compose(raw, 1L))
        val final = raw.replace("false", "true")
        val entry = compose(final, 2L)
        assertNotNull(entry)
        assertNull(compose(final, 3L))
        assertEquals(RunLogKind.Warning, compose(prefix + """{"event":"route_stall_begin","stall_id":"1"}""", 4L)?.kind)
        assertNotNull(compose(prefix + """{"event":"route_stall_end","stall_duration_ms":"800"}""", 5L))
        assertEquals(UiText.Empty, routeTimingSummary(emptyMap()))
    }
}
