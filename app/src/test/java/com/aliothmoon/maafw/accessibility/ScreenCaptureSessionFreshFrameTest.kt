package com.aliothmoon.maafw.accessibility

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Astra `NEW-01` 回归单测（纯 JVM 确定性时钟注入，无真实 `Thread.sleep`）：
 * - 统一单调时钟基准，缓存超 `maxAge` 后严格跳过旧缓存对象/序号并等待真正新帧；
 * - 与墙上时钟（`System.currentTimeMillis()`）大偏移完全解耦，负 age / 未来时间戳绝不误判新鲜；
 * - 等待超时与中断边界不死等、不回退返回过期旧帧，且并发按需导出计数无泄漏。
 */
class ScreenCaptureSessionFreshFrameTest {

    @Before
    fun setUp() {
        ScreenCaptureSession.resetFrameStateForTest()
    }

    @After
    fun tearDown() {
        ScreenCaptureSession.resetFrameStateForTest()
        // 清理可能由中断用例设置的中断标记，避免影响同线程后续用例
        Thread.interrupted()
    }

    @Test
    fun `初始帧缓存未过期时直接复用，推进单调时钟超 maxAge 后拒收旧帧并等待拿到新帧`() {
        var monoNowMs = 10_000L
        val clock = { monoNowMs }
        val firstWaitSteps = mutableListOf<Long>()

        val frame1 = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = ScreenCaptureSession.FRAME_WAIT_TIMEOUT_MS,
            maxAgeMs = ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS,
            clockMs = clock,
            sleepMs = { step ->
                firstWaitSteps += step
                assertTrue("按需等待期间应临时激活 BGR 导出", ScreenCaptureSession.isBgrExportActive())
                monoNowMs += step
                ScreenCaptureSession.recordAvailableFrame(
                    width = 2,
                    height = 1,
                    clockMs = clock,
                ) { byteArrayOf(0x11, 0x22, 0x33, 0x44, 0x55, 0x66) }
            },
        )

        assertNotNull(frame1)
        assertEquals(listOf(ScreenCaptureSession.FRAME_POLL_MS), firstWaitSteps)
        assertEquals(10_016L, frame1!!.timestampMs)
        assertTrue(ScreenCaptureSession.hasFrame())
        assertFalse("等待结束后应自动关闭按需 BGR 导出", ScreenCaptureSession.isBgrExportActive())

        // 恰好达到 maxAgeMs 边界（age == 500ms）时直接复用缓存，不进入等待
        monoNowMs = frame1.timestampMs + ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS
        var unexpectedWaitCalls = 0
        val cachedHit = ScreenCaptureSession.freshBgrFrame(
            clockMs = clock,
            sleepMs = { unexpectedWaitCalls++ },
        )
        assertSame(frame1, cachedHit)
        assertEquals(0, unexpectedWaitCalls)

