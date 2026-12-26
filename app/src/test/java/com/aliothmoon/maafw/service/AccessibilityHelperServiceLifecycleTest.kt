package com.aliothmoon.maafw.service

import io.mockk.mockk
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 回归验证 KT-07：系统重绑无障碍服务时新实例的 `onServiceConnected` 可先于旧实例的 `onDestroy` 到达，
 * 旧实例销毁必须校验身份（`compareAndSet(this, null)`），严禁清空新实例引用、置断连或误杀活跃笔画。
 */
class AccessibilityHelperServiceLifecycleTest {

    @Test
    fun `stale instance onDestroy does not clobber newer connected instance or cancel its gestures`() {
        val oldService = mockk<AccessibilityHelperService>(relaxed = true)
        val newService = mockk<AccessibilityHelperService>(relaxed = true)
        var cancelStrokesCount = 0
        var superDestroyCount = 0

        try {
            AccessibilityHelperService.markConnected(oldService)
            assertSame(oldService, AccessibilityHelperService.instance)
            assertTrue(AccessibilityHelperService.isConnected.value)

            // 新实例抢先完成 onServiceConnected
            AccessibilityHelperService.markConnected(newService)
            assertSame(newService, AccessibilityHelperService.instance)
            assertTrue(AccessibilityHelperService.isConnected.value)

            // 旧实例迟到的 onDestroy 仍走 super.onDestroy，但绝不能清 instance、置 isConnected=false 或取消手势
            val oldCleared = AccessibilityHelperService.handleDestroyLifecycle(
                service = oldService,
                onBeforeSuperDestroy = { cancelStrokesCount++ },
                superDestroy = { superDestroyCount++ },
            )
            assertFalse(oldCleared)
            assertEquals(1, superDestroyCount)
            assertEquals(0, cancelStrokesCount)
            assertSame(newService, AccessibilityHelperService.instance)
            assertTrue(AccessibilityHelperService.isConnected.value)

            // 当前活跃的新实例真正销毁时，按序释放笔画并置空状态
            val callOrder = mutableListOf<String>()
            val newCleared = AccessibilityHelperService.handleDestroyLifecycle(
                service = newService,
                onBeforeSuperDestroy = {
                    cancelStrokesCount++
                    callOrder += "cancelStrokes"
                },
                superDestroy = {
                    superDestroyCount++
                    callOrder += "superDestroy"
                },
            )
            assertTrue(newCleared)
            assertEquals(2, superDestroyCount)
            assertEquals(1, cancelStrokesCount)
            assertEquals(listOf("cancelStrokes", "superDestroy"), callOrder)
            assertNull(AccessibilityHelperService.instance)
            assertFalse(AccessibilityHelperService.isConnected.value)
        } finally {
            AccessibilityHelperService.handleDestroyLifecycle(oldService, onBeforeSuperDestroy = {})
            AccessibilityHelperService.handleDestroyLifecycle(newService, onBeforeSuperDestroy = {})
        }
    }
}
