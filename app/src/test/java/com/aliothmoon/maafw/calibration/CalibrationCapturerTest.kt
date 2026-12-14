package com.aliothmoon.maafw.calibration

import android.content.Context
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * 07-05 回归单测：
 * - 后台特权后端（SHIZUKU / ROOT）抓帧失败或未连接时严禁静默回退主屏 [ScreenCaptureSession]；
 * - 无障碍后端（ACCESSIBILITY）继续沿用 [ScreenCaptureSession] 路径不受影响。
 */
class CalibrationCapturerTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var mockContext: Context

    @Before
    fun setUp() {
        val cacheRoot = tempFolder.newFolder("cache")
        val appContext = mockk<Context>(relaxed = true) {
            every { cacheDir } returns cacheRoot
        }
        mockContext = mockk(relaxed = true) {
            every { applicationContext } returns appContext
        }
        mockkObject(ScreenCaptureSession)
    }

    @After
    fun tearDown() {
        unmockkObject(ScreenCaptureSession)
    }

    @Test
    fun `SHIZUKU 未连接时即使主屏 ScreenCaptureSession 在采集中也不回退主屏`() = runBlocking {
        every { ScreenCaptureSession.capturing } returns MutableStateFlow(true)
        every { ScreenCaptureSession.captureToPng(any()) } returns true

        val port = FakePrivilegedServicePort(service = null)
        val frames = CalibrationCapturer.capture(
            context = mockContext,
            mode = CaptureMode.IMMEDIATE,
            backend = RemoteBackend.SHIZUKU,
            servicePort = port,
        )

        assertTrue("disconnected SHIZUKU must return empty instead of primary frame", frames.isEmpty())
        verify(exactly = 0) { ScreenCaptureSession.captureToPng(any()) }
        verify(exactly = 0) { ScreenCaptureSession.startCapture(any()) }
    }

    @Test
    fun `ROOT 特权抓帧均失败时直接返回空而不回退主屏 ScreenCaptureSession`() = runBlocking {
        every { ScreenCaptureSession.capturing } returns MutableStateFlow(true)
        every { ScreenCaptureSession.captureToPng(any()) } returns true

        val failingService = object : FakePrivilegedService() {
            override fun saveDisplayFrame(path: String?): Boolean = false
            override fun captureFrameJpeg(quality: Int): ByteArray? = throw IllegalStateException("capture failed")
        }
        val port = FakePrivilegedServicePort(service = failingService)

        val frames = CalibrationCapturer.capture(
            context = mockContext,
            mode = CaptureMode.IMMEDIATE,
            backend = RemoteBackend.ROOT,
            servicePort = port,
        )

        assertTrue("failed ROOT capture must not fall back to ScreenCaptureSession", frames.isEmpty())
        verify(exactly = 0) { ScreenCaptureSession.captureToPng(any()) }
    }

    @Test
    fun `SHIZUKU 特权 JPEG 回退抓帧成功时正常落盘且不触碰主屏`() = runBlocking {
        every { ScreenCaptureSession.capturing } returns MutableStateFlow(true)

        val jpegBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xD9.toByte())
        val service = FakePrivilegedService().apply {
            saveDisplayFrameResult = false
            frameJpeg = jpegBytes
        }
        val port = FakePrivilegedServicePort(service = service)

        val frames = CalibrationCapturer.capture(
            context = mockContext,
            mode = CaptureMode.IMMEDIATE,
            backend = RemoteBackend.SHIZUKU,
            servicePort = port,
        )

        assertEquals(1, frames.size)
        assertEquals("jpg", frames.single().extension)
        assertTrue(frames.single().readBytes().contentEquals(jpegBytes))
        verify(exactly = 0) { ScreenCaptureSession.captureToPng(any()) }
    }

    @Test
    fun `ACCESSIBILITY 后端仍正常通过 ScreenCaptureSession 抓帧`() = runBlocking {
        every { ScreenCaptureSession.capturing } returns MutableStateFlow(true)
        every { ScreenCaptureSession.captureToPng(any()) } answers {
            val target = firstArg<File>()
            target.writeBytes(byteArrayOf(1, 2, 3, 4))
            true
        }

        val frames = CalibrationCapturer.capture(
            context = mockContext,
            mode = CaptureMode.IMMEDIATE,
            backend = RemoteBackend.ACCESSIBILITY,
            servicePort = null,
        )

        assertEquals(1, frames.size)
        assertEquals("png", frames.single().extension)
        verify(exactly = 1) { ScreenCaptureSession.captureToPng(any()) }
    }
}
