package com.aliothmoon.maafw.bridge

import android.os.SystemClock
import android.view.InputEvent
import android.view.MotionEvent
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.InputManager
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 回归验证：内置虚拟屏预览触控圆点仅在 injectInputEvent 确认 DELIVERED 后才回调，
 * DROPPED 或 FAILED 时绝不画出“已点击”假圆点。
 */
class InputControlUtilsTest {

    private lateinit var inputManager: InputManager
    private lateinit var callback: ITouchEventCallback
    private var displayIdAssigned = true
    private var displayPresent = true

    @Before
    fun setUp() {
        inputManager = mockk(relaxed = true)
        callback = mockk(relaxed = true)
        displayIdAssigned = true
        displayPresent = true

        mockkStatic(Ln::class, SystemClock::class)
        every { SystemClock.elapsedRealtimeNanos() } returns 1_000_000L
        every { SystemClock.uptimeMillis() } returns 5_000L
        every { SystemClock.sleep(any()) } just runs
        every { Ln.i(any<String>()) } just runs
        every { Ln.w(any<String>()) } just runs
        every { Ln.w(any<String>(), any()) } just runs

        InputControlUtils.manager = inputManager
        InputControlUtils.displayBridge = object : InputControlUtils.DisplayBridge {
            override fun setDisplayId(event: InputEvent, displayId: Int): Boolean = displayIdAssigned
            override fun isDisplayPresent(displayId: Int): Boolean = displayPresent
            override fun displaySnapshot(displayId: Int): String = " displays=[0,2]"
            override fun eventDisplayIdForLog(event: InputEvent): String = "2"
        }
        InputControlUtils.eventFactory = InputControlUtils.EventFactory { _, _, action, _, _, coords ->
            mockk(relaxed = true) {
                every { getX(any()) } returns coords[0].x
                every { getY(any()) } returns coords[0].y
                every { actionMasked } returns (action and MotionEvent.ACTION_MASK)
                every { getPointerId(any()) } returns 0
            }
        }
        DriverClass.resetForTest()
        InputControlUtils.setTouchCallback(callback)
    }

    @After
    fun tearDown() {
        DriverClass.resetForTest()
        InputControlUtils.manager = null
        InputControlUtils.displayBridge = InputControlUtils.DEFAULT_DISPLAY_BRIDGE
        InputControlUtils.eventFactory = InputControlUtils.DEFAULT_EVENT_FACTORY
        InputControlUtils.setTouchCallback(null)
        unmockkStatic(Ln::class, SystemClock::class)
    }

    private fun fakeEvent(x: Float = 1165f, y: Float = 257f): MotionEvent = mockk(relaxed = true) {
        every { getX(0) } returns x
        every { getY(0) } returns y
        every { actionMasked } returns MotionEvent.ACTION_DOWN
        every { getPointerId(0) } returns 0
    }

    @Test
    fun `injectInputEvent返回true时返回DELIVERED并回调触控预览圆点`() {
        every { inputManager.injectInputEvent(any(), any()) } returns true
        val event = fakeEvent()
        val pointers = listOf(TouchPointerSequence.Pointer(0, 1165f, 257f, 0))

        val result = InputControlUtils.inject(
            event,
            pointers,
            2,
            InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH,
            0,
        )

        assertEquals(InputControlUtils.TouchResult.DELIVERED, result)
        verify(exactly = 1) { callback.onCallback(1165, 257, MotionEvent.ACTION_DOWN, 0) }
        verify(exactly = 1) { event.recycle() }
    }

    @Test
    fun `injectInputEvent返回false且display存活时返回DROPPED且绝不画假圆点`() {
        every { inputManager.injectInputEvent(any(), any()) } returns false
        displayPresent = true
        val event = fakeEvent()
        val pointers = listOf(TouchPointerSequence.Pointer(0, 1165f, 257f, 0))

        val result = InputControlUtils.inject(
            event,
            pointers,
            2,
            InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH,
            0,
        )

        assertEquals(InputControlUtils.TouchResult.DROPPED, result)
        verify(exactly = 0) { callback.onCallback(any(), any(), any(), any()) }
        verify(exactly = 1) { event.recycle() }
    }

