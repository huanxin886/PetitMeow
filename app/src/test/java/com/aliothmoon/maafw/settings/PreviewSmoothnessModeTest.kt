package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.runner.GameFpsSourceKind
import com.aliothmoon.maafw.ui.tasks.formatDualStateFpsBadgeText
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class PreviewSmoothnessModeTest {

    @Test
    fun `default setting is strictly OFF and excluded from portable backup`() {
        val defaults = AppSettings()
        assertEquals("OFF", defaults.previewSmoothnessMode)
        val portableKeys = AppSettingsManager.portableSettingKeyNames()
        assertFalse(
            "previewSmoothnessMode is GPU/driver bound and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.previewSmoothnessMode.name in portableKeys,
        )
    }

    @Test
    fun `parse enforces strict 4-tier enum with zero legacy aliases`() {
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse(null))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse(""))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse("OFF"))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse("off"))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse("PASSTHROUGH"))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse("60FPS"))
        assertEquals(PreviewSmoothnessMode.OFF, PreviewSmoothnessMode.parse("120FPS"))
        assertEquals(
            PreviewSmoothnessMode.REAL_FRAME_PACING,
            PreviewSmoothnessMode.parse("REAL_FRAME_PACING"),
        )
        assertEquals(
            PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
            PreviewSmoothnessMode.parse("OPTICAL_FLOW_60FPS"),
        )
        assertEquals(
            PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
            PreviewSmoothnessMode.parse("OPTICAL_FLOW_120FPS"),
        )
    }

    @Test
    fun `risk confirmation and native mode mapping match contract`() {
        assertFalse(PreviewSmoothnessMode.OFF.requiresRiskConfirmation)
        assertTrue(PreviewSmoothnessMode.REAL_FRAME_PACING.requiresRiskConfirmation)
        assertTrue(PreviewSmoothnessMode.OPTICAL_FLOW_60FPS.requiresRiskConfirmation)
        assertTrue(PreviewSmoothnessMode.OPTICAL_FLOW_120FPS.requiresRiskConfirmation)
        assertTrue(PreviewSmoothnessMode.OPTICAL_FLOW_60FPS.isOpticalFlow)
        assertTrue(PreviewSmoothnessMode.OPTICAL_FLOW_120FPS.isOpticalFlow)
        assertEquals(60, PreviewSmoothnessMode.OPTICAL_FLOW_60FPS.maxTargetFps)
        assertEquals(120, PreviewSmoothnessMode.OPTICAL_FLOW_120FPS.maxTargetFps)

        assertEquals(
            NativeBridgeLib.PREVIEW_MODE_OFF,
            PreviewSmoothnessMode.OFF.nativeMode,
        )
        assertEquals(
            NativeBridgeLib.PREVIEW_MODE_REAL_FRAME_PACING,
            PreviewSmoothnessMode.REAL_FRAME_PACING.nativeMode,
        )
        assertEquals(
            NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_60FPS,
            PreviewSmoothnessMode.OPTICAL_FLOW_60FPS.nativeMode,
        )
        assertEquals(
            NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_120FPS,
            PreviewSmoothnessMode.OPTICAL_FLOW_120FPS.nativeMode,
        )
    }

    @Test
    fun `status snapshot parses real native json payload and rejects invalid inputs`() {
        assertNull(PreviewStatusSnapshot.parseOrNull(null))
        assertNull(PreviewStatusSnapshot.parseOrNull(""))
        assertNull(PreviewStatusSnapshot.parseOrNull("   "))
        assertNull(PreviewStatusSnapshot.parseOrNull("not-json"))
        assertNull(PreviewStatusSnapshot.parseOrNull("[]"))

        val nativeJson = """
            {
              "requestedMode":"optical_flow_60fps",
              "effectiveMode":"optical_flow_60fps",
              "effectiveReason":"user_enabled",
              "modeEpoch":3,
              "displayRefreshHz":120.000,
              "touchActive":false,
              "thermalThrottle":false,
              "thermalCritical":false,
              "pipOrHidden":false,
              "staleGuardBlocked":false,
              "vsyncAvailable":true,
              "gpuTimerAvailable":true,
              "gles3Active":true
            }
        """.trimIndent()
        val parsed = PreviewStatusSnapshot.parseOrNull(nativeJson)
        assertTrue(parsed != null)
        assertEquals("optical_flow_60fps", parsed!!.requestedMode)
        assertEquals("optical_flow_60fps", parsed.effectiveMode)
        assertEquals("user_enabled", parsed.effectiveReason)
        assertTrue(parsed.isOpticalFlowActive)
        assertFalse(parsed.isPacingActive)
        assertFalse(parsed.isDegraded)
        assertTrue(parsed.gles3Active)
    }

    @Test
    fun `dual state fps badge honestly reflects optical flow, pacing, touch, thermal, and fallback`() {
        val offText = formatDualStateFpsBadgeText(
            fps = 30f,
            source = GameFpsSourceKind.TASK_FPS,
            mode = PreviewSmoothnessMode.OFF,
            status = null,
            interpTag = "补帧",
            pacingTag = "稳帧",
            touchTag = "触控直通",
            thermalTag = "温控降级",
            degradedTag = "已降级",
        )
        assertEquals("30 FPS · SF", offText)

        val interpActive = PreviewStatusSnapshot(
            requestedMode = "optical_flow_60fps",
            effectiveMode = "optical_flow_60fps",
            effectiveReason = "user_enabled",
            gles3Active = true,
        )
        assertTrue(interpActive.isOpticalFlowActive)
        assertFalse(interpActive.isDegraded)
        assertEquals(
            "30 → 60 FPS · 补帧",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.FRAME_COUNT,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = interpActive,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
        assertEquals(
            "0 FPS · CAP",
            formatDualStateFpsBadgeText(
                fps = 0f,
                source = GameFpsSourceKind.FRAME_COUNT,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = interpActive,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
        assertEquals(
            "60 FPS · SF",
            formatDualStateFpsBadgeText(
                fps = 60f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = interpActive,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        val pacingActive = PreviewStatusSnapshot(
            requestedMode = "real_frame_pacing",
            effectiveMode = "real_frame_pacing",
            effectiveReason = "active",
        )
        assertTrue(pacingActive.isPacingActive)
        assertEquals(
            "30 FPS · 稳帧",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.REAL_FRAME_PACING,
                status = pacingActive,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        val touchPreempted = interpActive.copy(
            effectiveMode = "passthrough_off",
            effectiveReason = "touch_active",
            touchActive = true,
        )
        assertEquals(
            "30 FPS · 触控直通",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = touchPreempted,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        val thermalDegraded = interpActive.copy(
            effectiveMode = "real_frame_pacing",
            effectiveReason = "thermal_throttle",
            thermalThrottle = true,
        )
        assertTrue(thermalDegraded.isDegraded)
        assertEquals(
            "30 FPS · 温控降级",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = thermalDegraded,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        val genericFallback = interpActive.copy(
            effectiveMode = "passthrough_off",
            effectiveReason = "scene_cut_or_gles2",
        )
        assertTrue(genericFallback.isDegraded)
        assertEquals(
            "30 FPS · 已降级",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_60FPS,
                status = genericFallback,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        val interp120Active = PreviewStatusSnapshot(
            requestedMode = "optical_flow_120fps",
            effectiveMode = "optical_flow_120fps",
            effectiveReason = "user_enabled",
            gles3Active = true,
        )
        assertTrue(interp120Active.isOpticalFlowActive)
        assertTrue(interp120Active.isOpticalFlow120Active)
        assertEquals(120, interp120Active.effectiveMaxFps)
        assertEquals(
            "60 → 120 FPS · 补帧",
            formatDualStateFpsBadgeText(
                fps = 60f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
                status = interp120Active,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
        assertEquals(
            "30 → 120 FPS · 补帧",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.FRAME_COUNT,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
                status = interp120Active,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
        val thermalStepped120 = interp120Active.copy(
            effectiveMode = "optical_flow_60fps",
            effectiveReason = "thermal_or_budget_fallback",
            thermalThrottle = true,
        )
        assertEquals(
            "60 FPS · 温控降级",
            formatDualStateFpsBadgeText(
                fps = 60f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
                status = thermalStepped120,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )

        // 90 Hz screen caps effectiveMaxFps at 90: 30 FPS -> 90 FPS, 60 FPS -> no interpolation ("60 FPS")
        val parsed90 = PreviewStatusSnapshot.parseOrNull(
            """{"requestedMode":"optical_flow_120fps","effectiveMode":"optical_flow_120fps","effectiveReason":"user_enabled","gles3Active":true,"displayRefreshHz":90.0}""",
        )!!
        assertEquals(90, parsed90.effectiveMaxFps)
        assertEquals(
            "30 → 90 FPS · 补帧",
            formatDualStateFpsBadgeText(
                fps = 30f,
                source = GameFpsSourceKind.FRAME_COUNT,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
                status = parsed90,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
        assertEquals(
            "60 FPS · SF",
            formatDualStateFpsBadgeText(
                fps = 60f,
                source = GameFpsSourceKind.TASK_FPS,
                mode = PreviewSmoothnessMode.OPTICAL_FLOW_120FPS,
                status = parsed90,
                interpTag = "补帧",
                pacingTag = "稳帧",
                touchTag = "触控直通",
                thermalTag = "温控降级",
                degradedTag = "已降级",
            ),
        )
    }
}
