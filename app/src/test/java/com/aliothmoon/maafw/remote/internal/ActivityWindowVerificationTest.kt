package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.runner.WindowBoundsRect
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ActivityWindowVerificationTest {

    @Test
    fun `目标任务位于预期虚拟屏且可见并有有效窗口边界时校验通过`() {
        val result = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 2,
                taskId = 42,
                targetVisible = true,
                bounds = WindowBoundsRect(0, 0, 1920, 1080),
                boundsSource = ActivityUtils.WindowBoundsSource.TASK_CONFIGURATION,
            ),
        )

        assertTrue(result.matched)
        assertNull(result.mismatchReason)
        assertNull(result.unknownReason)
        assertEquals(2, result.observedDisplayId)
        assertEquals(WindowBoundsRect(0, 0, 1920, 1080), result.bounds)
        assertEquals(ActivityUtils.ObservationConfidence.HIGH, result.confidence)
    }

    @Test
    fun `目标任务漂移到主屏 0 时严格拦截，绝不把主屏当成功`() {
        val result = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 0,
                taskId = 10,
                targetVisible = true,
                bounds = WindowBoundsRect(0, 0, 1080, 2400),
                boundsSource = ActivityUtils.WindowBoundsSource.TASK_CONFIGURATION,
            ),
        )

        assertFalse(result.matched)
        assertEquals(ActivityUtils.MISMATCH_TARGET_ON_MAIN_DISPLAY, result.mismatchReason)
        assertEquals(0, result.observedDisplayId)
    }

    @Test
    fun `目标任务位于其他显示屏或不存在或不可见时均判定不匹配`() {
        val otherDisplay = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 5,
                taskId = 11,
                targetVisible = true,
                bounds = WindowBoundsRect(0, 0, 1280, 720),
                boundsSource = ActivityUtils.WindowBoundsSource.TASK_CONFIGURATION,
            ),
        )
        assertFalse(otherDisplay.matched)
        assertEquals(ActivityUtils.MISMATCH_TARGET_ON_OTHER_DISPLAY, otherDisplay.mismatchReason)

        val missingTask = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = null,
                taskId = null,
                targetVisible = null,
                bounds = null,
                boundsSource = ActivityUtils.WindowBoundsSource.UNAVAILABLE,
                taskNotFound = true,
            ),
        )
        assertFalse(missingTask.matched)
        assertEquals(ActivityUtils.MISMATCH_TARGET_NOT_FOUND, missingTask.mismatchReason)

        val invisible = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 2,
                taskId = 12,
                targetVisible = false,
                bounds = WindowBoundsRect(0, 0, 1920, 1080),
                boundsSource = ActivityUtils.WindowBoundsSource.TASK_CONFIGURATION,
            ),
        )
        assertFalse(invisible.matched)
        assertEquals(ActivityUtils.MISMATCH_TARGET_NOT_VISIBLE, invisible.mismatchReason)
    }

    @Test
    fun `后台核验传入非法 displayId 0 或负数时直接拒绝`() {
        val mainDisplayExpected = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 0,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 0,
                taskId = 1,
                targetVisible = true,
                bounds = WindowBoundsRect(0, 0, 1920, 1080),
                boundsSource = ActivityUtils.WindowBoundsSource.TASK_CONFIGURATION,
            ),
        )
        assertFalse(mainDisplayExpected.matched)
        assertEquals(ActivityUtils.MISMATCH_INVALID_TARGET_DISPLAY, mainDisplayExpected.mismatchReason)
    }

    @Test
    fun `窗口边界不可观测时必须记录 null 与 unknownReason，绝不伪造尺寸`() {
        val result = ActivityUtils.verifyTargetWindowSnapshot(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 2,
            observation = ActivityUtils.RawTargetWindowObservation(
                observedDisplayId = 2,
                taskId = 77,
                targetVisible = true,
                bounds = null,
                boundsSource = ActivityUtils.WindowBoundsSource.UNAVAILABLE,
                unknownReason = "TARGET_WINDOW_BOUNDS_UNOBSERVABLE",
            ),
        )

        assertTrue("屏号与可见性已核实，但边界缺失应如实置 null", result.matched)
        assertNull(result.bounds)
        assertEquals(ActivityUtils.WindowBoundsSource.UNAVAILABLE, result.boundsSource)
        assertEquals("TARGET_WINDOW_BOUNDS_UNOBSERVABLE", result.unknownReason)
        assertEquals(ActivityUtils.ObservationConfidence.MEDIUM, result.confidence)
    }

    @Test
    fun `dumpsys window 解析仅命中目标包与目标 displayId，忽略主屏与其他应用`() {
        val dumpsys = """
            Window #1 Window{111 u0 com.android.launcher/com.android.launcher.Launcher}:
              mDisplayId=0 rootTaskId=1
              mWindowFrames: Frames: containing=[0,0][1080,2400] frame=[0,0][1080,2400]
            Window #2 Window{222 u0 com.miHoYo.Planet/com.miHoYo.Planet.MainActivity}:
              mDisplayId=0 rootTaskId=9
              mWindowFrames: Frames: containing=[0,0][1080,2400] frame=[0,0][1080,2400]
            Window #3 Window{333 u0 com.miHoYo.Planet/com.miHoYo.Planet.MainActivity}:
              mDisplayId=2 rootTaskId=15
              mViewVisibility=0x0 mHasSurface=true isOnScreen=true
              mWindowFrames: Frames: containing=[0,0][1920,1080] frame=[0,0][1920,1080]
        """.trimIndent()

        val found = ActivityUtils.parseDumpsysWindowBounds(dumpsys, "com.miHoYo.Planet", targetDisplayId = 2)
        assertEquals(WindowBoundsRect(0, 0, 1920, 1080), found)

        val wrongDisplay = ActivityUtils.parseDumpsysWindowBounds(dumpsys, "com.miHoYo.Planet", targetDisplayId = 3)
        assertNull(wrongDisplay)

        val otherPkg = ActivityUtils.parseDumpsysWindowBounds(dumpsys, "com.other.app", targetDisplayId = 2)
        assertNull(otherPkg)
    }
}