    @Test
    fun `injectInputEvent返回false且display已回收时返回FAILED且绝不画假圆点`() {
        every { inputManager.injectInputEvent(any(), any()) } returns false
        displayPresent = false
        val event = fakeEvent()
        val pointers = listOf(TouchPointerSequence.Pointer(0, 1165f, 257f, 0))

        val result = InputControlUtils.inject(
            event,
            pointers,
            2,
            InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH,
            0,
        )

        assertEquals(InputControlUtils.TouchResult.FAILED, result)
        verify(exactly = 0) { callback.onCallback(any(), any(), any(), any()) }
        verify(exactly = 1) { event.recycle() }
    }

    @Test
    fun `setDisplayId失败时返回FAILED且绝不画假圆点`() {
        displayIdAssigned = false
        val event = fakeEvent()
        val pointers = listOf(TouchPointerSequence.Pointer(0, 1165f, 257f, 0))

        val result = InputControlUtils.inject(
            event,
            pointers,
            2,
            InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH,
            0,
        )

        assertEquals(InputControlUtils.TouchResult.FAILED, result)
        verify(exactly = 0) { inputManager.injectInputEvent(any(), any()) }
        verify(exactly = 0) { callback.onCallback(any(), any(), any(), any()) }
        verify(exactly = 1) { event.recycle() }
    }

    @Test
    fun `twice dropped touchDown returns false and subsequent move and up return false with zero extra injections`() {
        every { inputManager.injectInputEvent(any(), any()) } returns false
        displayPresent = true

        assertFalse(DriverClass.touchDown(500, 300, 0, 2))
        assertFalse(InputControlUtils.hasActiveSlot(0))
        assertFalse(DriverClass.touchMove(600, 300, 0, 2))
        assertFalse(DriverClass.touchUp(600, 300, 0, 2))

        // Only the initial DOWN + 1 retry were injected; MOVE and UP never fabricated success.
        verify(exactly = 2) { inputManager.injectInputEvent(any(), any()) }
        verify(exactly = 0) { Ln.i(match { it.contains("touchUp") }) }
    }

    @Test
    fun `single dropped DOWN followed by delivered retry succeeds and logs touchUp only after inject returns`() {
        val eventsOrder = mutableListOf<String>()
        var call = 0
        every { inputManager.injectInputEvent(any(), any()) } answers {
            call++
            eventsOrder += "inject#$call"
            call != 1 // 1st DOWN dropped, 2nd DOWN + MOVE + UP delivered
        }
        every { Ln.i(any<String>()) } answers {
            val msg = firstArg<String>()
            if (msg.contains("touchUp")) eventsOrder += "log_touchUp"
        }

        assertTrue(DriverClass.touchDown(100, 200, 0, 0)) // PRIMARY displayId == 0
        assertTrue(InputControlUtils.hasActiveSlot(0))
        assertTrue(DriverClass.touchMove(300, 200, 0, 0))
        assertTrue(DriverClass.touchUp(300, 200, 0, 0))
        assertFalse(InputControlUtils.hasActiveSlot(0))

        assertEquals(listOf("inject#1", "inject#2", "inject#3", "inject#4", "log_touchUp"), eventsOrder)
    }

    @Test
    fun `no-slot moveResult and upResult return NOOP instead of DELIVERED while legacy hover and bare up keep compat`() {
        assertEquals(InputControlUtils.TouchResult.NOOP, InputControlUtils.moveResult(10, 20, 0, 2))
        assertEquals(InputControlUtils.TouchResult.NOOP, InputControlUtils.upResult(10, 20, 0, 2))
        assertFalse(InputControlUtils.move(10, 20, 0, 2))
        assertFalse(InputControlUtils.up(10, 20, 0, 2))

        // Without any prior touchDown attempt, DriverClass preserves legacy hover move and bare up compat.
        assertTrue(DriverClass.touchMove(10, 20, 0, 2))
        assertTrue(DriverClass.touchUp(10, 20, 0, 2))
        verify(exactly = 0) { inputManager.injectInputEvent(any(), any()) }
    }

