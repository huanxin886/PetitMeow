package com.aliothmoon.maafw.bridge

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NativeBridgeLibPreviewDebugTest {

    @After
    fun tearDown() {
        NativeBridgeLib.setPreviewDebugBridgeForTest(null)
    }

    @Test
    fun `default preview debug controls stay OFF safely when native library is unloaded`() {
        NativeBridgeLib.setPreviewDebugBridgeForTest(null)
        assertFalse(NativeBridgeLib.isPreviewTelemetryDebugEnabled())
        assertFalse(NativeBridgeLib.isPreviewPacingDebugEnabled())

        NativeBridgeLib.setPreviewTelemetryDebugEnabled(true)
        NativeBridgeLib.setPreviewPacingDebugEnabled(true)
        NativeBridgeLib.notifyPreviewTouchActive(true)
        NativeBridgeLib.setPreviewDisplayRefreshRateHz(120f)
        NativeBridgeLib.resetPreviewTelemetry()

        assertFalse(NativeBridgeLib.isPreviewTelemetryDebugEnabled())
        assertFalse(NativeBridgeLib.isPreviewPacingDebugEnabled())
        assertEquals("", NativeBridgeLib.exportPreviewTelemetrySummaryJson())
    }

    @Test
    fun `preview debug controls forward calls and track effective state`() {
        val events = mutableListOf<String>()
        NativeBridgeLib.setPreviewDebugBridgeForTest(
            object : NativeBridgeLib.PreviewDebugBridge {
                override fun setTelemetryEnabled(enabled: Boolean) {
                    events += "telemetry:$enabled"
                }

                override fun exportTelemetrySummaryJson(): String {
                    events += "export"
                    return """{"schemaVersion":1,"group":"A1"}"""
                }

                override fun resetTelemetry() {
                    events += "reset"
                }

                override fun setPacingEnabled(enabled: Boolean) {
                    events += "pacing:$enabled"
                }

                override fun notifyTouchActive(active: Boolean) {
                    events += "touch:$active"
                }

                override fun setDisplayRefreshRateHz(refreshHz: Float) {
                    events += "hz:$refreshHz"
                }
            },
        )

        NativeBridgeLib.setPreviewTelemetryDebugEnabled(true)
        assertTrue(NativeBridgeLib.isPreviewTelemetryDebugEnabled())
        assertEquals("""{"schemaVersion":1,"group":"A1"}""", NativeBridgeLib.exportPreviewTelemetrySummaryJson())
        NativeBridgeLib.resetPreviewTelemetry()

        NativeBridgeLib.setPreviewPacingDebugEnabled(true)
        assertTrue(NativeBridgeLib.isPreviewPacingDebugEnabled())
        NativeBridgeLib.notifyPreviewTouchActive(true)
        NativeBridgeLib.setPreviewDisplayRefreshRateHz(90f)
        NativeBridgeLib.setPreviewPacingDebugEnabled(false)
        NativeBridgeLib.setPreviewTelemetryDebugEnabled(false)

        assertFalse(NativeBridgeLib.isPreviewPacingDebugEnabled())
        assertFalse(NativeBridgeLib.isPreviewTelemetryDebugEnabled())
        assertEquals(
            listOf(
                "telemetry:true",
                "export",
                "reset",
                "pacing:true",
                "touch:true",
                "hz:90.0",
                "pacing:false",
                "telemetry:false",
            ),
            events,
        )
    }

    @Test
    fun `missing symbols catch UnsatisfiedLinkError fall back OFF and short-circuit retries`() {
        var calls = 0
        NativeBridgeLib.setPreviewDebugBridgeForTest(
            object : NativeBridgeLib.PreviewDebugBridge {
                override fun setTelemetryEnabled(enabled: Boolean) {
                    calls++
                    throw UnsatisfiedLinkError("missing preview telemetry symbol")
                }

                override fun exportTelemetrySummaryJson(): String {
                    calls++
                    throw UnsatisfiedLinkError("missing export symbol")
                }

                override fun resetTelemetry() {
                    calls++
                }

                override fun setPacingEnabled(enabled: Boolean) {
                    calls++
                }

                override fun notifyTouchActive(active: Boolean) {
                    calls++
                }

                override fun setDisplayRefreshRateHz(refreshHz: Float) {
                    calls++
                }
            },
        )

        NativeBridgeLib.setPreviewTelemetryDebugEnabled(true)
        assertFalse(NativeBridgeLib.isPreviewTelemetryDebugEnabled())
        assertEquals(1, calls)

        // Subsequent calls must short-circuit without retrying missing symbols.
        NativeBridgeLib.setPreviewPacingDebugEnabled(true)
        NativeBridgeLib.notifyPreviewTouchActive(true)
        NativeBridgeLib.setPreviewDisplayRefreshRateHz(60f)
        assertEquals("", NativeBridgeLib.exportPreviewTelemetrySummaryJson())
        assertFalse(NativeBridgeLib.isPreviewPacingDebugEnabled())
        assertEquals(NativeBridgeLib.PREVIEW_MODE_OFF, NativeBridgeLib.getPreviewSmoothnessMode())
        assertEquals(1, calls)
    }

    @Test
    fun `smoothness mode guard state and status json forward cleanly and clamp invalid modes`() {
        val events = mutableListOf<String>()
        NativeBridgeLib.setPreviewDebugBridgeForTest(
            object : NativeBridgeLib.PreviewDebugBridge {
                override fun setTelemetryEnabled(enabled: Boolean) {}
                override fun exportTelemetrySummaryJson(): String = ""
                override fun resetTelemetry() {}
                override fun setPacingEnabled(enabled: Boolean) {
                    events += "pacing:$enabled"
                }
                override fun notifyTouchActive(active: Boolean) {}
                override fun setDisplayRefreshRateHz(refreshHz: Float) {}
                override fun setSmoothnessMode(mode: Int) {
                    events += "mode:$mode"
                }
                override fun setGuardState(
                    thermalThrottle: Boolean,
                    thermalCritical: Boolean,
                    pipOrHidden: Boolean,
                    staleGuardBlocked: Boolean,
                ) {
                    events += "guard:$thermalThrottle,$thermalCritical,$pipOrHidden,$staleGuardBlocked"
                }
                override fun getStatusJson(): String {
                    events += "status"
                    return """{"effectiveMode":"optical_flow_60fps"}"""
                }
            },
        )

        NativeBridgeLib.setPreviewSmoothnessMode(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_60FPS)
        assertEquals(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_60FPS, NativeBridgeLib.getPreviewSmoothnessMode())
        assertTrue(NativeBridgeLib.isPreviewPacingDebugEnabled())

        NativeBridgeLib.setPreviewSmoothnessMode(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_120FPS)
        assertEquals(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_120FPS, NativeBridgeLib.getPreviewSmoothnessMode())
        assertTrue(NativeBridgeLib.isPreviewPacingDebugEnabled())

        NativeBridgeLib.setPreviewGuardState(true, false, true, false)
        assertEquals("""{"effectiveMode":"optical_flow_60fps"}""", NativeBridgeLib.getPreviewStatusJson())

        // Invalid enum values clamp safely to OFF.
        NativeBridgeLib.setPreviewSmoothnessMode(99)
        assertEquals(NativeBridgeLib.PREVIEW_MODE_OFF, NativeBridgeLib.getPreviewSmoothnessMode())
        assertFalse(NativeBridgeLib.isPreviewPacingDebugEnabled())

        assertEquals(
            listOf(
                "mode:3",
                "mode:4",
                "guard:true,false,true,false",
                "status",
                "mode:0",
            ),
            events,
        )
    }
}
