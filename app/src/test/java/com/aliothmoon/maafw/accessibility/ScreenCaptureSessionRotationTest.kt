package com.aliothmoon.maafw.accessibility

import android.content.ContextWrapper
import android.hardware.display.DisplayManager
import android.media.projection.MediaProjection
import android.os.Handler
import android.view.Display
import android.view.Surface
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * WP-3 无障碍 `ScreenCaptureSession` 旋转监听重建与反注册单测（纯 JVM 依赖注入）：
 * - 仅监听 `Display.DEFAULT_DISPLAY`，忽略虚拟屏自身事件防自激；
 * - 竖屏→横屏高频 `onDisplayChanged` 经防抖合并为单次重建；
 * - 尺寸未变不触发无谓重建；
 * - `stop()` 100% 成对反注册 `DisplayListener` 并阻断迟到回调防泄漏。
 */
class ScreenCaptureSessionRotationTest {

    @Test
    fun `竖转横高频 onDisplayChanged 经防抖合并为单次重建，且忽略非主屏变更`() {
        var registered: DisplayManager.DisplayListener? = null
        var pendingAction: (() -> Unit)? = null
        var scheduledDelayMs: Long? = null
        var cancelCount = 0
        var metrics = Triple(1080, 2400, 420)
        var currentSize = 1080 to 2400
        val rebuilds = mutableListOf<Triple<Int, Int, Int>>()

        val watcher = DisplayRotationWatcher(
            registerListener = { registered = it },
            unregisterListener = { registered = null },
            scheduleDebounced = { delayMs, action ->
                scheduledDelayMs = delayMs
                pendingAction = action
            },
            cancelScheduled = {
                if (pendingAction != null) {
                    cancelCount++
                    pendingAction = null
                }
            },
            readMetrics = { metrics },
            currentSize = { currentSize },
            onSizeChanged = { w, h, dpi ->
                rebuilds += Triple(w, h, dpi)
                currentSize = w to h
            },
            debounceMs = 120L,
        )

        watcher.start()
        val listener = registered
        assertNotNull(listener)

        // 1. 镜像虚拟屏（displayId=2）事件必须严格忽略
        listener!!.onDisplayAdded(2)
        listener.onDisplayChanged(2)
        listener.onDisplayRemoved(2)
        assertNull(pendingAction)
        assertTrue(rebuilds.isEmpty())

        // 2. 主屏尺寸未变（如仅刷新率/亮度变化），不触发重建
        listener.onDisplayChanged(Display.DEFAULT_DISPLAY)
        assertEquals(120L, scheduledDelayMs)
        pendingAction?.invoke()
        pendingAction = null
        assertTrue(rebuilds.isEmpty())

        // 3. 竖转横过渡期连续派发 3 次 onDisplayChanged(0)，防抖合并为 1 次重建
        metrics = Triple(2400, 1080, 420)
        listener.onDisplayChanged(Display.DEFAULT_DISPLAY)
        listener.onDisplayChanged(Display.DEFAULT_DISPLAY)
        listener.onDisplayChanged(Display.DEFAULT_DISPLAY)
        assertEquals(2, cancelCount)
        assertNotNull(pendingAction)

        pendingAction?.invoke()
        pendingAction = null
        assertEquals(listOf(Triple(2400, 1080, 420)), rebuilds)
    }

