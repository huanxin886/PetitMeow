package com.aliothmoon.maafw.service

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.ArrayDeque
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

class AccessibilityGestureInjectorTest {

    private data class FakeStroke(
        val fromX: Float,
        val fromY: Float,
        val toX: Float,
        val toY: Float,
        val durationMs: Long,
        val willContinue: Boolean,
        val continuedFrom: FakeStroke? = null,
    )

    private data class DispatchedCall(
        val stroke: FakeStroke,
        val onCompleted: () -> Unit,
        val onCancelled: () -> Unit,
    )

    private class FakeGestureBackend(
        var available: Boolean = true,
        var onCallbackThread: Boolean = false,
        var rejectNextAsync: Boolean = false,
    ) : GestureDispatchBackend {
        val clicks = mutableListOf<Triple<Int, Int, Long>>()
        val swipes = mutableListOf<Long>()
        val dispatched = mutableListOf<FakeStroke>()
        val fireAndForget = mutableListOf<FakeStroke>()
        val blocking = mutableListOf<FakeStroke>()
        private val pending = ArrayDeque<DispatchedCall>()

        override fun isAvailable(): Boolean = available

        override fun isOnCallbackThread(): Boolean = onCallbackThread

        override fun click(x: Int, y: Int, durationMs: Long, timeoutMs: Long): Boolean {
            clicks += Triple(x, y, durationMs)
            return true
        }

        override fun swipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Long, timeoutMs: Long): Boolean {
            swipes += durationMs
            return true
        }

        override fun startStroke(x: Float, y: Float, durationMs: Long, willContinue: Boolean): Any =
            FakeStroke(x, y, x, y, durationMs, willContinue, null)

        override fun continueStroke(
            previousStroke: Any,
            fromX: Float,
            fromY: Float,
            toX: Float,
            toY: Float,
            durationMs: Long,
            willContinue: Boolean,
        ): Any = FakeStroke(fromX, fromY, toX, toY, durationMs, willContinue, previousStroke as FakeStroke)

        override fun dispatchStrokeAsync(
            stroke: Any,
            timeoutMs: Long,
            onCompleted: () -> Unit,
            onCancelled: () -> Unit,
        ): Boolean {
            if (!available || rejectNextAsync) {
                rejectNextAsync = false
                return false
            }
            val fake = stroke as FakeStroke
            synchronized(this) {
                dispatched += fake
                pending.addLast(DispatchedCall(fake, onCompleted, onCancelled))
            }
            return true
        }

        override fun dispatchStrokeBlocking(stroke: Any, timeoutMs: Long): Boolean {
            blocking += stroke as FakeStroke
            return available
        }

        override fun dispatchStrokeFireAndForget(stroke: Any) {
            fireAndForget += stroke as FakeStroke
        }

        fun completeNext(): Boolean {
            val next = synchronized(this) { if (pending.isEmpty()) null else pending.removeFirst() } ?: return false
            next.onCompleted()
            return true
        }

        fun cancelNext(): Boolean {
            val next = synchronized(this) { if (pending.isEmpty()) null else pending.removeFirst() } ?: return false
            next.onCancelled()
            return true
        }

