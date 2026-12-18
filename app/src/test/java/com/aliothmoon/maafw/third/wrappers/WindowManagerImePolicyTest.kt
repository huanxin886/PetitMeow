package com.aliothmoon.maafw.third.wrappers

import android.os.IBinder
import android.os.IInterface
import com.aliothmoon.maafw.remote.internal.VirtualDisplayImePolicyController
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.lang.reflect.InvocationTargetException
import java.util.concurrent.atomic.AtomicBoolean

class WindowManagerImePolicyTest {

    private class FakeWindowManagerInterface(
        var failNextWithSecurity: Boolean = false,
    ) : IInterface {
        val recordedCalls = mutableListOf<Pair<Int, Int>>()

        override fun asBinder(): IBinder? = null

        @Suppress("unused")
        fun setDisplayImePolicy(displayId: Int, policy: Int) {
            if (failNextWithSecurity) {
                throw SecurityException("denied by ROM")
            }
            recordedCalls += displayId to policy
        }
    }

    @Test
    fun `setDisplayImePolicyOrThrow propagates SecurityException and does not poison controller cache`() {
        val fake = FakeWindowManagerInterface(failNextWithSecurity = true)
        val wm = WindowManager(fake)
        val warnings = mutableListOf<String>()
        val controller = VirtualDisplayImePolicyController(
            warnedOnce = AtomicBoolean(false),
            logInfo = {},
            logWarn = { warnings += it },
        )

        // 直接调用真实 WindowManager 反射方法：必须抛出 InvocationTargetException(SecurityException)
        var thrown: Throwable? = null
        try {
            wm.setDisplayImePolicyOrThrow(2, WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY, 35)
        } catch (t: Throwable) {
            thrown = t
        }
        assertTrue(thrown is InvocationTargetException)
        assertTrue((thrown as InvocationTargetException).targetException is SecurityException)

        // 接入控制器：失败时返回 applied=false 且不得污染去重缓存
        val failed = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = VirtualDisplayManager.VIRTUAL_DISPLAY_FLAG_TRUSTED,
            effectiveDisplayFlags = VirtualDisplayManager.DISPLAY_FLAG_TRUSTED,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> wm.setDisplayImePolicyOrThrow(id, policy, 35) },
        )
        assertFalse(failed.applied)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, failed.warningCode)
        assertEquals(1, warnings.size)
        assertTrue(fake.recordedCalls.isEmpty())

        // 权限恢复后同参数重试：缓存未被污染，必须再次下发并成功
        fake.failNextWithSecurity = false
        val retried = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = VirtualDisplayManager.VIRTUAL_DISPLAY_FLAG_TRUSTED,
            effectiveDisplayFlags = VirtualDisplayManager.DISPLAY_FLAG_TRUSTED,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> wm.setDisplayImePolicyOrThrow(id, policy, 35) },
        )
        assertTrue(retried.applied)
        assertEquals(listOf(2 to WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY), fake.recordedCalls)
    }
}