    @Test
    fun `stop 成对反注册 DisplayListener 并取消挂起防抖回调，迟到回调与重复 stop 均安全无泄漏`() {
        val registeredListeners = mutableListOf<DisplayManager.DisplayListener>()
        val unregisteredListeners = mutableListOf<DisplayManager.DisplayListener>()
        var staleCallback: (() -> Unit)? = null
        var cancelCalls = 0
        val rebuilds = mutableListOf<Triple<Int, Int, Int>>()

        val watcher = DisplayRotationWatcher(
            registerListener = { registeredListeners += it },
            unregisterListener = { unregisteredListeners += it },
            scheduleDebounced = { _, action -> staleCallback = action },
            cancelScheduled = { cancelCalls++ },
            readMetrics = { Triple(2400, 1080, 420) },
            currentSize = { 1080 to 2400 },
            onSizeChanged = { w, h, dpi -> rebuilds += Triple(w, h, dpi) },
        )

        watcher.start()
        assertEquals(1, registeredListeners.size)

        // 触发一次挂起旋转事件，但尚未执行防抖回调即调用 stop()
        registeredListeners.single().onDisplayChanged(Display.DEFAULT_DISPLAY)
        assertNotNull(staleCallback)

        watcher.stop()
        assertEquals(registeredListeners, unregisteredListeners)
        assertTrue(cancelCalls >= 1)

        // 即使旧防抖回调或旧 DisplayListener 迟到触发，也绝不重建
        staleCallback?.invoke()
        registeredListeners.single().onDisplayChanged(Display.DEFAULT_DISPLAY)
        assertTrue(rebuilds.isEmpty())

        // 重复 stop 幂等，不会二次注销
        watcher.stop()
        assertEquals(1, unregisteredListeners.size)
    }

    @After
    fun resetCaptureSession() {
        ScreenCaptureSession.resetFrameStateForTest()
    }

    @Test
    fun `startCapture 尺寸变化重建失败时执行全量释放并停止旋转监听`() {
        var projectionStopped = 0
        var threadQuit = 0
        var newReaderClosed = 0
        val projection = object : ScreenCaptureSession.CaptureProjectionHandle {
            override val rawProjection: MediaProjection? = null
            override fun createVirtualDisplay(
                width: Int,
                height: Int,
                densityDpi: Int,
                surface: Surface?,
                handler: Handler?,
            ): ScreenCaptureSession.CaptureDisplayHandle? {
                throw SecurityException("MediaProjection token expired")
            }
            override fun unregisterAndStop(callback: MediaProjection.Callback) {
                projectionStopped++
            }
        }
        val oldDisplay = object : ScreenCaptureSession.CaptureDisplayHandle {
            override fun release() = Unit
        }
        val oldReader = object : ScreenCaptureSession.CaptureReaderHandle {
            override val surface: Surface? = null
            override fun clearListener() = Unit
            override fun setListener(handler: Handler?, onAvailable: () -> Unit) = Unit
            override fun close() = Unit
        }
        val newReader = object : ScreenCaptureSession.CaptureReaderHandle {
            override val surface: Surface? = null
            override fun clearListener() = Unit
            override fun setListener(handler: Handler?, onAvailable: () -> Unit) = Unit
            override fun close() {
                newReaderClosed++
            }
        }
        val thread = object : ScreenCaptureSession.CaptureThreadHandle {
            override fun quitSafely() {
                threadQuit++
            }
        }
        val appContext = ContextWrapper(null)

        var unregisteredCount = 0
        val watcher = DisplayRotationWatcher(
            registerListener = { },
            unregisterListener = { unregisteredCount++ },
            scheduleDebounced = { _, _ -> },
            cancelScheduled = { },
            readMetrics = { Triple(2400, 1080, 420) },
            currentSize = { ScreenCaptureSession.currentSize() },
            onSizeChanged = { _, _, _ -> },
        ).apply { start() }

        ScreenCaptureSession.captureReaderFactory = { _, _, _, _ -> newReader }
        ScreenCaptureSession.installActiveHandlesForTest(
            projection = projection,
            display = oldDisplay,
            reader = oldReader,
            thread = thread,
            watcher = watcher,
            width = 1080,
            height = 2400,
        )
        ScreenCaptureSession.recordAvailableFrame(width = 2, height = 1, clockMs = { 100L }) {
            byteArrayOf(1, 2, 3, 4, 5, 6)
        }
        assertTrue(ScreenCaptureSession.hasFrame())

        val ok = ScreenCaptureSession.startCaptureWithMetrics(appContext, 2400, 1080, 420)

        assertFalse(ok)
        assertFalse(ScreenCaptureSession.capturing.value)
        assertFalse(ScreenCaptureSession.hasConsent.value)
        assertFalse(ScreenCaptureSession.hasPermission())
        assertNull(ScreenCaptureSession.currentSize())
        assertFalse(ScreenCaptureSession.hasFrame())
        assertEquals(1, unregisteredCount)
        assertTrue("projection.stop() must be invoked", projectionStopped >= 1)
        assertTrue("thread.quitSafely() must be invoked", threadQuit >= 1)
        assertTrue("newReader.close() must be invoked", newReaderClosed >= 1)
    }