        // 再推进 1ms（age == 501ms > maxAgeMs）过期：首轮无新帧绝不能返回旧 frame1，二轮新帧到达后返回 frame2
        monoNowMs += 1L
        val refreshSteps = mutableListOf<Long>()
        val frame2 = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = ScreenCaptureSession.FRAME_WAIT_TIMEOUT_MS,
            maxAgeMs = ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS,
            clockMs = clock,
            sleepMs = { step ->
                refreshSteps += step
                monoNowMs += step
                if (refreshSteps.size == 2) {
                    ScreenCaptureSession.recordAvailableFrame(
                        width = 2,
                        height = 1,
                        clockMs = clock,
                    ) { byteArrayOf(0x77, 0x66, 0x55, 0x44, 0x33, 0x22) }
                }
            },
        )

        assertNotNull(frame2)
        assertNotSame(frame1, frame2)
        assertEquals(0x77.toByte(), frame2!!.bgr24[0])
        assertEquals(listOf(16L, 16L), refreshSteps)
        assertEquals(10_549L, frame2.timestampMs)
        assertFalse(ScreenCaptureSession.isBgrExportActive())
    }

    @Test
    fun `单调时钟与墙上时钟大偏移完全解耦，未来时间戳异常帧绝不误判为新鲜缓存`() {
        val wallClockNowMs = System.currentTimeMillis()
        var monoNowMs = 5_000L
        assertTrue(
            "模拟开机单调时间应远小于当前墙上时钟（大偏移前置条件）",
            wallClockNowMs - monoNowMs > 1_000_000_000_000L,
        )
        val monoClock = { monoNowMs }

        // 1. 正常写帧与读帧统一落在单调时钟域，不混入 System.currentTimeMillis()
        ScreenCaptureSession.setBgrExportEnabled(true)
        ScreenCaptureSession.recordAvailableFrame(
            width = 1,
            height = 1,
            clockMs = monoClock,
        ) { byteArrayOf(1, 2, 3) }
        ScreenCaptureSession.setBgrExportEnabled(false)

        // 注意：关闭显式开关会清空缓存，这里重新仅用单次按需导出获取单调帧
        val initialFrame = ScreenCaptureSession.freshBgrFrame(
            clockMs = monoClock,
            sleepMs = { step ->
                monoNowMs += step
                ScreenCaptureSession.recordAvailableFrame(
                    width = 1,
                    height = 1,
                    clockMs = monoClock,
                ) { byteArrayOf(10, 20, 30) }
            },
        )
        assertNotNull(initialFrame)
        assertEquals(5_016L, initialFrame!!.timestampMs)

        // 推进单调时钟超 maxAge 后严格过期并拿到新帧
        monoNowMs += ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS + 1L
        val refreshed = ScreenCaptureSession.freshBgrFrame(
            clockMs = monoClock,
            sleepMs = { step ->
                monoNowMs += step
                ScreenCaptureSession.recordAvailableFrame(
                    width = 1,
                    height = 1,
                    clockMs = monoClock,
                ) { byteArrayOf(40, 50, 60) }
            },
        )
        assertNotNull(refreshed)
        assertNotSame(initialFrame, refreshed)
        assertEquals(40.toByte(), refreshed!!.bgr24[0])

        // 2. 反向防御：即使缓存中存在墙上时钟大偏移写入的未来时间戳（now - timestampMs ≈ -1.8e12），
        // 下界 age in 0..maxAgeMs 也绝不将其误判为新鲜帧
        ScreenCaptureSession.resetFrameStateForTest()
        ScreenCaptureSession.setBgrExportEnabled(true)
        ScreenCaptureSession.recordAvailableFrame(
            width = 1,
            height = 1,
            clockMs = { wallClockNowMs },
        ) { byteArrayOf(0x01, 0x02, 0x03) }
        val wallClockFrame = ScreenCaptureSession.latestFrame()
        assertNotNull(wallClockFrame)
        assertEquals(wallClockNowMs, wallClockFrame!!.timestampMs)

        val steps = mutableListOf<Long>()
        val recoveredFrame = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = 100L,
            maxAgeMs = 500L,
            clockMs = monoClock,
            sleepMs = { step ->
                steps += step
                monoNowMs += step
                if (steps.size == 1) {
                    ScreenCaptureSession.recordAvailableFrame(
                        width = 1,
                        height = 1,
                        clockMs = monoClock,
                    ) { byteArrayOf(0x09, 0x08, 0x07) }
                }
            },
        )
        assertNotNull(recoveredFrame)
        assertNotSame(wallClockFrame, recoveredFrame)
        assertEquals(0x09.toByte(), recoveredFrame!!.bgr24[0])
        assertEquals(monoNowMs, recoveredFrame.timestampMs)
        assertEquals(1, steps.size)
    }

    @Test
    fun `等待超时边界不死等且绝不回退返回过期旧帧，末次边界到达新帧仍可捕获`() {
        var monoNowMs = 2_000L
        val clock = { monoNowMs }

        // 先缓存一张旧帧
        val staleFrame = ScreenCaptureSession.freshBgrFrame(
            clockMs = clock,
            sleepMs = { step ->
                monoNowMs += step
                ScreenCaptureSession.recordAvailableFrame(
                    width = 1,
                    height = 1,
                    clockMs = clock,
                ) { byteArrayOf(0x0A, 0x0B, 0x0C) }
            },
        )
        assertNotNull(staleFrame)

        // 推进单调时钟使其过期，等待 50ms 期间始终不来新帧
        monoNowMs = staleFrame!!.timestampMs + ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS + 100L
        val startTimeoutAt = monoNowMs
        val timeoutSteps = mutableListOf<Long>()
        val timedOut = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = 50L,
            maxAgeMs = ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS,
            clockMs = clock,
            sleepMs = { step ->
                timeoutSteps += step
                monoNowMs += step
            },
        )
        assertNull("超时无新帧时必须返回 null，绝不能退回过期旧帧", timedOut)
        assertEquals(listOf(16L, 16L, 16L, 2L), timeoutSteps)
        assertEquals(startTimeoutAt + 50L, monoNowMs)
        assertFalse(ScreenCaptureSession.isBgrExportActive())

        // timeoutMs == 0L 边界：不调用 sleepMs 立即返回 null
        var zeroTimeoutSleeps = 0
        val zeroTimedOut = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = 0L,
            maxAgeMs = ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS,
            clockMs = clock,
            sleepMs = { zeroTimeoutSleeps++ },
        )
        assertNull(zeroTimedOut)
        assertEquals(0, zeroTimeoutSleeps)

        // 刚好在最后一次 2ms 步进落到 deadline 时到达的新帧，应在退出前被末次检查捕获
        val boundarySteps = mutableListOf<Long>()
        val boundaryFrame = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = 50L,
            maxAgeMs = ScreenCaptureSession.CACHED_FRAME_MAX_AGE_MS,
            clockMs = clock,
            sleepMs = { step ->
                boundarySteps += step
                monoNowMs += step
                if (boundarySteps.size == 4) {
                    ScreenCaptureSession.recordAvailableFrame(
                        width = 1,
                        height = 1,
                        clockMs = clock,
                    ) { byteArrayOf(0x5A, 0x5B, 0x5C) }
                }
            },
        )
        assertNotNull(boundaryFrame)
        assertNotSame(staleFrame, boundaryFrame)
        assertEquals(listOf(16L, 16L, 16L, 2L), boundarySteps)
        assertEquals(0x5A.toByte(), boundaryFrame!!.bgr24[0])
        assertFalse(ScreenCaptureSession.isBgrExportActive())
    }

    @Test
    fun `连续多轮超 maxAge 抓拍每轮返回全新帧，不会永久卡死首帧`() {
        var monoNowMs = 1_000L
        val clock = { monoNowMs }
        val captured = mutableListOf<ScreenCaptureSession.RawFrame>()

        for (round in 1..4) {
            val frame = ScreenCaptureSession.freshBgrFrame(
                timeoutMs = 100L,
                maxAgeMs = 500L,
                clockMs = clock,
                sleepMs = { step ->
                    monoNowMs += step
                    ScreenCaptureSession.recordAvailableFrame(
                        width = 1,
                        height = 1,
                        clockMs = clock,
                    ) { byteArrayOf(round.toByte(), 0, 0) }
                },
            )
            assertNotNull("第 $round 轮应拿到新帧", frame)
            captured += frame!!
            monoNowMs += 600L
        }

        assertEquals(4, captured.size)
        assertEquals(listOf<Byte>(1, 2, 3, 4), captured.map { it.bgr24[0] })
        for (i in 1 until captured.size) {
            assertNotSame(captured[0], captured[i])
            assertTrue(captured[i].timestampMs > captured[i - 1].timestampMs)
        }
    }

    @Test
    fun `默认关闭导出热路径零像素转换，单调时钟 0ms 正确置位 hasFrame，迟到代次帧被阻断`() {
        val convertCalls = AtomicInteger(0)

        // 单调时钟为 0ms 时仍应把 hasFrame() 置为 true，且未开启导出时不调用 bgrSupplier
        ScreenCaptureSession.recordAvailableFrame(
            width = 4,
            height = 4,
            clockMs = { 0L },
        ) {
            convertCalls.incrementAndGet()
            ByteArray(4 * 4 * 3)
        }
        assertTrue(ScreenCaptureSession.hasFrame())
        assertEquals(0, convertCalls.get())
        assertNull(ScreenCaptureSession.latestFrame())

        // 模拟 stopCapture / 旋转重建后的迟到帧：shouldCommit=false 时绝不污染状态
        ScreenCaptureSession.resetFrameStateForTest()
        ScreenCaptureSession.setBgrExportEnabled(true)
        ScreenCaptureSession.recordAvailableFrame(
            width = 4,
            height = 4,
            clockMs = { 9_000L },
            shouldCommit = { false },
        ) {
            byteArrayOf(1, 2, 3)
        }
        assertFalse(ScreenCaptureSession.hasFrame())
        assertNull(ScreenCaptureSession.latestFrame())
    }

    @Test
    fun `并发按需等待交错退出时引用计数互不踩踏，不会提前关闭导出或永久泄漏开启态`() {
        val clock = { 20_000L }
        val waiter1Entered = CountDownLatch(1)
        val waiter2Entered = CountDownLatch(1)
        val releaseWaiter1 = CountDownLatch(1)
        val waiter1Exited = CountDownLatch(1)
        val releaseWaiter2 = CountDownLatch(1)
        val result1 = AtomicReference<ScreenCaptureSession.RawFrame?>(null)
        val result2 = AtomicReference<ScreenCaptureSession.RawFrame?>(null)
        val error = AtomicReference<Throwable?>(null)

        val t1 = Thread {
            runCatching {
                result1.set(
                    ScreenCaptureSession.freshBgrFrame(
                        timeoutMs = 1_000L,
                        clockMs = clock,
                        sleepMs = {
                            waiter1Entered.countDown()
                            assertTrue(releaseWaiter1.await(5, TimeUnit.SECONDS))
                        },
                    ),
                )
            }.onFailure { error.compareAndSet(null, it) }
            waiter1Exited.countDown()
        }

        val t2 = Thread {
            runCatching {
                result2.set(
                    ScreenCaptureSession.freshBgrFrame(
                        timeoutMs = 1_000L,
                        clockMs = clock,
                        sleepMs = {
                            waiter2Entered.countDown()
                            assertTrue(releaseWaiter2.await(5, TimeUnit.SECONDS))
                        },
                    ),
                )
            }.onFailure { error.compareAndSet(null, it) }
        }

        t1.start()
        t2.start()
        assertTrue(waiter1Entered.await(5, TimeUnit.SECONDS))
        assertTrue(waiter2Entered.await(5, TimeUnit.SECONDS))
        assertTrue(ScreenCaptureSession.isBgrExportActive())

        // 写入新帧并只放行线程 1 退出：线程 2 仍在等待期间导出必须保持开启
        ScreenCaptureSession.recordAvailableFrame(width = 1, height = 1, clockMs = clock) {
            byteArrayOf(0x31, 0x32, 0x33)
        }
        releaseWaiter1.countDown()
        assertTrue(waiter1Exited.await(5, TimeUnit.SECONDS))
        assertTrue("线程 1 退出后，线程 2 仍持有引用计数，导出不得被提前关闭", ScreenCaptureSession.isBgrExportActive())

        // 放行线程 2 退出后，引用计数归零，导出必须恢复关闭（绝不永久卡在 true）
        releaseWaiter2.countDown()
        t1.join(5_000L)
        t2.join(5_000L)
        assertNull(error.get())
        assertNotNull(result1.get())
        assertNotNull(result2.get())
        assertFalse("所有等待者退出后导出开关应完全归零恢复关闭", ScreenCaptureSession.isBgrExportActive())
    }

    @Test
    fun `等待新帧期间收到中断应恢复中断标志返回 null 并归还导出计数`() {
        val result = ScreenCaptureSession.freshBgrFrame(
            timeoutMs = 500L,
            clockMs = { 30_000L },
            sleepMs = { throw InterruptedException("simulated cancel") },
        )
        assertNull(result)
        assertTrue("必须恢复线程中断标志", Thread.currentThread().isInterrupted)
        assertFalse(ScreenCaptureSession.isBgrExportActive())
    }
}
