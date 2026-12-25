package com.aliothmoon.maafw.third.wrappers

import android.view.InputEvent
import com.aliothmoon.maafw.third.Ln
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
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 核验 InputManager.injectInputEvent 对 INJECT_EVENTS SecurityException 与普通 DROPPED 的结构化归因计数，
 * 确保权限拒绝绝不被静默吞成普通 false。
 */
class InputManagerDiagnosticsTest {

    private class FakeNativeInputManager {
        var mode: String = "ok"

        @Suppress("unused")
        fun injectInputEvent(event: InputEvent?, injectMode: Int): Boolean = when (mode) {
            "ok" -> true
            "drop" -> false
            "inject_events_denied" -> throw SecurityException(
                "Injecting to another application requires INJECT_EVENTS permission",
            )
            "other_sec" -> throw SecurityException("denied by rom guard")
            else -> false
        }
    }

    private lateinit var wrapper: InputManager
    private lateinit var fakeTarget: FakeNativeInputManager
    private val injectMethod = FakeNativeInputManager::class.java.getMethod(
        "injectInputEvent",
        InputEvent::class.java,
        Int::class.javaPrimitiveType,
    )

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.e(any<String>()) } just runs
        every { Ln.e(any<String>(), any()) } just runs
        fakeTarget = FakeNativeInputManager()
        wrapper = InputManager(null)
        wrapper.resetDiagnosticsForTest()
    }

    @After
    fun tearDown() {
        unmockkStatic(Ln::class)
    }

    @Test
    fun `SecurityException INJECT_EVENTS increments security counter, records exact reason, and logs`() {
        fakeTarget.mode = "inject_events_denied"
        val event = mockk<InputEvent>(relaxed = true)

        assertFalse(wrapper.invokeInject(fakeTarget, injectMethod, event, InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH))
        assertEquals(InputManager.InjectionFailureKind.SECURITY_EXCEPTION, wrapper.lastFailureKind)
        assertEquals("SECURITY_EXCEPTION_INJECT_EVENTS", wrapper.lastFailureReason)
        assertEquals(1L, wrapper.securityExceptionCount)
        assertEquals(0L, wrapper.injectDropCount)
        assertEquals(1, wrapper.consecutiveFailureCount)
        verify(atLeast = 1) { Ln.e(match<String> { it.contains("SECURITY_EXCEPTION_INJECT_EVENTS") }) }
    }

    @Test
    fun `dispatcher drop and subsequent success preserve cumulative counters while clearing consecutive failure`() {
        val event = mockk<InputEvent>(relaxed = true)

        fakeTarget.mode = "drop"
        assertFalse(wrapper.invokeInject(fakeTarget, injectMethod, event, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC))
        assertEquals(InputManager.InjectionFailureKind.DISPATCHER_DROPPED, wrapper.lastFailureKind)
        assertEquals("DISPATCHER_DROPPED", wrapper.lastFailureReason)
        assertEquals(1L, wrapper.injectDropCount)
        assertEquals(1, wrapper.consecutiveFailureCount)

        fakeTarget.mode = "other_sec"
        assertFalse(wrapper.invokeInject(fakeTarget, injectMethod, event, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC))
        assertEquals(InputManager.InjectionFailureKind.SECURITY_EXCEPTION, wrapper.lastFailureKind)
        assertTrue(wrapper.lastFailureReason.startsWith("SECURITY_EXCEPTION:SecurityException:"))
        assertEquals(1L, wrapper.securityExceptionCount)
        assertEquals(2, wrapper.consecutiveFailureCount)

        fakeTarget.mode = "ok"
        assertTrue(wrapper.invokeInject(fakeTarget, injectMethod, event, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC))
        assertEquals(InputManager.InjectionFailureKind.NONE, wrapper.lastFailureKind)
        assertNull(wrapper.lastFailureReason)
        assertEquals(0, wrapper.consecutiveFailureCount)
        assertEquals(1L, wrapper.injectDropCount)
        assertEquals(1L, wrapper.securityExceptionCount)
    }

    @Test
    fun `invokeInject with recordTelemetry false isolates internal recovery drops and exceptions`() {
        val event = mockk<InputEvent>(relaxed = true)

        fakeTarget.mode = "drop"
        assertFalse(
            wrapper.invokeInject(
                fakeTarget,
                injectMethod,
                event,
                InputManager.INJECT_INPUT_EVENT_MODE_ASYNC,
                false,
            ),
        )
        fakeTarget.mode = "other_sec"
        assertFalse(
            wrapper.invokeInject(
                fakeTarget,
                injectMethod,
                event,
                InputManager.INJECT_INPUT_EVENT_MODE_ASYNC,
                false,
            ),
        )
        assertEquals(InputManager.InjectionFailureKind.NONE, wrapper.lastFailureKind)
        assertNull(wrapper.lastFailureReason)
        assertEquals(0, wrapper.consecutiveFailureCount)
        assertEquals(0L, wrapper.injectDropCount)
        assertEquals(0L, wrapper.securityExceptionCount)
    }
}