    @Test
    fun `handleDisplaySizeChanged 旋转重建失败时执行全量释放并停止旋转监听`() {
        var projectionStopped = 0
        var threadQuit = 0
        var newReaderClosed = 0
        val projection = object : ScreenCaptureSession.CaptureProjectionHandle {
            override val rawProjection: MediaProjection? = null
            override fun createVirtualDisplay(
                width: Int,
                height: Int,
                densityDpi: Int,
                surface: Surface?,
                handler: Handler?,
            ): ScreenCaptureSession.CaptureDisplayHandle? = null
            override fun unregisterAndStop(callback: MediaProjection.Callback) {
                projectionStopped++
            }
        }
        val oldDisplay = object : ScreenCaptureSession.CaptureDisplayHandle {
            override fun release() = Unit
        }
        val oldReader = object : ScreenCaptureSession.CaptureReaderHandle {
            override val surface: Surface? = null
            override fun clearListener() = Unit
            override fun setListener(handler: Handler?, onAvailable: () -> Unit) = Unit
            override fun close() = Unit
        }
        val newReader = object : ScreenCaptureSession.CaptureReaderHandle {
            override val surface: Surface? = null
            override fun clearListener() = Unit
            override fun setListener(handler: Handler?, onAvailable: () -> Unit) = Unit
            override fun close() {
                newReaderClosed++
            }
        }
        val thread = object : ScreenCaptureSession.CaptureThreadHandle {
            override fun quitSafely() {
                threadQuit++
            }
        }

        var unregisteredCount = 0
        val watcher = DisplayRotationWatcher(
            registerListener = { },
            unregisterListener = { unregisteredCount++ },
            scheduleDebounced = { _, _ -> },
            cancelScheduled = { },
            readMetrics = { Triple(2400, 1080, 420) },
            currentSize = { ScreenCaptureSession.currentSize() },
            onSizeChanged = { _, _, _ -> },
        ).apply { start() }

        ScreenCaptureSession.captureReaderFactory = { _, _, _, _ -> newReader }
        ScreenCaptureSession.installActiveHandlesForTest(
            projection = projection,
            display = oldDisplay,
            reader = oldReader,
            thread = thread,
            watcher = watcher,
            width = 1080,
            height = 2400,
        )
        ScreenCaptureSession.recordAvailableFrame(width = 2, height = 1, clockMs = { 200L }) {
            byteArrayOf(1, 2, 3, 4, 5, 6)
        }

        ScreenCaptureSession.handleDisplaySizeChanged(2400, 1080, 420)

        assertFalse(ScreenCaptureSession.capturing.value)
        assertFalse(ScreenCaptureSession.hasConsent.value)
        assertFalse(ScreenCaptureSession.hasPermission())
        assertNull(ScreenCaptureSession.currentSize())
        assertFalse(ScreenCaptureSession.hasFrame())
        assertEquals(1, unregisteredCount)
        assertTrue("projection.stop() must be invoked", projectionStopped >= 1)
        assertTrue("thread.quitSafely() must be invoked", threadQuit >= 1)
        assertTrue("newReader.close() must be invoked", newReaderClosed >= 1)
    }
}
