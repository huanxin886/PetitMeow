package com.aliothmoon.maafw

import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.remote.PreviewCoordinateGuard
import com.aliothmoon.maafw.runner.DisplayActualInfo
import com.aliothmoon.maafw.runner.DisplayCaptureInfo
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayFrameHealthInfo
import com.aliothmoon.maafw.runner.DisplayRequestedSpec
import com.aliothmoon.maafw.runner.DisplayResolution
import com.aliothmoon.maafw.runner.DisplaySizeInfo
import com.aliothmoon.maafw.runner.DisplayWindowInfo
import com.aliothmoon.maafw.runner.PreviewCoordinateSource
import com.aliothmoon.maafw.runner.RecordingPreviewPort
import com.aliothmoon.maafw.runner.RemotePreviewPort
import com.aliothmoon.maafw.session.PreviewTouchAction
import com.aliothmoon.maafw.session.PreviewTouchDispatcher
import com.aliothmoon.maafw.session.SessionIntent
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * S8 Vol 08 预览与坐标链路审计单测（纯 JVM）：
 * - 08-A: DisplayDiagnosticsBuilder 在 cachedImage 缺失时记录显式回退原因并区分自检来源；
 * - 08-D: RemotePreviewPort 与 PreviewCoordinateGuard 在服务连上及代次变更时原子重同步坐标源；
 * - 08-G: displayGeneration 沿 SessionIntent.PreviewTouch -> PreviewTouchDispatcher -> RemotePreviewPort 传递，
 *         在发往 Binder 前丢弃旧代次触摸且保持 default -1L 向后兼容。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class S8Vol08PreviewAuditTest {

    /** 记录透传到 Binder 的预览触摸事件，便于验证 08-G 拦截效果 */
    private class TouchRecordingPrivilegedService : FakePrivilegedService() {
        data class BinderTouch(
            val action: String,
            val x: Int,
            val y: Int,
            val contact: Int,
        )

        val binderTouches = mutableListOf<BinderTouch>()

        override fun touchDown(x: Int, y: Int, contact: Int) {
            binderTouches += BinderTouch("down", x, y, contact)
        }

        override fun touchMove(x: Int, y: Int, contact: Int) {
            binderTouches += BinderTouch("move", x, y, contact)
        }

        override fun touchUp(x: Int, y: Int, contact: Int) {
            binderTouches += BinderTouch("up", x, y, contact)
        }
    }

    // ── 08-A: cachedImage 缺失时记录显式回退原因，避免静默报完整缓存图自检 ──

    @Test
    fun `08-A missing cachedImage records fallback unknown reason and native fallback verification source`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-08a-fallback",
            mode = "background",
            requested = DisplayRequestedSpec(width = 1280, height = 720, dpi = 240, source = "preset"),
            displayGeneration = 3L,
            display = DisplayActualInfo(id = 7, width = 1280, height = 720, dpi = 240, rotation = 0),
            window = DisplayWindowInfo(
                displayId = 7,
                targetPackage = "com.example.game",
                targetVisible = true,
                bounds = listOf(0, 0, 1280, 720),
                source = "dumpsys",
                confidence = "high",
            ),
            capture = DisplayCaptureInfo(width = 1280, height = 720, frameId = 12L, ageMs = 16L),
            controllerRaw = DisplaySizeInfo(width = 1280, height = 720),
            cachedImage = null,
            frameHealth = DisplayFrameHealthInfo(status = "HEALTHY"),
        )

        assertTrue(snapshot.touchMapping.verified)
        assertEquals(
            "PRESET_FULLSCREEN_SELF_CHECK_NATIVE_FALLBACK",
            snapshot.touchMapping.verificationSource,
        )
        assertEquals(
            "cached_image_unobserved_fallback_to_native",
            snapshot.telemetryUnknownReasons["cachedImage"],
        )
    }

    @Test
    fun `08-A missing cachedImage without native dimension records unobserved reason`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-08a-unobserved",
            mode = "background",
            requested = DisplayRequestedSpec(width = 1280, height = 720, dpi = 240, source = "preset"),
            displayGeneration = 3L,
            display = null,
            window = DisplayWindowInfo(displayId = null, targetVisible = null, bounds = null),
            capture = null,
            controllerRaw = null,
            cachedImage = null,
            frameHealth = DisplayFrameHealthInfo(status = "CAPTURE_STALE"),
        )

        assertFalse(snapshot.touchMapping.verified)
        assertEquals(
            "cached_image_unobserved",
            snapshot.telemetryUnknownReasons["cachedImage"],
        )
    }

    @Test
    fun `08-A observed cachedImage keeps full preset self check and omits cachedImage unknown reason`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-08a-observed",
            mode = "background",
            requested = DisplayRequestedSpec(width = 1280, height = 720, dpi = 240, source = "preset"),
            displayGeneration = 3L,
            display = DisplayActualInfo(id = 7, width = 1280, height = 720, dpi = 240, rotation = 0),
            window = DisplayWindowInfo(
                displayId = 7,
                targetPackage = "com.example.game",
                targetVisible = true,
                bounds = listOf(0, 0, 1280, 720),
                source = "dumpsys",
                confidence = "high",
            ),
            capture = DisplayCaptureInfo(width = 1280, height = 720, frameId = 12L, ageMs = 16L),
            controllerRaw = DisplaySizeInfo(width = 1280, height = 720),
            cachedImage = DisplaySizeInfo(width = 1280, height = 720),
            frameHealth = DisplayFrameHealthInfo(status = "HEALTHY"),
        )

        assertTrue(snapshot.touchMapping.verified)
        assertEquals("PRESET_FULLSCREEN_SELF_CHECK", snapshot.touchMapping.verificationSource)
        assertNull(snapshot.telemetryUnknownReasons["cachedImage"])
    }

    // ── 08-D: 特权服务连接与 displayGeneration 变更时原子重同步预览坐标源 ──

    @Test
    fun `08-D RemotePreviewPort atomically resyncs coordinateSource on connect, generation change, and disconnect`() = runTest {
        val service = TouchRecordingPrivilegedService().apply {
            virtualDisplayInfoJson =
                """{"displayId":5,"width":1280,"height":720,"actualWidth":1280,"actualHeight":720,"displayGeneration":1}"""
        }
        val servicePort = FakePrivilegedServicePort(service).apply {
            emit(PrivilegedServiceState.Disconnected)
        }
        val ioDispatcher = StandardTestDispatcher(testScheduler)
        val previewPort = RemotePreviewPort(
            scope = backgroundScope,
            servicePort = servicePort,
            touchPreviewEnabled = MutableStateFlow(false),
            ioDispatcher = ioDispatcher,
        )

        runCurrent()
        assertEquals(PreviewCoordinateSource(), previewPort.coordinateSource.value)

        // 连上特权服务后应自动原子同步第 1 代 720p 坐标源
        servicePort.emit(PrivilegedServiceState.Connected)
        runCurrent()
        assertEquals(
            PreviewCoordinateSource(
                resolution = DisplayResolution(1280, 720),
                displayGeneration = 1L,
                displayId = 5,
            ),
            previewPort.coordinateSource.value,
        )

        // 模拟虚拟屏重建升至第 2 代 1080p（优先采信 actualWidth/actualHeight）
        service.virtualDisplayInfoJson =
            """{"displayId":6,"width":1280,"height":720,"actualWidth":1920,"actualHeight":1080,"displayGeneration":2}"""
        val resynced = previewPort.resyncCoordinateSource()
        assertEquals(
            PreviewCoordinateSource(
                resolution = DisplayResolution(1920, 1080),
                displayGeneration = 2L,
                displayId = 6,
            ),
            resynced,
        )
        assertEquals(resynced, previewPort.coordinateSource.value)

        // 服务断开时立即清空过期坐标源
        servicePort.emit(PrivilegedServiceState.Disconnected)
        runCurrent()
        assertEquals(PreviewCoordinateSource(), previewPort.coordinateSource.value)
    }

    @Test
    fun `08-D PreviewCoordinateGuard resyncs bounds atomically and invalidates prior generation contacts`() {
        val guard = PreviewCoordinateGuard()

        assertFalse(guard.resync(width = 1280, height = 720, displayGeneration = 1L))
        assertEquals(1279 to 719, guard.clamp(2000, 1500))
        assertEquals(0 to 0, guard.clamp(-50, -10))

        guard.onDownAccepted(contact = 0, displayGeneration = 1L)
        assertTrue(guard.isContactGenerationValid(contact = 0, currentGeneration = 1L))
        assertFalse(guard.isContactGenerationValid(contact = 0, currentGeneration = 2L))

        // 切至第 2 代 1920x1080：返回 true 且清空旧代次活跃触点，防残留 MOVE/UP 误注入
        assertTrue(guard.resync(width = 1920, height = 1080, displayGeneration = 2L))
        assertEquals(PreviewCoordinateGuard.Snapshot(1920, 1080, 2L), guard.currentSnapshot())
        assertEquals(1919 to 1079, guard.clamp(3000, 2000))
        assertFalse(guard.isContactGenerationValid(contact = 0, currentGeneration = 2L))
        assertFalse(guard.onUp(contact = 0, currentGeneration = 2L))

        // 新代次 DOWN 后可正常通过 MOVE 校验并在 UP 时消费
        guard.onDownAccepted(contact = 0, displayGeneration = 2L)
        assertTrue(guard.isContactGenerationValid(contact = 0, currentGeneration = 2L))
        assertTrue(guard.onUp(contact = 0, currentGeneration = 2L))
        assertFalse(guard.isContactGenerationValid(contact = 0, currentGeneration = 2L))
    }

    // ── 08-G: displayGeneration 端到端透传并在 Binder 前丢弃过期预览触摸 ──

    @Test
    fun `08-G RemotePreviewPort drops stale displayGeneration touches before Binder and keeps default compatible`() = runTest {
        val service = TouchRecordingPrivilegedService().apply {
            virtualDisplayInfoJson =
                """{"displayId":8,"width":1280,"height":720,"actualWidth":1280,"actualHeight":720,"displayGeneration":4}"""
        }
        val servicePort = FakePrivilegedServicePort(service)
        val previewPort = RemotePreviewPort(
            scope = backgroundScope,
            servicePort = servicePort,
            touchPreviewEnabled = MutableStateFlow(false),
            ioDispatcher = StandardTestDispatcher(testScheduler),
        )
        runCurrent()
        assertEquals(4L, previewPort.coordinateSource.value.displayGeneration)

        // 旧代次（gen=3）触摸必须在发往 Binder 前被直接丢弃
        previewPort.touchDown(100, 200, contact = 0, displayGeneration = 3L)
        previewPort.touchMove(120, 210, contact = 0, displayGeneration = 3L)
        previewPort.touchUp(120, 210, contact = 0, displayGeneration = 3L)
        assertTrue(service.binderTouches.isEmpty())

        // 当前活跃代次（gen=4）触摸正常送达 Binder
        previewPort.touchDown(300, 400, contact = 1, displayGeneration = 4L)
        previewPort.touchMove(320, 410, contact = 1, displayGeneration = 4L)
        previewPort.touchUp(320, 410, contact = 1, displayGeneration = 4L)

        // 默认值 displayGeneration = -1L 保持向后兼容，不误拦旧调用方
        previewPort.touchDown(500, 600, contact = 2)

        assertEquals(
            listOf(
                TouchRecordingPrivilegedService.BinderTouch("down", 300, 400, 1),
                TouchRecordingPrivilegedService.BinderTouch("move", 320, 410, 1),
                TouchRecordingPrivilegedService.BinderTouch("up", 320, 410, 1),
                TouchRecordingPrivilegedService.BinderTouch("down", 500, 600, 2),
            ),
            service.binderTouches,
        )
    }

    @Test
    fun `08-G PreviewTouchDispatcher propagates displayGeneration, splits cross-gen moves, and drops stale events`() = runTest {
        val port = RecordingPreviewPort().apply {
            coordinateSourceFlow.value = PreviewCoordinateSource(
                resolution = DisplayResolution(1280, 720),
                displayGeneration = 10L,
                displayId = 9,
            )
        }
        val dispatcher = PreviewTouchDispatcher(backgroundScope, port)

        // 同代次 Move 可合并，跨代次 Move 建立屏障不合并；旧代次 gen=9 在 drain 时被丢弃
        dispatcher.enqueue(SessionIntent.PreviewTouch(10, 20, PreviewTouchAction.Down, contact = 0, displayGeneration = 10L))
        dispatcher.enqueue(SessionIntent.PreviewTouch(30, 40, PreviewTouchAction.Move, contact = 0, displayGeneration = 10L))
        dispatcher.enqueue(SessionIntent.PreviewTouch(50, 60, PreviewTouchAction.Move, contact = 0, displayGeneration = 10L))
        dispatcher.enqueue(SessionIntent.PreviewTouch(70, 80, PreviewTouchAction.Move, contact = 0, displayGeneration = 9L))
        dispatcher.enqueue(SessionIntent.PreviewTouch(90, 100, PreviewTouchAction.Up, contact = 0, displayGeneration = 10L))
        runCurrent()

        assertEquals(
            listOf(
                RecordingPreviewPort.Touch(10, 20, "down", 0, displayGeneration = 10L),
                RecordingPreviewPort.Touch(50, 60, "move", 0, displayGeneration = 10L),
                RecordingPreviewPort.Touch(90, 100, "up", 0, displayGeneration = 10L),
            ),
            port.touches,
        )

        // 切至 gen=11 后，滞留的 gen=10 触摸应全部丢弃
        port.touches.clear()
        port.coordinateSourceFlow.value = PreviewCoordinateSource(
            resolution = DisplayResolution(1920, 1080),
            displayGeneration = 11L,
            displayId = 10,
        )
        dispatcher.enqueue(SessionIntent.PreviewTouch(111, 222, PreviewTouchAction.Down, contact = 1, displayGeneration = 10L))
        dispatcher.enqueue(SessionIntent.PreviewTouch(111, 222, PreviewTouchAction.Up, contact = 1, displayGeneration = 10L))
        runCurrent()

        assertTrue(port.touches.isEmpty())
    }
}