    @Test
    fun `dropped mid-swipe move marks attempt failed does not count move and still lifts active slot on up`() {
        var call = 0
        every { inputManager.injectInputEvent(any(), any()) } answers {
            call++
            call != 2 // 1st DOWN ok, 2nd MOVE dropped, 3rd UP ok
        }
        val upLogs = mutableListOf<String>()
        every { Ln.i(any<String>()) } answers {
            val msg = firstArg<String>()
            if (msg.contains("touchUp")) upLogs += msg
        }

        assertTrue(DriverClass.touchDown(100, 100, 0, 2))
        assertFalse(DriverClass.touchMove(200, 100, 0, 2))
        assertFalse(DriverClass.touchMove(300, 100, 0, 2))
        // UP still lifts the active slot so the finger never sticks, but returns false because swipe failed.
        assertFalse(DriverClass.touchUp(300, 100, 0, 2))
        assertFalse(InputControlUtils.hasActiveSlot(0))
        assertEquals(1, upLogs.size)
        assertTrue("Failed move must not be counted as swipe, log=${upLogs.single()}", upLogs.single().contains("moves=0"))
    }

    @Test
    fun `releaseContact lifts only target automation slot while keeping preview contact alive`() {
        every { inputManager.injectInputEvent(any(), any()) } returns true
        displayPresent = true

        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(100, 100, 0, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(400, 300, 15, 2))
        assertTrue(InputControlUtils.hasActiveSlot(0))
        assertTrue(InputControlUtils.hasActiveSlot(15))

        // 精准抬起 contact=0，contact=15（预览手操）必须保持按住不被取消
        assertTrue(InputControlUtils.releaseContact(0, 2))
        assertFalse(InputControlUtils.hasActiveSlot(0))
        assertTrue(InputControlUtils.hasActiveSlot(15))

        // 幂等：已空槽位再次 releaseContact 直接返回 true
        assertTrue(InputControlUtils.releaseContact(0, 2))

        // 主屏 displayId=0 清理返回真实送达状态并清空槽位
        assertTrue(InputControlUtils.cancelWithResult(0))
        assertFalse(InputControlUtils.hasActiveContacts())
    }

    @Test
    fun `touchUp with zero sentinel preserves last delivered move coordinates`() {
        every { inputManager.injectInputEvent(any(), any()) } returns true
        val upLogs = mutableListOf<String>()
        every { Ln.i(any<String>()) } answers {
            val msg = firstArg<String>()
            if (msg.contains("touchUp")) upLogs += msg
        }

        assertTrue(DriverClass.touchDown(1132, 526, 0, 2))
        assertTrue(DriverClass.touchMove(1218, 336, 0, 2))
        assertTrue(DriverClass.touchUp(0, 0, 0, 2))
        assertFalse(InputControlUtils.hasActiveSlot(0))
        assertEquals(1, upLogs.size)
        assertTrue(
            "touchUp(0,0) sentinel must resolve to last move (1218,336), log=${upLogs.single()}",
            upLogs.single().contains("at=(1218,336)"),
        )
    }

