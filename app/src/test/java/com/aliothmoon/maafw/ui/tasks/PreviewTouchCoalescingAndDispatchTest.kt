package com.aliothmoon.maafw.ui.tasks

import android.view.MotionEvent
import com.aliothmoon.maafw.runner.GameFpsSourceKind
import com.aliothmoon.maafw.runner.MAX_PREVIEW_CONTACTS
import com.aliothmoon.maafw.runner.PreviewTouchMarker
import com.aliothmoon.maafw.runner.RecordingPreviewPort
import com.aliothmoon.maafw.session.PreviewTouchAction
import com.aliothmoon.maafw.session.PreviewTouchDispatcher
import com.aliothmoon.maafw.session.SessionIntent
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class PreviewTouchCoalescingAndDispatchTest {

    private data class EmittedTouch(
        val action: PreviewTouchAction,
        val x: Int,
        val y: Int,
        val contact: Int,
    )

    @Test
    fun `coalescer collapses 240Hz single-finger moves to 60Hz cadence without losing tail or DOWN UP`() {
        val emitted = mutableListOf<EmittedTouch>()
        val coalescer = PreviewTouchMoveCoalescer(minIntervalMs = 16L) { x, y, action, contact ->
            emitted += EmittedTouch(action, x, y, contact)
        }
        val contact = MAX_PREVIEW_CONTACTS - 1

        coalescer.onDown(contact, 100, 100, nowMs = 0L)
        // 0 像素微颤直接丢弃
        coalescer.onMove(contact, 100, 100, nowMs = 4L)
        // 4ms / 8ms / 12ms 连续高刷位移被合并在窗口内
        coalescer.onMove(contact, 110, 100, nowMs = 4L)
        coalescer.onMove(contact, 120, 100, nowMs = 8L)
        coalescer.onMove(contact, 130, 100, nowMs = 12L)
        assertEquals(listOf(EmittedTouch(PreviewTouchAction.Down, 100, 100, contact)), emitted)
        assertEquals(4L, coalescer.nextFlushDelayMs(nowMs = 12L))

        // 到达 16ms 窗口边界时，新位移立即发射且只发最新坐标
        coalescer.onMove(contact, 140, 100, nowMs = 16L)
        // 20ms / 24ms 继续滑后停手，到期由 flushDue 补发尾帧，不吞终点
        coalescer.onMove(contact, 150, 100, nowMs = 20L)
        coalescer.onMove(contact, 160, 100, nowMs = 24L)
        assertEquals(8L, coalescer.nextFlushDelayMs(nowMs = 24L))
        coalescer.flushDue(nowMs = 32L)
        assertNull(coalescer.nextFlushDelayMs(nowMs = 32L))

        // UP 时坐标与最后一次 MOVE 一致：直接发 UP 不发冗余 MOVE
        coalescer.onUp(contact, 160, 100, nowMs = 35L)

        assertEquals(
            listOf(
                EmittedTouch(PreviewTouchAction.Down, 100, 100, contact),
                EmittedTouch(PreviewTouchAction.Move, 140, 100, contact),
                EmittedTouch(PreviewTouchAction.Move, 160, 100, contact),
                EmittedTouch(PreviewTouchAction.Up, 160, 100, contact),
            ),
            emitted,
        )
    }

    @Test
    fun `coalescer isolates multi-finger contacts and preserves causal order around DOWN and UP`() {
        val emitted = mutableListOf<EmittedTouch>()
        val coalescer = PreviewTouchMoveCoalescer(minIntervalMs = 16L) { x, y, action, contact ->
            emitted += EmittedTouch(action, x, y, contact)
        }
        val c1 = MAX_PREVIEW_CONTACTS - 1
        val c2 = MAX_PREVIEW_CONTACTS - 2

        coalescer.onDown(c1, 10, 10, nowMs = 0L)
        coalescer.onMove(c1, 20, 20, nowMs = 4L) // pending for c1
        // 第二根手指按下前必须先刷出第一根手指已发生的位移，保持全局因果顺序
        coalescer.onDown(c2, 500, 500, nowMs = 6L)
        coalescer.onMove(c1, 30, 30, nowMs = 10L) // pending for c1
        coalescer.onMove(c2, 520, 520, nowMs = 10L) // pending for c2
        coalescer.onMove(c1, 35, 35, nowMs = 12L) // overwrites pending c1
        // c1 在新坐标 (40, 40) 抬起：先刷出挂起位移 (35,35) 与 c2(520,520)，再发 UP(c1)
        coalescer.onUp(c1, 40, 40, nowMs = 14L)
        coalescer.onUp(c2, 520, 520, nowMs = 18L)

        assertEquals(
            listOf(
                EmittedTouch(PreviewTouchAction.Down, 10, 10, c1),
                EmittedTouch(PreviewTouchAction.Move, 20, 20, c1),
                EmittedTouch(PreviewTouchAction.Down, 500, 500, c2),
                EmittedTouch(PreviewTouchAction.Move, 35, 35, c1),
                EmittedTouch(PreviewTouchAction.Move, 520, 520, c2),
                EmittedTouch(PreviewTouchAction.Up, 40, 40, c1),
                EmittedTouch(PreviewTouchAction.Up, 520, 520, c2),
            ),
            emitted,
        )
    }

    @Test
    fun `dispatcher coalesces backlogged moves per contact while strictly preserving DOWN UP barriers`() = runTest {
        val port = RecordingPreviewPort()
        val dispatcher = PreviewTouchDispatcher(scope = backgroundScope, previewPort = port)
        val c1 = MAX_PREVIEW_CONTACTS - 1
        val c2 = MAX_PREVIEW_CONTACTS - 2

        // 在消费者协程运行前连续入队：DOWN + 30 条 c1 MOVE + 20 条 c2 MOVE + UP(c1) + DOWN(c1) + 5 条 c1 MOVE + UP(c1)
        dispatcher.enqueue(SessionIntent.PreviewTouch(10, 10, PreviewTouchAction.Down, c1))
        dispatcher.enqueue(SessionIntent.PreviewTouch(200, 200, PreviewTouchAction.Down, c2))
        for (i in 1..30) {
            dispatcher.enqueue(SessionIntent.PreviewTouch(10 + i, 10 + i, PreviewTouchAction.Move, c1))
        }
        for (i in 1..20) {
            dispatcher.enqueue(SessionIntent.PreviewTouch(200 + i, 200, PreviewTouchAction.Move, c2))
        }
        dispatcher.enqueue(SessionIntent.PreviewTouch(40, 40, PreviewTouchAction.Up, c1))
        dispatcher.enqueue(SessionIntent.PreviewTouch(80, 80, PreviewTouchAction.Down, c1))
        for (i in 1..5) {
            dispatcher.enqueue(SessionIntent.PreviewTouch(80 + i, 80, PreviewTouchAction.Move, c1))
        }
        dispatcher.enqueue(SessionIntent.PreviewTouch(85, 80, PreviewTouchAction.Up, c1))

        // 50 条积压 MOVE 已被压缩成 c1/c2 各 1 条 + 屏障后 c1 1 条，总队列远小于入队总数
        assertEquals(8, dispatcher.pendingCountForTest())

        runCurrent()

        assertEquals(
            listOf(
                RecordingPreviewPort.Touch(10, 10, "down", c1),
                RecordingPreviewPort.Touch(200, 200, "down", c2),
                RecordingPreviewPort.Touch(40, 40, "move", c1),
                RecordingPreviewPort.Touch(220, 200, "move", c2),
                RecordingPreviewPort.Touch(40, 40, "up", c1),
                RecordingPreviewPort.Touch(80, 80, "down", c1),
                RecordingPreviewPort.Touch(85, 80, "move", c1),
                RecordingPreviewPort.Touch(85, 80, "up", c1),
            ),
            port.touches,
        )
    }

    @Test
    fun `dispatcher survives single touch failure and still delivers subsequent UP`() = runTest {
        val delivered = mutableListOf<String>()
        val flakyPort = object : com.aliothmoon.maafw.runner.PreviewPort {
            override val markers = kotlinx.coroutines.flow.MutableStateFlow<List<PreviewTouchMarker>>(emptyList())
            override val surfaceEpoch = kotlinx.coroutines.flow.MutableStateFlow(0)
            override fun attachSurface(surface: android.view.Surface) = Unit
            override fun detachSurface() = Unit
            override fun touchDown(x: Int, y: Int, contact: Int) {
                delivered += "down:$contact"
            }

            override fun touchMove(x: Int, y: Int, contact: Int) {
                throw IllegalStateException("transient ipc failure")
            }

            override fun touchUp(x: Int, y: Int, contact: Int) {
                delivered += "up:$contact"
            }
        }
        val errors = mutableListOf<Throwable>()
        val dispatcher = PreviewTouchDispatcher(
            scope = backgroundScope,
            previewPort = flakyPort,
            onError = { _, err -> errors += err },
        )

        dispatcher.enqueue(SessionIntent.PreviewTouch(10, 10, PreviewTouchAction.Down, 15))
        dispatcher.enqueue(SessionIntent.PreviewTouch(20, 20, PreviewTouchAction.Move, 15))
        dispatcher.enqueue(SessionIntent.PreviewTouch(20, 20, PreviewTouchAction.Up, 15))
        runCurrent()

        assertEquals(listOf("down:15", "up:15"), delivered)
        assertEquals(1, errors.size)
    }

    @Test
    fun `marker overlay throttle suppresses rapid MOVE recompositions but never delays DOWN UP or clear`() {
        val mDown = PreviewTouchMarker(1L, 10, 10, MotionEvent.ACTION_DOWN, 15, 100L)
        val mMove1 = PreviewTouchMarker(2L, 20, 20, MotionEvent.ACTION_MOVE, 15, 104L)
        val mMove2 = PreviewTouchMarker(3L, 30, 30, MotionEvent.ACTION_MOVE, 15, 108L)
        val mUp = PreviewTouchMarker(4L, 30, 30, MotionEvent.ACTION_UP, 15, 112L)

        // 首帧 DOWN 立即刷新
        assertTrue(shouldPublishMarkersToOverlay(emptyList(), listOf(mDown), elapsedSinceLastPublishMs = 0L))
        // 高刷 4ms 内的新 MOVE 跳过重组
        assertFalse(shouldPublishMarkersToOverlay(listOf(mDown), listOf(mDown, mMove1), elapsedSinceLastPublishMs = 4L))
        assertFalse(
            shouldPublishMarkersToOverlay(
                listOf(mDown, mMove1),
                listOf(mDown, mMove1, mMove2),
                elapsedSinceLastPublishMs = MARKER_OVERLAY_MOVE_MIN_INTERVAL_MS - 1,
            ),
        )
        // 达到 32ms 间隔时允许刷新 MOVE
        assertTrue(
            shouldPublishMarkersToOverlay(
                listOf(mDown, mMove1),
                listOf(mDown, mMove1, mMove2),
                elapsedSinceLastPublishMs = MARKER_OVERLAY_MOVE_MIN_INTERVAL_MS,
            ),
        )
        // UP 与清空零延迟立即刷新
        assertTrue(
            shouldPublishMarkersToOverlay(
                listOf(mDown, mMove1),
                listOf(mDown, mMove1, mUp),
                elapsedSinceLastPublishMs = 1L,
            ),
        )
        assertTrue(shouldPublishMarkersToOverlay(listOf(mDown), emptyList(), elapsedSinceLastPublishMs = 0L))
        assertFalse(shouldPublishMarkersToOverlay(emptyList(), emptyList(), elapsedSinceLastPublishMs = 100L))
    }

    @Test
    fun `fps badge formatting distinguishes SF CAP and UNKNOWN sources without altering value`() {
        assertEquals("15 FPS · SF", formatFpsBadgeText(15.2f, GameFpsSourceKind.TASK_FPS))
        assertEquals("15 FPS · CAP", formatFpsBadgeText(14.8f, GameFpsSourceKind.FRAME_COUNT))
        assertEquals("30 FPS", formatFpsBadgeText(30f, GameFpsSourceKind.UNKNOWN))
    }

    @Test
    fun `low fps primary migrate banner respects migration gate PiP and dismiss state`() {
        assertTrue(
            shouldShowLowFpsMigrateHint(
                showMigrateAction = true,
                lowFpsHint = true,
                dismissed = false,
                isInPip = false,
            ),
        )
        assertFalse(
            shouldShowLowFpsMigrateHint(
                showMigrateAction = false,
                lowFpsHint = true,
                dismissed = false,
                isInPip = false,
            ),
        )
        assertFalse(
            shouldShowLowFpsMigrateHint(
                showMigrateAction = true,
                lowFpsHint = false,
                dismissed = false,
                isInPip = false,
            ),
        )
        assertFalse(
            shouldShowLowFpsMigrateHint(
                showMigrateAction = true,
                lowFpsHint = true,
                dismissed = true,
                isInPip = false,
            ),
        )
        assertFalse(
            shouldShowLowFpsMigrateHint(
                showMigrateAction = true,
                lowFpsHint = true,
                dismissed = false,
                isInPip = true,
            ),
        )
    }
}
