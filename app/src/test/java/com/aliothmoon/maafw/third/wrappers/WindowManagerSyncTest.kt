package com.aliothmoon.maafw.third.wrappers

import android.os.IBinder
import android.os.IInterface
import com.aliothmoon.maafw.third.Ln
import io.mockk.every
import io.mockk.just
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class WindowManagerSyncTest {

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
        every { Ln.e(any(), any()) } just runs
    }

    @After
    fun tearDown() {
        unmockkStatic(Ln::class)
    }

    class FakeBooleanSyncIWindowManager : IInterface {
        val calls = mutableListOf<Boolean>()
        override fun asBinder(): IBinder? = null

        @Suppress("unused")
        fun syncInputTransactions(waitForAnimations: Boolean) {
            calls += waitForAnimations
        }
    }

    class FakeNoArgSyncIWindowManager : IInterface {
        var calls = 0
        override fun asBinder(): IBinder? = null

        @Suppress("unused")
        fun syncInputTransactions() {
            calls++
        }
    }

    class FakeMissingMethodIWindowManager : IInterface {
        override fun asBinder(): IBinder? = null
    }

    class FakeThrowingSyncIWindowManager : IInterface {
        override fun asBinder(): IBinder? = null

        @Suppress("unused")
        fun syncInputTransactions(waitForAnimations: Boolean) {
            throw SecurityException("denied on custom ROM")
        }
    }

    @Test
    fun syncInputTransactions_invokesBooleanSignatureWithFalse() {
        val stub = FakeBooleanSyncIWindowManager()
        val wm = WindowManager(stub)

        assertTrue(wm.syncInputTransactions())
        assertTrue(wm.syncInputTransactions())
        assertEquals(listOf(false, false), stub.calls)
    }

    @Test
    fun syncInputTransactions_fallsBackToNoArgSignature() {
        val stub = FakeNoArgSyncIWindowManager()
        val wm = WindowManager(stub)

        assertTrue(wm.syncInputTransactions())
        assertEquals(1, stub.calls)
    }

    @Test
    fun syncInputTransactions_degradesSafelyWhenMethodMissingOrDenied() {
        assertFalse(WindowManager(FakeMissingMethodIWindowManager()).syncInputTransactions())
        assertFalse(WindowManager(FakeThrowingSyncIWindowManager()).syncInputTransactions())
        assertFalse(WindowManager(null).syncInputTransactions())
    }
}
