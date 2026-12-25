package com.aliothmoon.maafw.remote.internal

import android.os.SystemClock
import android.view.Surface
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.third.Ln
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkObject
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * 回归验证 [RemotePreviewSessionCoordinator.setMonitorSurface] 无论原生设置成功或抛异常，
 * 都在 `finally` 主动释放 Binder 反序列化出的临时 `Surface` 代理，并保留 MEMC/联防状态回调。
 */
class RemotePreviewSurfaceReleaseTest {

    @Before
    fun setUp() {
        mockkStatic(Ln::class, SystemClock::class)
        mockkObject(PowerController, VirtualDisplayManager)
        every { Ln.i(any<String>()) } just runs
        every { Ln.w(any<String>()) } just runs
        every { Ln.e(any<String>()) } just runs
        every { SystemClock.elapsedRealtime() } returns 10_000L
        every { VirtualDisplayManager.getDisplayId() } returns -1
        every { VirtualDisplayManager.applyFocusBoostIfEnabled(any(), any(), any()) } returns false
        every { VirtualDisplayManager.restoreMainDisplayFocusIfNeeded(any(), any()) } returns false
        every { PowerController.stopUserActivityKeepAlive() } just runs
    }

    @After
    fun tearDown() {
        unmockkObject(PowerController, VirtualDisplayManager)
        unmockkStatic(Ln::class, SystemClock::class)
    }

    @Test
    fun `setMonitorSurface 在正常挂载与异常路径均释放 Binder Surface 代理且保留联防状态`() {
        val nativeSurfaces = mutableListOf<Surface?>()
        var failNextNativeCall = false
        val coordinator = RemotePreviewSessionCoordinator(
            virtualDisplayMode = AtomicInteger(DisplayMode.BACKGROUND),
            destroyed = AtomicBoolean(false),
            isTaskRunning = { false },
            stopRunnerForFailure = { _, _ -> },
            releaseAutomationTouches = { _, _ -> true },
            onAutomationStopRequested = {},
            setPreviewSurfaceNative = { s ->
                nativeSurfaces += s
                if (failNextNativeCall) throw IllegalStateException("native fail")
            },
        )
        val surface = mockk<Surface>(relaxed = true)
        try {
            coordinator.setMonitorSurface(surface)
            assertEquals(listOf<Surface?>(surface), nativeSurfaces)
            verify(exactly = 1) { surface.release() }
            assertTrue(coordinator.isPreviewSurfaceAttached())

            coordinator.setPreviewGuardState(
                thermalThrottle = true,
                thermalCritical = false,
                pipOrHidden = false,
                staleGuardBlocked = true,
            )

            val failingSurface = mockk<Surface>(relaxed = true)
            failNextNativeCall = true
            assertThrows(IllegalStateException::class.java) {
                coordinator.setMonitorSurface(failingSurface)
            }
            verify(exactly = 1) { failingSurface.release() }
            assertEquals(listOf<Surface?>(surface, failingSurface), nativeSurfaces)
        } finally {
            coordinator.shutdownPreview()
        }
    }
}
