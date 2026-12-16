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
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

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
        val calls: MutableList<Boolean> = Collections.synchronizedList(mutableListOf())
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

    @Test
    fun syncInputTransactions_isThreadSafeUnderConcurrentFirstProbe() {
        val stub = FakeBooleanSyncIWindowManager()
        val wm = WindowManager(stub)
        val threadCount = 8
        val ready = CountDownLatch(threadCount)
        val start = CountDownLatch(1)
        val successCount = AtomicInteger(0)

        val workers = (1..threadCount).map {
            Thread {
                ready.countDown()
                if (start.await(5, TimeUnit.SECONDS) && wm.syncInputTransactions()) {
                    successCount.incrementAndGet()
                }
            }.apply { start() }
        }

        assertTrue(ready.await(5, TimeUnit.SECONDS))
        start.countDown()
        workers.forEach { it.join(5_000) }
        assertTrue(workers.none { it.isAlive })
        assertEquals(threadCount, successCount.get())
        assertEquals(threadCount, stub.calls.size)
        assertTrue(stub.calls.all { !it })
    }
}
