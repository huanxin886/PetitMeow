package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.third.wrappers.WindowManager
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.lang.reflect.InvocationTargetException
import java.util.concurrent.atomic.AtomicBoolean

class VirtualDisplayImePolicyControllerTest {

    private val reqTrusted = VirtualDisplayManager.VIRTUAL_DISPLAY_FLAG_TRUSTED
    private val effTrusted = VirtualDisplayManager.DISPLAY_FLAG_TRUSTED

    @Test
    fun `resolveDesiredPolicy only enables FALLBACK_DISPLAY during visible manual preview without automation`() {
        assertEquals(
            WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY,
            VirtualDisplayImePolicyController.resolveDesiredPolicy(
                previewAttached = true,
                previewPipOrHidden = false,
                automationRunning = false,
            ),
        )
        assertEquals(
            WindowManager.DISPLAY_IME_POLICY_HIDE,
            VirtualDisplayImePolicyController.resolveDesiredPolicy(
                previewAttached = false,
                previewPipOrHidden = false,
                automationRunning = false,
            ),
        )
        assertEquals(
            WindowManager.DISPLAY_IME_POLICY_HIDE,
            VirtualDisplayImePolicyController.resolveDesiredPolicy(
                previewAttached = true,
                previewPipOrHidden = true,
                automationRunning = false,
            ),
        )
        assertEquals(
            WindowManager.DISPLAY_IME_POLICY_HIDE,
            VirtualDisplayImePolicyController.resolveDesiredPolicy(
                previewAttached = true,
                previewPipOrHidden = false,
                automationRunning = true,
            ),
        )
    }

    @Test
    fun `dynamic transitions switch between FALLBACK_DISPLAY and HIDE with idempotent deduplication`() {
        val calls = mutableListOf<Pair<Int, Int>>()
        val infos = mutableListOf<String>()
        val controller = VirtualDisplayImePolicyController(
            logInfo = { infos += it },
            logWarn = {},
        )

        // 初始建屏已下发 HIDE，同状态同步应跳过避免重复 IPC
        controller.recordInitialPolicy(displayId = 2, generation = 1L, policy = WindowManager.DISPLAY_IME_POLICY_HIDE)
        val initialNoop = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = false,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(initialNoop.skipped)
        assertTrue(calls.isEmpty())

        // 打开预览且未跑自动化 -> 切为 FALLBACK_DISPLAY
        val toFallback = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(toFallback.applied)
        assertEquals(listOf(2 to WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY), calls)

        // 重复同步同状态 -> 去重跳过
        val dupFallback = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(dupFallback.skipped)
        assertEquals(1, calls.size)

        // 自动化起跑 -> 立即切回 HIDE
        val autoHide = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = true,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(autoHide.applied)
        assertEquals(WindowManager.DISPLAY_IME_POLICY_HIDE, calls.last().second)

        // 自动化结束且预览仍开 -> 恢复 FALLBACK_DISPLAY
        val afterAuto = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(afterAuto.applied)
        assertEquals(WindowManager.DISPLAY_IME_POLICY_FALLBACK_DISPLAY, calls.last().second)

        // 进入 PiP/隐藏 -> 切回 HIDE
        val pipHide = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = true,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(pipHide.applied)
        assertEquals(WindowManager.DISPLAY_IME_POLICY_HIDE, calls.last().second)

        assertEquals(4, calls.size)
        assertEquals(4, infos.size)
    }

    @Test
    fun `display recreation or reset reapplies policy even when displayId is reused`() {
        val calls = mutableListOf<Pair<Int, Int>>()
        val controller = VirtualDisplayImePolicyController(logInfo = {}, logWarn = {})

        controller.sync(
            sdkInt = 34,
            displayId = 3,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertEquals(1, calls.size)

        // 代次递增（同 displayId 复用）必须重新下发
        controller.sync(
            sdkInt = 34,
            displayId = 3,
            generation = 2L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertEquals(2, calls.size)

        // reset 后同 displayId/generation 也必须重新下发
        controller.reset()
        controller.sync(
            sdkInt = 34,
            displayId = 3,
            generation = 2L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertEquals(3, calls.size)
    }

    @Test
    fun `never touches display 0 and degrades cleanly on API below 31 untrusted display or SecurityException`() {
        val calls = mutableListOf<Pair<Int, Int>>()
        val warnings = mutableListOf<String>()
        val controller = VirtualDisplayImePolicyController(
            warnedOnce = AtomicBoolean(false),
            logInfo = {},
            logWarn = { warnings += it },
        )

        // 严禁触碰主屏 0
        val mainDisplay = controller.sync(
            sdkInt = 35,
            displayId = 0,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(mainDisplay.skipped)
        assertTrue(calls.isEmpty())

        // API < 31 静默跳过
        val api30 = controller.sync(
            sdkInt = 30,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertTrue(api30.skipped)
        assertNull(api30.warningCode)
        assertTrue(calls.isEmpty())

        // 非受信任虚拟屏单次告警并跳过
        val untrusted1 = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = 0,
            effectiveDisplayFlags = 0,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        val untrusted2 = controller.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = 0,
            effectiveDisplayFlags = 0,
            previewAttached = false,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { id, policy -> calls += id to policy },
        )
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, untrusted1.warningCode)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, untrusted2.warningCode)
        assertEquals(1, warnings.size)
        assertTrue(calls.isEmpty())

        // 受信任档但 ROM 抛 SecurityException -> 单次降级告警且不抛异常
        val secWarnings = mutableListOf<String>()
        val secController = VirtualDisplayImePolicyController(
            warnedOnce = AtomicBoolean(false),
            logInfo = {},
            logWarn = { secWarnings += it },
        )
        val secResult = secController.sync(
            sdkInt = 35,
            displayId = 2,
            generation = 1L,
            requestedFlags = reqTrusted,
            effectiveDisplayFlags = effTrusted,
            previewAttached = true,
            previewPipOrHidden = false,
            automationRunning = false,
            invokeSetPolicy = { _, _ ->
                throw InvocationTargetException(SecurityException("denied by ROM"))
            },
        )
        assertFalse(secResult.applied)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, secResult.warningCode)
        assertEquals(1, secWarnings.size)
    }
}
