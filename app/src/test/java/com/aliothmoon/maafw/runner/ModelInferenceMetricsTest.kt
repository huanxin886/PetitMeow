package com.aliothmoon.maafw.runner

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ModelInferenceMetricsTest {

    @Test
    fun parseAndAccumulateModelInferenceSummaryLines() {
        val line1 =
            """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"CoastalFishing","action":"PetitFishLoop","model":"fish/fish_det","calls":10,"errors":1,"cold_calls":1,"avg_ms":12.5,"p50_ms":11.0,"p95_ms":24.0,"min_ms":8.0,"max_ms":30.0,"total_ms":125.0}"""
        val line2 =
            """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"CoastalFishing","action":"PetitFishLoop","model":"fish/fish_det","calls":5,"errors":0,"cold_calls":0,"avg_ms":10.0,"p50_ms":10.0,"p95_ms":14.0,"min_ms":7.0,"max_ms":15.0,"total_ms":50.0}"""
        val line3 =
            """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"CoastalFishing","action":"PetitPatrol","model":"coastal/coastal_seg","calls":4,"errors":0,"cold_calls":1,"avg_ms":60.0,"p50_ms":58.0,"p95_ms":70.0,"min_ms":50.0,"max_ms":72.0,"total_ms":240.0}"""

        val acc = LiveRunMetricsAccumulator(clock = { 1000L })
        acc.beginRun("run-1")

        assertTrue(acc.onAgentStdoutLine(line1))
        assertTrue(acc.onAgentStdoutLine(line2))
        assertTrue(acc.onAgentStdoutLine(line3))

        val snap = acc.snapshot()
        assertTrue(snap.hasMetrics)
        assertTrue(snap.counters.isEmpty())
        assertEquals(2, snap.modelTimings.size)

        // Sorted by totalMs descending: coastal_seg (240ms) then fish_det (175ms)
        val first = snap.modelTimings[0]
        assertEquals("coastal/coastal_seg", first.model)
        assertEquals(4L, first.calls)
        assertEquals(240.0, first.totalMs, 1e-6)

        val second = snap.modelTimings[1]
        assertEquals("fish/fish_det", second.model)
        assertEquals(15L, second.calls)
        assertEquals(1L, second.errors)
        assertEquals(1L, second.coldCalls)
        assertEquals(175.0, second.totalMs, 1e-6)
        assertEquals(175.0 / 15.0, second.avgMs, 1e-6)
        assertEquals(7.0, second.minMs, 1e-6)
        assertEquals(30.0, second.maxMs, 1e-6)
        assertEquals(24.0, second.p95Ms, 1e-6)
        assertTrue(second.formatCompactLine().contains("fish/fish_det"))
    }

    @Test
    fun ignoreMalformedOrZeroCallModelMetrics() {
        val bad =
            """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"T","action":"A","model":"m","calls":0}"""
        val parsed = parsePetitMetricLine(bad)
        assertNotNull(parsed)
        assertNull(parsed!!.toModelTimingEntry())
    }
}
