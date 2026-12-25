package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.runner.MaaNativeHelpers
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** 验证 [MaaRunner] 对 `controller` 句柄的读写锁屏障，防止并发 `saveCachedImage` 与 `releaseController` 产生 UAF。 */
class MaaRunnerControllerLockTest {

    private val dummyController = Pointer(0x70AAUL.toLong())

    @Before
    fun setUp() {
        mockkObject(MaaNativeHelpers)
    }

    @After
    fun tearDown() {
        unmockkObject(MaaNativeHelpers)
    }

    @Test
    fun releaseControllerWaitsForInFlightSaveCachedImageAndClearsHandleBeforeDestroy() {
        val enteredRead = CountDownLatch(1)
        val allowReadFinish = CountDownLatch(1)
        val destroyStarted = AtomicBoolean(false)
        val controllerFieldDuringDestroy = AtomicReference<Any?>("UNSET")
        val saveCalls = AtomicInteger(0)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            frameworkLibraryProvider = { lib },
        )
        val controllerField = MaaRunner::class.java.getDeclaredField("controller").apply { isAccessible = true }
        controllerField.set(runner, dummyController)

        every { MaaNativeHelpers.saveCachedImage(lib, dummyController, any(), any()) } answers {
            saveCalls.incrementAndGet()
            enteredRead.countDown()
            assertTrue("saveCachedImage should be released by test", allowReadFinish.await(5, TimeUnit.SECONDS))
            true
        }
        every { lib.MaaControllerDestroy(dummyController) } answers {
            destroyStarted.set(true)
            controllerFieldDuringDestroy.set(controllerField.get(runner))
        }

        val saveResult = AtomicBoolean(false)
        val readerThread = Thread {
            saveResult.set(runner.saveCachedImage("/tmp/frame.png"))
        }.apply { start() }

        assertTrue("reader should enter saveCachedImage", enteredRead.await(5, TimeUnit.SECONDS))

        val destroyerFinished = CountDownLatch(1)
        val destroyerThread = Thread {
            runner.releaseControllerForTest(lib)
            destroyerFinished.countDown()
        }.apply { start() }

        // 在途 saveCachedImage 持有读锁期间，releaseController 必须阻塞，绝不能先销毁句柄
        assertFalse("destroy must wait for in-flight saveCachedImage", destroyerFinished.await(150, TimeUnit.MILLISECONDS))
        assertFalse("MaaControllerDestroy must not run while saveCachedImage holds read lock", destroyStarted.get())

        allowReadFinish.countDown()
        readerThread.join(5_000)
        destroyerThread.join(5_000)

        assertTrue(saveResult.get())
        assertTrue(destroyStarted.get())
        assertNull("releaseController 必须先置空 controller 再调用 destroyController", controllerFieldDuringDestroy.get())
        assertEquals(1, saveCalls.get())

        // 销毁后再次调用 saveCachedImage 必须直接返回 false 且不再触碰已销毁句柄
        assertFalse(runner.saveCachedImage("/tmp/after_destroy.png"))
        assertEquals(1, saveCalls.get())
    }

    @Test
    fun concurrentSaveCachedImageNeverObservesDestroyedController() {
        val destroyed = AtomicBoolean(false)
        val uafDetected = AtomicBoolean(false)
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            frameworkLibraryProvider = { lib },
        )
        val controllerField = MaaRunner::class.java.getDeclaredField("controller").apply { isAccessible = true }
        controllerField.set(runner, dummyController)

        every { MaaNativeHelpers.saveCachedImage(lib, dummyController, any(), any()) } answers {
            if (destroyed.get()) uafDetected.set(true)
            Thread.yield()
            if (destroyed.get()) uafDetected.set(true)
            true
        }
        every { lib.MaaControllerDestroy(dummyController) } answers {
            destroyed.set(true)
        }

        val startLatch = CountDownLatch(1)
        val readers = List(4) { idx ->
            Thread {
                startLatch.await(5, TimeUnit.SECONDS)
                repeat(200) {
                    runner.saveCachedImage("/tmp/stress_$idx.png")
                }
            }.apply { start() }
        }
        val destroyer = Thread {
            startLatch.await(5, TimeUnit.SECONDS)
            Thread.sleep(5)
            runner.releaseControllerForTest(lib)
        }.apply { start() }

        startLatch.countDown()
        readers.forEach { it.join(5_000) }
        destroyer.join(5_000)

        assertTrue(destroyed.get())
        assertFalse("并发 saveCachedImage 绝不可触碰已销毁的 controller 句柄", uafDetected.get())
    }
}