    @Test
    fun `boundary touch events use WAIT_FOR_FINISH and strictly monotonic eventTime under Shizuku multitouch`() {
        val capturedEventTimes = mutableListOf<Long>()
        val capturedModes = mutableListOf<Int>()
        InputControlUtils.eventFactory = InputControlUtils.EventFactory { _, eventTime, action, _, _, coords ->
            capturedEventTimes += eventTime
            mockk(relaxed = true) {
                every { getX(any()) } returns coords[0].x
                every { getY(any()) } returns coords[0].y
                every { actionMasked } returns (action and MotionEvent.ACTION_MASK)
                every { getPointerId(any()) } returns 0
            }
        }
        every { inputManager.injectInputEvent(any(), any()) } answers {
            capturedModes += secondArg<Int>()
            true
        }

        // SystemClock.uptimeMillis() 固定返回 5000L，验证同毫秒连续多指事件仍严格递增
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(180, 520, 0, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.moveResult(180, 368, 0, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(760, 320, 1, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.moveResult(820, 320, 1, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.upResult(820, 320, 1, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.upResult(180, 368, 0, 2))

        assertEquals(
            listOf(
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // DOWN c0
                InputManager.INJECT_INPUT_EVENT_MODE_ASYNC,           // MOVE c0
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // POINTER_DOWN c1
                InputManager.INJECT_INPUT_EVENT_MODE_ASYNC,           // MOVE c1
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // POINTER_UP c1
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // UP c0
            ),
            capturedModes,
        )
        for (i in 1 until capturedEventTimes.size) {
            assertTrue(
                "eventTime must strictly increase: prev=${capturedEventTimes[i - 1]}, curr=${capturedEventTimes[i]}",
                capturedEventTimes[i] > capturedEventTimes[i - 1],
            )
        }
    }

    @Test
    fun `duplicate down triggers cancelFirst telemetry and synchronous CANCEL`() {
        val capturedModes = mutableListOf<Int>()
        every { inputManager.injectInputEvent(any(), any()) } answers {
            capturedModes += secondArg<Int>()
            true
        }

        assertEquals(0L, InputControlUtils.getCancelFirstCount())
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(180, 520, 0, 2))
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(180, 520, 0, 2))

        assertEquals(1L, InputControlUtils.getCancelFirstCount())
        assertEquals(
            listOf(
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // 1st DOWN
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // CANCEL
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, // 2nd DOWN
            ),
            capturedModes,
        )
        verify(atLeast = 1) { Ln.w(match<String> { it.contains("cancelFirst") }) }
    }

    @Test
    fun `bench21 stream reset pads 0ms contact0-up to contact1-down but skips elapsed and concurrent multitouch`() {
        var nowMs = 10_000L
        val sleeps = mutableListOf<Long>()
        every { SystemClock.uptimeMillis() } answers { nowMs }
        every { SystemClock.sleep(any()) } answers {
            val ms = firstArg<Long>()
            sleeps += ms
            nowMs += ms
        }
        every { inputManager.injectInputEvent(any(), any()) } returns true

        // 1. 并发多指（contact=0 按住时按下 contact=1）：ACTION_POINTER_DOWN 必须 0ms 瞬发
        assertTrue(DriverClass.touchDown(180, 520, 0, 2))
        assertTrue(DriverClass.touchDown(760, 320, 1, 2))
        assertTrue(DriverClass.touchUp(760, 320, 1, 2))
        // contact=0 仍在按住，整条手势流尚未结束
        assertEquals(-1L, InputControlUtils.getMillisSinceStreamEnd(2))
        assertTrue("Concurrent multitouch must not sleep, sleeps=$sleeps", sleeps.isEmpty())

        // 2. 抬起最后手指 contact=0 结束整条手势流，0ms 后紧接 contact=1 划镜头：自动补齐 50ms
        assertTrue(DriverClass.touchUp(180, 520, 0, 2))
        assertEquals(0L, InputControlUtils.getMillisSinceStreamEnd(2))
        assertEquals(-1L, InputControlUtils.getMillisSinceStreamEnd(0)) // 跨屏隔离

        assertTrue(DriverClass.touchDown(760, 320, 1, 2))
        assertEquals(listOf(50L), sleeps)
        assertTrue(DriverClass.touchUp(820, 320, 1, 2))

        // 3. 间隔 508ms 后再划镜头：已超过 50ms，补睡严格为 0ms
        nowMs += 508L
        sleeps.clear()
        assertTrue(DriverClass.touchDown(760, 320, 1, 2))
        assertTrue("Elapsed >=50ms must not add extra sleep, sleeps=$sleeps", sleeps.isEmpty())
        assertTrue(DriverClass.touchUp(820, 320, 1, 2))

        // 4. 多屏交替结束手势互不覆写：displayId=0 结束流不能抹掉 displayId=2 的结束时刻
        nowMs += 10L
        assertTrue(DriverClass.touchDown(100, 100, 0, 0))
        assertTrue(DriverClass.touchUp(100, 100, 0, 0))
        assertEquals(10L, InputControlUtils.getMillisSinceStreamEndIfIdle(2))
        assertEquals(0L, InputControlUtils.getMillisSinceStreamEndIfIdle(0))

        // 5. cancelWithResult 也必须更新该屏流结束时刻
        nowMs += 100L
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(200, 200, 0, 2))
        assertEquals(-1L, InputControlUtils.getMillisSinceStreamEndIfIdle(2))
        assertTrue(InputControlUtils.cancelWithResult(2))
        assertEquals(0L, InputControlUtils.getMillisSinceStreamEndIfIdle(2))

        // 6. 补睡期间若触发 abortPendingAutomationAttempts()，醒来立即中止，不注入且不泄露触点
        sleeps.clear()
        every { SystemClock.sleep(any()) } answers {
            val ms = firstArg<Long>()
            sleeps += ms
            nowMs += ms
            DriverClass.abortPendingAutomationAttempts()
        }
        assertFalse(DriverClass.touchDown(760, 320, 1, 2))
        assertEquals(listOf(50L), sleeps)
        assertFalse(InputControlUtils.hasActiveContacts())
    }

    @Test
    fun `low fps 12fps only pads missing 70ms after 50ms upstream wait without double sleep`() {
        var nowMs = 20_000L
        val sleeps = mutableListOf<Long>()
        every { SystemClock.uptimeMillis() } answers { nowMs }
        every { SystemClock.sleep(any()) } answers {
            val ms = firstArg<Long>()
            sleeps += ms
            nowMs += ms
        }
        every { inputManager.injectInputEvent(any(), any()) } returns true
        mockkStatic(com.aliothmoon.maafw.remote.internal.GameFpsMonitor::class)
        try {
            every { com.aliothmoon.maafw.remote.internal.GameFpsMonitor.currentFps() } returns 12f
            assertTrue(DriverClass.touchDown(180, 520, 0, 2))
            nowMs += 180L // 避免 touchUp 触发 TapHoldPolicy.padMs 干扰 sleeps 记录
            assertTrue(DriverClass.touchUp(180, 520, 0, 2))
            sleeps.clear()

            // 模拟上游 C++ TouchGuard 已经等待了 50ms：Android 侧 12 FPS (120ms) 仅补剩余 70ms
            nowMs += 50L
            assertTrue(DriverClass.touchDown(760, 320, 1, 2))
            assertEquals(listOf(70L), sleeps)
            nowMs += 180L
            assertTrue(DriverClass.touchUp(820, 320, 1, 2))
        } finally {
            unmockkStatic(com.aliothmoon.maafw.remote.internal.GameFpsMonitor::class)
        }
    }

    @Test
    fun `slots are strictly isolated per displayId and onVirtualDisplayReset never clears Display 0`() {
        every { inputManager.injectInputEvent(any(), any()) } returns true

        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(100, 100, 0, 2))
        assertTrue(InputControlUtils.hasActiveContacts(2))
        assertTrue(InputControlUtils.hasActiveSlot(2, 0))
        assertFalse(InputControlUtils.hasActiveContacts(0))
        assertFalse(InputControlUtils.hasActiveContacts())
        assertFalse(InputControlUtils.hasActiveSlot(0, 0))

        // Display #0 独立按下同一 contact=0 互不触发 cancelFirst，互不覆盖
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(200, 200, 0, 0))
        assertEquals(0L, InputControlUtils.getCancelFirstCount())
        assertTrue(InputControlUtils.hasActiveContacts(0))
        assertTrue(InputControlUtils.hasActiveContacts(2))