        fun pendingCount(): Int = synchronized(this) { pending.size }
    }

    @Test
    fun `长于100ms按住期间持续原位续接保活并在touchUp后立即发终止段`() {
        val backend = FakeGestureBackend()
        val injector = AccessibilityGestureInjector(backend)

        assertTrue(injector.touchDown(0, 1165, 257))
        assertEquals(1, backend.dispatched.size)
        assertTrue(backend.dispatched.last().willContinue)
        assertEquals(AccessibilityGestureInjector.CONTINUE_STEP_MS, backend.dispatched.last().durationMs)

        // 模拟 MaaTouchBackend::click 130ms 等待窗口：连续 5 段 24ms 完成时，每段均须立即续接保活不留空档
        repeat(5) { step ->
            assertTrue(backend.completeNext())
            assertEquals("keep-alive segment must be dispatched immediately on step $step", step + 2, backend.dispatched.size)
            val seg = backend.dispatched.last()
            assertTrue(seg.willContinue)
            assertEquals(1165f, seg.fromX, 0.01f)
            assertEquals(257f, seg.fromY, 0.01f)
            assertEquals(1165f, seg.toX, 0.01f)
            assertEquals(257f, seg.toY, 0.01f)
            assertEquals(AccessibilityGestureInjector.CONTINUE_STEP_MS, seg.durationMs)
        }

        // 后台线程发起 touchUp，当前保活段完成后立刻发 willContinue=false 终止段并顺利返回 true
        val executor = Executors.newSingleThreadExecutor()
        try {
            val upFuture = executor.submit<Boolean> { injector.touchUp(0) }
            // 给 touchUp 一点时间标记 pendingUp
            Thread.sleep(20L)
            assertTrue(backend.completeNext())
            val terminal = backend.dispatched.last()
            assertFalse("terminal stroke must set willContinue=false", terminal.willContinue)
            assertEquals(AccessibilityGestureInjector.RELEASE_STEP_MS, terminal.durationMs)

            assertTrue(backend.completeNext())
            assertTrue(upFuture.get(1, TimeUnit.SECONDS))
            assertEquals(0, backend.pendingCount())
        } finally {
            executor.shutdownNow()
        }
    }

    @Test
    fun `按住中途被系统ACTION_CANCEL取消时touchUp明确返回false不伪报成功`() {
        val backend = FakeGestureBackend()
        val injector = AccessibilityGestureInjector(backend)

        assertTrue(injector.touchDown(0, 1165, 257))
        assertTrue(backend.cancelNext())
        assertFalse("touchUp after mid-gesture cancel must return false", injector.touchUp(0))
        // 再次幂等 touchUp 恢复返回 true
        assertTrue(injector.touchUp(0))
    }

    @Test
    fun `原地保活达到上限后自动发出终止段安全抬手防死循环`() {
        val backend = FakeGestureBackend()
        val injector = AccessibilityGestureInjector(backend, maxKeepAliveSegments = 3)

        assertTrue(injector.touchDown(0, 500, 300))
        // 3 次原地保活续接
        repeat(3) {
            assertTrue(backend.completeNext())
            assertTrue(backend.dispatched.last().willContinue)
        }
        // 第 4 次完成命中上限，必须发出 willContinue=false 自动释放
        assertTrue(backend.completeNext())
        assertFalse(backend.dispatched.last().willContinue)
        assertTrue(backend.completeNext())
        assertEquals(0, backend.pendingCount())
    }

    @Test
    fun `默认点击时长位于85到100ms区间防止30fps单帧吞点击`() {
        val backend = FakeGestureBackend()
        val injector = AccessibilityGestureInjector(backend)

        assertTrue(AccessibilityGestureInjector.DEFAULT_CLICK_MS in 85L..100L)
        assertTrue(injector.click(1165, 257))
        assertEquals(1, backend.clicks.size)
        assertEquals(Triple(1165, 257, AccessibilityGestureInjector.DEFAULT_CLICK_MS), backend.clicks.single())
    }

    @Test
    fun `touchMove去重仅保留最新点位且click前自动清理残留活跃笔画`() {
        val backend = FakeGestureBackend()
        val injector = AccessibilityGestureInjector(backend)

        assertTrue(injector.touchDown(0, 100, 100))
        assertTrue(injector.touchMove(0, 120, 130))
        assertTrue(injector.touchMove(0, 180, 210))
        assertTrue(backend.completeNext())

        val moved = backend.dispatched.last()
        assertTrue(moved.willContinue)
        assertEquals(180f, moved.toX, 0.01f)
        assertEquals(210f, moved.toY, 0.01f)

        assertTrue(injector.click(1165, 257))
        assertEquals(1, backend.fireAndForget.size)
        assertFalse(backend.fireAndForget.single().willContinue)
    }
}
