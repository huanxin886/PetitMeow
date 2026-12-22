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

    @Test
    fun parseModelEpStatusIncludesLoadAndProbeTimings() {
        val statusLine =
            """@@PETIT:METRIC@@ {"event":"model_ep_status","model":"coastal_seg","requested_ep":"auto","actual_ep":"xnnpack","intra_threads":2,"filename":"coastal_seg.onnx","load_ms":142.35,"session_ms":98.1,"probe_ms":44.2,"reused":false}"""
        val acc = LiveRunMetricsAccumulator(clock = { 2000L })
        acc.beginRun("run-u7")
        assertTrue(acc.onAgentStdoutLine(statusLine))
        val snap = acc.snapshot()
        assertTrue("model_ep_status numeric fields must not pollute business counters", snap.counters.isEmpty())
        assertEquals(1, snap.modelEpNotes.size)
        val note = snap.modelEpNotes.single()
        assertTrue(note.contains("model=coastal_seg"))
        assertTrue(note.contains("actual_ep=xnnpack"))
        assertTrue(note.contains("load_ms=142.4"))
        assertTrue(note.contains("session_ms=98.1"))
        assertTrue(note.contains("probe_ms=44.2"))
    }

    @Test
    fun repeatedModelReloadsOverwriteInPlaceAndNeverEvictFallbackAlerts() {
        val acc = LiveRunMetricsAccumulator(clock = { 3000L })
        acc.beginRun("run-u7-dedup")
        val fallbackLine =
            """@@PETIT:METRIC@@ {"event":"model_ep_fallback","error_code":"MODEL_EP_FALLBACK","model":"fish_det","requested_ep":"nnapi","actual_ep":"xnnpack","reason":"slower_than_xnnpack"}"""
        assertTrue(acc.onAgentStdoutLine(fallbackLine))
        // 同模型连续 40 次冷重载带不同 load_ms，不得刷满 32 槽也不得挤出早期降级告警。
        for (i in 1..40) {
            val loadMs = 50.0 + i * 0.7
            val line =
                """@@PETIT:METRIC@@ {"event":"model_ep_status","model":"coastal_seg","requested_ep":"auto","actual_ep":"xnnpack","intra_threads":2,"filename":"coastal_seg.onnx","load_ms":$loadMs,"session_ms":40.0,"reused":false,"nnapi_probe_hit_cache":true}"""
            assertTrue(acc.onAgentStdoutLine(line))
        }
        val notes = acc.snapshot().modelEpNotes
        assertEquals(2, notes.size)
        assertTrue(notes[0].startsWith("MODEL_EP_FALLBACK"))
        assertTrue(notes[1].contains("model=coastal_seg"))
        assertTrue(notes[1].contains("load_ms=78.0"))
        assertTrue(notes[1].contains("probe_cache=true"))
    }
}
