package com.aliothmoon.maafw.accessibility

import android.media.Image
import android.media.ImageReader
import android.media.projection.MediaProjection
import android.hardware.display.VirtualDisplay
import android.os.Handler
import io.mockk.every
import io.mockk.mockk
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.nio.ByteBuffer

/**
 * L0-1 无障碍模式 [ScreenCaptureSession] 惰性持有最新 [Image] 单测：
 * - 连续帧到达时立即 close 被替换的旧 Image，防止 ImageReader 缓冲池耗尽；
 * - stopCapture 严格先清 native 惰性指针，再关闭当前持有的 Image，最后关闭 ImageReader；
 * - 过期 sessionGen 迟到帧与 native 未加载帧立即 close 且绝不推入 native。
 */
class ScreenCaptureSessionLazyHoldTest {

    @Before
    fun setUp() {
        ScreenCaptureSession.resetFrameStateForTest()
    }

    @After
    fun tearDown() {
        ScreenCaptureSession.resetFrameStateForTest()
    }

    private fun fakeImage(
        id: Int,
        direct: Boolean = true,
        onClose: (Int) -> Unit = {},
    ): Image {
        val buf = if (direct) ByteBuffer.allocateDirect(4 * 4 * 4) else ByteBuffer.allocate(4 * 4 * 4)
        val plane = mockk<Image.Plane> {
            every { buffer } returns buf
            every { rowStride } returns 16
            every { pixelStride } returns 4
        }
        return mockk<Image> {
            every { width } returns 4
            every { height } returns 4
            every { planes } returns arrayOf(plane)
            every { close() } answers { onClose(id) }
        }
    }

    @Test
    fun `连续帧到达时立即关闭被覆盖旧 Image，仅保留最新 1 帧供 CbScreencap 惰性消费`() {
        val closedIds = mutableListOf<Int>()
        var pushCalls = 0
        ScreenCaptureSession.nativeFramePusher = { _, _, _, _, _ ->
            pushCalls++
            true
        }
        ScreenCaptureSession.nativeFrameClearer = {}

        val gen = ScreenCaptureSession.currentCaptureGenerationForTest()
        for (id in 1..10) {
            ScreenCaptureSession.processAcquiredImage(
                acquired = fakeImage(id) { closedIds += it },
                sessionGen = gen,
                clockMs = { id * 16L },
            )
        }

        assertEquals(10, pushCalls)
        assertEquals((1..9).toList(), closedIds)
        assertTrue(ScreenCaptureSession.hasFrame())

        // 停止采集时必须关闭最后持有的第 10 帧
        ScreenCaptureSession.stopCapture(clearConsent = false)
        assertEquals((1..10).toList(), closedIds)
    }

    @Test
    fun `stopCapture 严格按序先清 native 惰性指针、再关闭持有 Image、最后关闭 ImageReader`() {
        val order = mutableListOf<String>()
        val projection = mockk<MediaProjection>(relaxed = true)
        val display = mockk<VirtualDisplay>(relaxed = true)
        val reader = mockk<ImageReader>(relaxed = true) {
            every { close() } answers { order += "reader_close" }
        }
        val handler = mockk<Handler>(relaxed = true)

        ScreenCaptureSession.installActiveSessionForTest(
            projection = projection,
            display = display,
            reader = reader,
            handler = handler,
            width = 4,
            height = 4,
        )
        ScreenCaptureSession.nativeFramePusher = { _, _, _, _, _ -> true }
        ScreenCaptureSession.nativeFrameClearer = { order += "native_clear" }

        val gen = ScreenCaptureSession.currentCaptureGenerationForTest()
        ScreenCaptureSession.processAcquiredImage(
            acquired = fakeImage(1) { order += "image_close" },
            sessionGen = gen,
            clockMs = { 100L },
        )
        assertTrue(order.isEmpty())

        ScreenCaptureSession.stopCapture(clearConsent = false)
        assertEquals(listOf("native_clear", "image_close", "reader_close"), order)
    }

    @Test
    fun `过期 sessionGen 与 native 未加载帧立即关闭且不进入惰性持有`() {
        val closedIds = mutableListOf<Int>()
        var pushCalls = 0
        ScreenCaptureSession.nativeFramePusher = { _, _, _, _, _ ->
            pushCalls++
            false
        }
        ScreenCaptureSession.nativeFrameClearer = {}

        val gen = ScreenCaptureSession.currentCaptureGenerationForTest()
        // 1. nativeFramePusher 返回 false 时立即关闭
        ScreenCaptureSession.processAcquiredImage(
            acquired = fakeImage(1) { closedIds += it },
            sessionGen = gen,
            clockMs = { 10L },
        )
        assertEquals(1, pushCalls)
        assertEquals(listOf(1), closedIds)

        // 2. 过期 sessionGen 迟到帧不调用 pusher 且立即关闭
        ScreenCaptureSession.processAcquiredImage(
            acquired = fakeImage(2) { closedIds += it },
            sessionGen = gen - 1L,
            clockMs = { 20L },
        )
        assertEquals(1, pushCalls)
        assertEquals(listOf(1, 2), closedIds)
        assertFalse(ScreenCaptureSession.isBgrExportActive())
    }

    @Test
    fun `native 拒绝新帧返回 false 时绝不关闭已登记的上一帧，防止 deferred_src UAF`() {
        val closedIds = mutableListOf<Int>()
        var allowNext = true
        ScreenCaptureSession.nativeFramePusher = { _, _, _, _, _ -> allowNext }
        ScreenCaptureSession.nativeFrameClearer = {}

        val gen = ScreenCaptureSession.currentCaptureGenerationForTest()
        // 第 1 帧成功登记为 heldNativeImage
        ScreenCaptureSession.processAcquiredImage(
            acquired = fakeImage(1) { closedIds += it },
            sessionGen = gen,
            clockMs = { 10L },
        )
        assertTrue(closedIds.isEmpty())

        // 第 2 帧被 native 校验拒绝返回 false：必须立即关掉第 2 帧、绝不能关掉仍在 native 指针中的第 1 帧
        allowNext = false
        ScreenCaptureSession.processAcquiredImage(
            acquired = fakeImage(2) { closedIds += it },
            sessionGen = gen,
            clockMs = { 26L },
        )
        assertEquals(listOf(2), closedIds)

        // 停采时再释放第 1 帧
        ScreenCaptureSession.stopCapture(clearConsent = false)
        assertEquals(listOf(2, 1), closedIds)
    }
}
