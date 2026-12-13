package com.aliothmoon.maafw.accessibility

import android.hardware.display.DisplayManager
import android.view.Display
import org.junit.Assert.assertEquals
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
}
