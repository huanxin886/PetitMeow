package com.aliothmoon.maafw.remote.internal

import android.os.Build
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GameFpsMonitorTest {

    private class FakeSource(
        override val kind: GameFpsMonitor.SourceKind,
        override val name: String,
        private val startResult: Boolean = true,
        private val fpsValue: Float = 15f,
    ) : GameFpsMonitor.Source {
        var started = false
            private set
        var stopped = false
            private set

        override fun start(): Boolean {
            started = startResult
            return startResult
        }

        override fun stop() {
            stopped = true
        }

        override fun currentFps(): Float = fpsValue
    }

    @Test
    fun `API 33+ selects TaskFps when task exists and registration succeeds`() {
        val taskSource = FakeSource(GameFpsMonitor.SourceKind.TASK_FPS, "TaskFps(task=42)", startResult = true, fpsValue = 15f)
        var frameCountCreated = false

        val selection = GameFpsMonitor.selectAndStartSource(
            packageName = "com.miHoYo.Planet",
            sdkInt = Build.VERSION_CODES.TIRAMISU,
            findTaskId = { 42 },
            createTaskSource = { taskSource },
            createFrameCountSource = {
                frameCountCreated = true
                FakeSource(GameFpsMonitor.SourceKind.FRAME_COUNT, "FrameCount")
            },
            logWarn = {},
        )

        assertEquals(GameFpsMonitor.SourceKind.TASK_FPS, selection.source.kind)
        assertEquals("TaskFps(task=42)", selection.source.name)
        assertNull(selection.fallbackReason)
        assertTrue(taskSource.started)
        assertEquals(false, frameCountCreated)
        // 绝不伪造帧率：15fps 如实透出
        assertEquals(15f, selection.source.currentFps(), 0.001f)
    }

    @Test
    fun `API 33+ falls back to FrameCount with explicit reason when taskId is missing`() {
        val frameSource = FakeSource(GameFpsMonitor.SourceKind.FRAME_COUNT, "FrameCount", fpsValue = 14.8f)
        val warnings = mutableListOf<String>()

        val selection = GameFpsMonitor.selectAndStartSource(
            packageName = "com.miHoYo.Planet",
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            findTaskId = { null },
            createTaskSource = { error("task source should not be built without taskId") },
            createFrameCountSource = { frameSource },
            logWarn = { warnings += it },
        )

        assertEquals(GameFpsMonitor.SourceKind.FRAME_COUNT, selection.source.kind)
        assertEquals(GameFpsMonitor.FALLBACK_TASK_NOT_FOUND, selection.fallbackReason)
        assertTrue(frameSource.started)
        assertEquals(1, warnings.size)
        assertEquals(14.8f, selection.source.currentFps(), 0.001f)
    }

    @Test
    fun `API 33+ falls back to FrameCount when registerTaskFpsCallback fails`() {
        val failingTaskSource = FakeSource(GameFpsMonitor.SourceKind.TASK_FPS, "TaskFps(task=9)", startResult = false)
        val frameSource = FakeSource(GameFpsMonitor.SourceKind.FRAME_COUNT, "FrameCount", fpsValue = 30f)

        val selection = GameFpsMonitor.selectAndStartSource(
            packageName = "com.miHoYo.Planet",
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            findTaskId = { 9 },
            createTaskSource = { failingTaskSource },
            createFrameCountSource = { frameSource },
            logWarn = {},
        )

        assertEquals(GameFpsMonitor.SourceKind.FRAME_COUNT, selection.source.kind)
        assertEquals(GameFpsMonitor.FALLBACK_REGISTER_TASK_FPS_FAILED, selection.fallbackReason)
        assertTrue(frameSource.started)
        assertEquals(30f, selection.source.currentFps(), 0.001f)
    }

    @Test
    fun `API below 33 uses FrameCount directly with api_below_33 reason`() {
        val frameSource = FakeSource(GameFpsMonitor.SourceKind.FRAME_COUNT, "FrameCount", fpsValue = 29.5f)
        var taskLookupCalled = false

        val selection = GameFpsMonitor.selectAndStartSource(
            packageName = "com.miHoYo.Planet",
            sdkInt = Build.VERSION_CODES.S_V2,
            findTaskId = {
                taskLookupCalled = true
                1
            },
            createTaskSource = { error("should not create TaskFps on API < 33") },
            createFrameCountSource = { frameSource },
            logWarn = {},
        )

        assertEquals(false, taskLookupCalled)
        assertEquals(GameFpsMonitor.SourceKind.FRAME_COUNT, selection.source.kind)
        assertEquals(GameFpsMonitor.FALLBACK_API_BELOW_33, selection.fallbackReason)
        assertTrue(frameSource.started)
    }

    @Test
    fun `idle snapshot reports NONE and UNKNOWN sentinel`() {
        GameFpsMonitor.stop()
        val snap = GameFpsMonitor.currentSnapshot()
        assertEquals(GameFpsMonitor.UNKNOWN, snap.fps, 0.001f)
        assertEquals(GameFpsMonitor.SourceKind.NONE, snap.sourceKind)
        assertEquals("none", snap.sourceDetail)
        assertNull(snap.targetPackage)
        assertNull(snap.fallbackReason)
    }
}