        // 释放虚拟屏 2 只清屏 2 的槽位与状态，绝不影响主屏 0
        InputControlUtils.onVirtualDisplayReset(2)
        assertFalse(InputControlUtils.hasActiveContacts(2))
        assertTrue(InputControlUtils.hasActiveContacts(0))
        assertTrue(InputControlUtils.hasActiveSlot(0, 0))

        assertTrue(InputControlUtils.cancelWithResult(0))
        assertFalse(InputControlUtils.hasActiveContacts(0))
        assertFalse(InputControlUtils.hasAnyActiveContacts())
    }

    @Test
    fun `Android 14+ InputVerifier stuck pointer recovers via FLAG_CANCELED cancel and retry on virtual display`() {
        InputControlUtils.sdkIntProvider = InputControlUtils.SdkIntProvider { 34 }
        InputControlUtils.stuckPointerQuery = InputControlUtils.StuckPointerQuery { emptyList() }
        val recorded = mutableListOf<Triple<Int, Int, Int>>() // (actionMasked, flags, mode)
        InputControlUtils.eventFactory = object : InputControlUtils.EventFactory {
            override fun obtain(
                downTime: Long,
                eventTime: Long,
                action: Int,
                pointerCount: Int,
                props: Array<MotionEvent.PointerProperties>,
                coords: Array<MotionEvent.PointerCoords>,
            ): MotionEvent = obtain(downTime, eventTime, action, pointerCount, props, coords, 0)

            override fun obtain(
                downTime: Long,
                eventTime: Long,
                action: Int,
                pointerCount: Int,
                props: Array<MotionEvent.PointerProperties>,
                coords: Array<MotionEvent.PointerCoords>,
                flags: Int,
            ): MotionEvent = mockk(relaxed = true) {
                every { getX(any()) } returns coords[0].x
                every { getY(any()) } returns coords[0].y
                every { actionMasked } returns (action and MotionEvent.ACTION_MASK)
                every { getPointerId(any()) } returns props[0].id
                every { getFlags() } returns flags
            }
        }
        var call = 0
        every { inputManager.injectInputEvent(any(), any()) } answers {
            val ev = firstArg<MotionEvent>()
            val mode = secondArg<Int>()
            recorded += Triple(ev.actionMasked, ev.flags, mode)
            call++
            call != 1 // 首次 DOWN 因卡死指针返回 false，随后重试 DOWN 成功
        }
        every { inputManager.injectInputEventWithoutTelemetry(any(), any()) } answers {
            val ev = firstArg<MotionEvent>()
            val mode = secondArg<Int>()
            recorded += Triple(ev.actionMasked, ev.flags, mode)
            true
        }
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_DISPATCHER_DROPPED

        InputControlUtils.resetDisplayDiagnostics(5)
        assertEquals(InputControlUtils.TouchResult.DELIVERED, InputControlUtils.down(320, 480, 0, 5))
        assertTrue(InputControlUtils.hasActiveSlot(5, 0))
        assertFalse(InputControlUtils.hasActiveContacts(0))
        assertEquals(0, InputControlUtils.getConsecutiveDirectFailures())

        assertEquals(
            listOf(
                Triple(MotionEvent.ACTION_DOWN, 0, InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH),
                Triple(MotionEvent.ACTION_CANCEL, TouchInjectionSession.FLAG_CANCELED, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC),
                Triple(MotionEvent.ACTION_DOWN, 0, InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH),
            ),
            recorded,
        )
        val diag = InputControlUtils.consumeDisplayDiagnostics(5)
        assertTrue(diag.recovered)
        assertEquals("cancel_single", diag.recoveryKind)
    }

    @Test
    fun `Android 14+ failed internal recovery CANCEL never inflates consecutiveDirectFailures`() {
        InputControlUtils.sdkIntProvider = InputControlUtils.SdkIntProvider { 34 }
        InputControlUtils.stuckPointerQuery = InputControlUtils.StuckPointerQuery { emptyList() }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.injectInputEventWithoutTelemetry(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_DISPATCHER_DROPPED

        assertEquals(InputControlUtils.TouchResult.DROPPED, InputControlUtils.down(100, 100, 0, 5))
        // 内部自愈探测 CANCEL 失败不计入连续丢弃计数，确保单次点击不会被误判为连续 2 次失败
        assertEquals(1, InputControlUtils.getConsecutiveDirectFailures())
        assertEquals(1L, InputControlUtils.getDiagnostics().injectDropCount)
    }
}
