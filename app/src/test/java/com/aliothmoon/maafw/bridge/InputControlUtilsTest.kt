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
        every { Ln.w(any<String>()) } just runs
        every { Ln.w(any<String>(), any()) } just runs

        InputControlUtils.manager = inputManager
        InputControlUtils.displayBridge = object : InputControlUtils.DisplayBridge {
            override fun setDisplayId(event: InputEvent, displayId: Int): Boolean = displayIdAssigned
            override fun isDisplayPresent(displayId: Int): Boolean = displayPresent
            override fun displaySnapshot(displayId: Int): String = " displays=[0,2]"
            override fun eventDisplayIdForLog(event: InputEvent): String = "2"
        }
        InputControlUtils.setTouchCallback(callback)
    }

    @After
    fun tearDown() {
        InputControlUtils.manager = null
        InputControlUtils.displayBridge = InputControlUtils.DEFAULT_DISPLAY_BRIDGE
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
}
