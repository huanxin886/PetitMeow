package com.aliothmoon.maafw.telemetry

import org.junit.Assert.assertEquals
import org.junit.Test

class RouteTimingLogBoundaryTest {
    @Test
    fun ordinaryAttachmentsExcludeRawPhaseSnapshotsAndStallFrameIdentity() {
        val plain = "INFO regular diagnostic"
        val kept = """@@PETIT:METRIC@@ {"phase":"wait_bite"}"""
        val lines = listOf(
            plain,
            """DEBUG agent: @@PETIT:METRIC@@ {"event":"route_phase_snapshot","counters":{"fishing_ms":200}}""",
            """@@PETIT:METRIC@@ {"event":"route_stall_begin","stall_frame_hash":"never-in-ordinary-telemetry"}""",
            kept,
            """@@PETIT:METRIC@@ {"event":"route_stall_end","stall_result":"recovered"}""",
        )
        val logs = DiagnosticLogs(
            entries = listOf(DiagnosticLog("agent", "tail", lines.joinToString("\r\n"), 128)),
            selectedRawBytes = 128, truncated = false, warnings = emptyList(),
        )
        assertEquals("$plain\n$kept", logs.scrubbed(emptyList()).entries.single().content)
    }
}
