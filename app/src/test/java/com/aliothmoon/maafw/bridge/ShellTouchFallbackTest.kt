package com.aliothmoon.maafw.bridge

import android.os.SystemClock
import android.view.InputEvent
import android.view.MotionEvent
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.remote.PreviewShellGestureTracker
import com.aliothmoon.maafw.remote.executePreviewTouchDown
import com.aliothmoon.maafw.remote.executePreviewTouchMove
import com.aliothmoon.maafw.remote.executePreviewTouchUp
import com.aliothmoon.maafw.remote.internal.FrameHealthSample
import com.aliothmoon.maafw.remote.internal.FrameHealthTriage
import com.aliothmoon.maafw.remote.internal.InputLeaseManager
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.InputManager
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 核验云手机虚拟屏触控兜底链路（ShellTouchFallback + InputControlUtils + DriverClass + 预览租约）：
 * 1. 参数安全（无 sh -c 拼接、displayId <= 0 强拒、坐标与时长钳制、超时/非零退出如实失败）；
 * 2. INJECT_EVENTS SecurityException 首击即切换 shell 兜底，普通 DROPPED 连续达阈值后切换并粘性复用；
 * 3. 与 InputLease 隔离边界兼容（自动任务期间绝不放行预览触控兜底）。
 */
class ShellTouchFallbackTest {

    private lateinit var inputManager: InputManager
    private lateinit var callback: ITouchEventCallback
    private var displayPresent = true
    private var fakeUptimeMs = 10_000L

    @Before
    fun setUp() {
        inputManager = mockk(relaxed = true)
        callback = mockk(relaxed = true)
        displayPresent = true
        fakeUptimeMs = 10_000L

        mockkStatic(Ln::class, SystemClock::class)
        every { SystemClock.elapsedRealtimeNanos() } returns 1_000_000L
        every { SystemClock.uptimeMillis() } answers { fakeUptimeMs }
        every { SystemClock.sleep(any()) } just runs
        every { Ln.i(any<String>()) } just runs
        every { Ln.w(any<String>()) } just runs
        every { Ln.w(any<String>(), any()) } just runs
        every { Ln.e(any<String>()) } just runs

        InputControlUtils.manager = inputManager
        InputControlUtils.displayBridge = object : InputControlUtils.DisplayBridge {
            override fun setDisplayId(event: InputEvent, displayId: Int): Boolean = true
            override fun isDisplayPresent(displayId: Int): Boolean = displayPresent
            override fun displaySnapshot(displayId: Int): String = " displays=[0,5]"
            override fun eventDisplayIdForLog(event: InputEvent): String = "5"
        }
        InputControlUtils.eventFactory = InputControlUtils.EventFactory { _, _, action, _, _, coords ->
            mockk(relaxed = true) {
                every { getX(any()) } returns coords[0].x
                every { getY(any()) } returns coords[0].y
                every { actionMasked } returns (action and MotionEvent.ACTION_MASK)
                every { getPointerId(any()) } returns 0
            }
        }
        DriverClass.resetForTest()
        InputControlUtils.setTouchCallback(callback)
    }

    @After
    fun tearDown() {
        DriverClass.resetForTest()
        InputControlUtils.manager = null
        InputControlUtils.displayBridge = InputControlUtils.DEFAULT_DISPLAY_BRIDGE
        InputControlUtils.eventFactory = InputControlUtils.DEFAULT_EVENT_FACTORY
        InputControlUtils.setTouchCallback(null)
        unmockkStatic(Ln::class, SystemClock::class)
    }

    @Test
    fun `buildTapArgs and buildSwipeArgs clamp coordinates and durations without shell concatenation`() {
        val tap = ShellTouchFallback.buildTapArgs(5, -20, 9999, 30L, 1280, 720)
        assertEquals(listOf("input", "-d", "5", "tap", "0", "719"), tap)

        val longPress = ShellTouchFallback.buildTapArgs(5, 640, 360, 5000L, 1280, 720)
        assertEquals(listOf("input", "-d", "5", "swipe", "640", "360", "640", "360", "2000"), longPress)

        val swipe = ShellTouchFallback.buildSwipeArgs(5, 100, 200, 1500, -5, 10L, 1280, 720)
        assertEquals(listOf("input", "-d", "5", "swipe", "100", "200", "1279", "0", "80"), swipe)
    }

    @Test
    fun `displayId zero or negative is strictly rejected before invoking executor`() {
        var invoked = 0
        ShellTouchFallback.setExecutorForTest { _, _ ->
            invoked++
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }

        assertFalse(ShellTouchFallback.dispatchTap(0, 100, 100, 20L, 1280, 720))
        assertFalse(ShellTouchFallback.dispatchSwipe(-1, 10, 10, 200, 200, 200L, 1280, 720))
        assertFalse(ShellTouchFallback.shouldFallbackOnDirectFailure(0, true, 10))
        assertEquals(0, invoked)
    }

    @Test
    fun `DriverClass switches immediately on INJECT_EVENTS SecurityException and delivers tap via shell fallback`() {
        val commands = mutableListOf<List<String>>()
        ShellTouchFallback.setExecutorForTest { argv, timeoutMs ->
            commands += argv
            assertEquals(ShellTouchFallback.DEFAULT_EXEC_TIMEOUT_MS, timeoutMs)
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns "SECURITY_EXCEPTION_INJECT_EVENTS"

        assertTrue(DriverClass.touchDown(640, 360, 0, 5))
        fakeUptimeMs += 25L
        assertTrue(DriverClass.touchUp(640, 360, 0, 5))

        // SecurityException 属于确定性权限拒绝，首击只尝试 1 次直注入即切换兜底（不再 40ms 盲重试）
        verify(exactly = 1) { inputManager.injectInputEvent(any(), any()) }
        assertEquals(listOf(listOf("input", "-d", "5", "tap", "640", "360")), commands)
        verify(exactly = 1) { callback.onCallback(640, 360, MotionEvent.ACTION_DOWN, 0) }
        verify(exactly = 1) { callback.onCallback(640, 360, MotionEvent.ACTION_UP, 0) }

        val diag = InputControlUtils.getDiagnostics()
        assertEquals(InputControlUtils.BACKEND_SHELL_FALLBACK, diag.backend)
        assertEquals(1L, diag.securityExceptionCount)
        assertEquals(1L, diag.shellFallbackAttemptCount)
        assertEquals(1L, diag.shellFallbackSuccessCount)
        assertTrue(ShellTouchFallback.isStickyForDisplay(5))

        // 粘性启用后下一击滑动不再重复撞击直注入，直接生成 swipe 命令
        assertTrue(DriverClass.touchDown(100, 200, 0, 5))
        assertTrue(DriverClass.touchMove(300, 200, 0, 5))
        fakeUptimeMs += 240L
        assertTrue(DriverClass.touchUp(500, 250, 0, 5))

        verify(exactly = 1) { inputManager.injectInputEvent(any(), any()) }
        assertEquals(2, commands.size)
        assertEquals(listOf("input", "-d", "5", "swipe", "100", "200", "500", "250", "240"), commands[1])
    }

    @Test
    fun `DriverClass engages fallback after 3 consecutive dispatcher drops and reports shell failure honestly`() {
        var shouldSucceed = false
        ShellTouchFallback.setExecutorForTest { _, _ ->
            if (shouldSucceed) {
                ShellTouchFallback.ExecResult(true, false, 0, "")
            } else {
                ShellTouchFallback.ExecResult(false, true, -1, "timeout")
            }
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns "DISPATCHER_DROPPED"

        // 第 1 次点击经历 2 次 DROPPED（< 阈值 3），按旧契约直接失败
        assertFalse(DriverClass.touchDown(200, 200, 0, 5))
        assertFalse(DriverClass.touchUp(200, 200, 0, 5))
        assertEquals(0L, ShellTouchFallback.getAttemptCount())

        // 第 2 次点击达第 3/4 次连续 DROPPED，切入 shell 兜底；若 shell 超时则如实返回 false 且不画圆点
        assertTrue(DriverClass.touchDown(200, 200, 0, 5))
        assertFalse(DriverClass.touchUp(200, 200, 0, 5))
        assertEquals(1L, ShellTouchFallback.getFailureCount())
        assertEquals("SHELL_FALLBACK_TIMEOUT", InputControlUtils.getDiagnostics().lastRejectionReason)
        verify(exactly = 0) { callback.onCallback(any(), any(), any(), any()) }

        // 恢复正常执行后 shell 成功返回 true
        shouldSucceed = true
        assertTrue(DriverClass.touchDown(300, 300, 0, 5))
        assertTrue(DriverClass.touchUp(300, 300, 0, 5))
        assertEquals(1L, ShellTouchFallback.getSuccessCount())

        // 虚拟屏重建重置粘性与连续计数，但保留累计丢弃统计
        InputControlUtils.onVirtualDisplayReset()
        assertFalse(ShellTouchFallback.isStickyForDisplay(5))
        assertEquals(0, InputControlUtils.getConsecutiveDirectFailures())
        assertTrue(InputControlUtils.getDiagnostics().injectDropCount >= 4L)
    }

    @Test
    fun `PreviewShellGestureTracker respects InputLease boundary and tracks fallback drag for high preview contact 15`() {
        var automationRunning = false
        val leaseManager = InputLeaseManager(isAutomationRunning = { automationRunning })
        val tracker = PreviewShellGestureTracker()

        // 模拟 UI PreviewPointerSlots 分配的高位单指 contact=15 在直注入 DROPPED 时切入预览 shell 兜底
        val accepted = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 15,
            onAccepted = {
                tracker.onDown(
                    displayId = 5,
                    contact = 15,
                    x = 120,
                    y = 240,
                    nowUptimeMs = 1_000L,
                    activePreviewContactCount = leaseManager.activeContactCount(com.aliothmoon.maafw.remote.internal.InputLeaseOwner.PREVIEW),
                    isStickyDisplay = { false },
                    isDisplayPresent = { true },
                    directDown = { _, _, _, _ -> InputControlUtils.TouchResult.DROPPED },
                    shouldFallback = { true },
                )
            },
        )
        assertTrue(accepted)
        // 多指第二根预览手指（contact=14）不得进入单指 shell 兜底
        assertFalse(
            tracker.onDown(
                displayId = 5,
                contact = 14,
                x = 200,
                y = 240,
                nowUptimeMs = 1_050L,
                activePreviewContactCount = 2,
                isStickyDisplay = { true },
                isDisplayPresent = { true },
                directDown = { _, _, _, _ -> InputControlUtils.TouchResult.DROPPED },
                shouldFallback = { true },
            ),
        )
        assertTrue(executePreviewTouchMove(leaseManager, 15) { assertTrue(tracker.onMove(15, 320, 240)) })

        var completedGestureDuration = -1L
        var completedEndX = -1
        assertTrue(
            executePreviewTouchUp(leaseManager, 15) {
                val gesture = tracker.onUp(15, 420, 260, 1_350L)
                assertNotNull(gesture)
                completedGestureDuration = gesture!!.durationMs
                completedEndX = gesture.endX
            },
        )
        assertEquals(350L, completedGestureDuration)
        assertEquals(420, completedEndX)
        assertNull(leaseManager.activeOwnerOf(15))

        // 自动任务运行期占着 contact=0 时：同槽位 contact=0 被拒绝，但高位 contact=15 仍可在粘性兜底上完成单指手操
        automationRunning = true
        assertNotNull(leaseManager.tryAcquireAutomationContact(0))
        var directOrFallbackCalled = false
        val rejectedSameSlot = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 0,
            onAccepted = {
                directOrFallbackCalled = true
                true
            },
        )
        assertFalse(rejectedSameSlot)
        assertFalse(directOrFallbackCalled)

        val acceptedHighSlotDuringRun = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 15,
            onAccepted = {
                tracker.onDown(
                    displayId = 5,
                    contact = 15,
                    x = 500,
                    y = 500,
                    nowUptimeMs = 2_000L,
                    activePreviewContactCount = leaseManager.activeContactCount(com.aliothmoon.maafw.remote.internal.InputLeaseOwner.PREVIEW),
                    isStickyDisplay = { true },
                    isDisplayPresent = { true },
                    directDown = { _, _, _, _ -> InputControlUtils.TouchResult.DELIVERED },
                    shouldFallback = { true },
                )
            },
        )
        assertTrue(acceptedHighSlotDuringRun)
        var stickyGestureEndY = -1
        assertTrue(
            executePreviewTouchUp(leaseManager, 15) {
                stickyGestureEndY = tracker.onUp(15, 510, 520, 2_120L)?.endY ?: -1
            },
        )
        assertEquals(520, stickyGestureEndY)
    }

    @Test
    fun `DriverClass shellFallback touchUp aborts without dispatching when attempt failed or StaleFrameGuard blocks`() {
        var shellDispatches = 0
        ShellTouchFallback.setExecutorForTest { _, _ ->
            shellDispatches++
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns "SECURITY_EXCEPTION_INJECT_EVENTS"

        try {
            // 1. touchDown 进入 shellFallback 后，StaleFrameGuard 判定错屏阻断业务输入
            assertTrue(DriverClass.touchDown(200, 200, 0, 5))
            StaleFrameGuard.evaluateSampleForTest(
                triage = FrameHealthTriage(),
                sample = FrameHealthSample(
                    nowElapsedMs = 2_000L,
                    displayModeBackground = true,
                    displayId = 5,
                    expectedDisplayGeneration = 1L,
                    observedDisplayGeneration = 2L,
                    targetOnExpectedDisplay = true,
                    targetObservedDisplayId = 5,
                    producedFrameSeq = 10L,
                    lastNewFrameElapsedMs = 1_900L,
                    bufferReadCount = 10L,
                    isSolidWhite = false,
                    isSolidBlack = false,
                    isBlankSeeded = false,
                    lumaMin = 10,
                    lumaMax = 200,
                    lumaMean = 100,
                    contentHash = 0x1L,
                    targetProcessAlive = true,
                ),
            )
            // touchMove 被 StaleFrameGuard 阻断并标记 attempt.failed = true，touchUp 绝不得再发全新 shell 点击/滑动
            assertFalse(DriverClass.touchMove(400, 200, 0, 5))
            assertFalse(DriverClass.touchUp(400, 200, 0, 5))
            assertEquals("Aborted shellFallback gesture must emit zero shell commands", 0, shellDispatches)
            verify(exactly = 0) { callback.onCallback(any(), any(), any(), any()) }

            // 2. 无 touchMove 的单击在 touchDown -> touchUp 之间进入 StaleFrameGuard 阻断态时，touchUp 同样必须拦截
            StaleFrameGuard.resetForTest()
            assertTrue(DriverClass.touchDown(300, 300, 0, 5))
            StaleFrameGuard.evaluateSampleForTest(
                triage = FrameHealthTriage(),
                sample = FrameHealthSample(
                    nowElapsedMs = 3_000L,
                    displayModeBackground = true,
                    displayId = 5,
                    expectedDisplayGeneration = 1L,
                    observedDisplayGeneration = 2L,
                    targetOnExpectedDisplay = true,
                    targetObservedDisplayId = 5,
                    producedFrameSeq = 10L,
                    lastNewFrameElapsedMs = 2_900L,
                    bufferReadCount = 10L,
                    isSolidWhite = false,
                    isSolidBlack = false,
                    isBlankSeeded = false,
                    lumaMin = 10,
                    lumaMax = 200,
                    lumaMean = 100,
                    contentHash = 0x2L,
                    targetProcessAlive = true,
                ),
            )
            assertFalse(DriverClass.touchUp(300, 300, 0, 5))
            assertEquals("Blocked tap touchUp must emit zero shell commands", 0, shellDispatches)
        } finally {
            StaleFrameGuard.resetForTest()
        }
    }

    @Test
    fun `DriverClass shellFallback touchUp aborts after lease revocation or automation stop`() {
        var shellDispatches = 0
        ShellTouchFallback.setExecutorForTest { _, _ ->
            shellDispatches++
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns "SECURITY_EXCEPTION_INJECT_EVENTS"

        var automationActive = true
        val leaseManager = InputLeaseManager(isAutomationRunning = { automationActive })
        DriverClass.setInputLeaseManager(leaseManager)
        DriverClass.setAutomationRunningChecker { automationActive }

        // 1. 租约被撤销后，迟到的 shellFallback touchUp 绝不可再补发 tap/swipe
        assertTrue(DriverClass.touchDown(200, 200, 0, 5))
        leaseManager.releaseByOwner(com.aliothmoon.maafw.remote.internal.InputLeaseOwner.AUTOMATION)
        assertFalse(DriverClass.touchUp(200, 200, 0, 5))
        assertEquals(0, shellDispatches)

        // 2. 自动化停止门控关闭或 abortPendingAutomationAttempts 触发后，touchUp 同样严禁补发
        assertTrue(DriverClass.touchDown(300, 300, 0, 5))
        automationActive = false
        DriverClass.abortPendingAutomationAttempts()
        assertFalse(DriverClass.touchUp(300, 300, 0, 5))
        assertEquals(0, shellDispatches)
    }

    @Test
    fun `PreviewShellGestureTracker retries once on single-finger DROPPED, switches at threshold 2, and enforces T04 token and generation`() {
        val tracker = PreviewShellGestureTracker()
        var retryDelays = 0
        var directAttempts = 0
        var switched = false

        // 1. 首击遇到连续 2 次非 SecurityException DROPPED（初试 + 1 次短重试），以预览阈值 2 首击即切换 shell 兜底
        val acceptedFirstClick = tracker.onDown(
            displayId = 5,
            contact = 15,
            x = 120,
            y = 240,
            nowUptimeMs = 1_000L,
            activePreviewContactCount = 1,
            isStickyDisplay = { false },
            isDisplayPresent = { true },
            directDown = { _, _, _, _ ->
                directAttempts++
                InputControlUtils.TouchResult.DROPPED
            },
            shouldFallback = { did ->
                ShellTouchFallback.shouldFallbackOnDirectFailure(
                    did,
                    false,
                    directAttempts,
                    ShellTouchFallback.PREVIEW_CONSECUTIVE_DROP_FALLBACK_THRESHOLD,
                )
            },
            logFallbackSwitch = { switched = true },
            isSecurityException = { false },
            retryDelay = { retryDelays++ },
            displayGeneration = 7L,
            startedDuringAutomation = false,
        )
        assertTrue(acceptedFirstClick)
        assertEquals(2, directAttempts)
        assertEquals(1, retryDelays)
        assertTrue(switched)

        val gesture = tracker.onUp(15, 130, 250, 1_120L)
        assertNotNull(gesture)
        assertEquals(7L, gesture!!.displayGeneration)

        // 代次/令牌一致且无自动任务抢占时放行
        assertTrue(
            tracker.isGestureValidForDispatch(
                gesture = gesture,
                destroyed = false,
                isBackgroundMode = true,
                activeDisplayId = 5,
                activeDisplayGeneration = 7L,
                isAutomationRunning = false,
                activeAutomationContacts = 0,
            ),
        )
        // 虚拟屏重建导致代次变更 -> 作废（T04）
        assertFalse(
            tracker.isGestureValidForDispatch(
                gesture = gesture,
                destroyed = false,
                isBackgroundMode = true,
                activeDisplayId = 5,
                activeDisplayGeneration = 8L,
                isAutomationRunning = false,
            ),
        )
        // 自动任务启动抢占（未随自动化发起的手势或令牌被 invalidateAll 作废） -> 作废（T04）
        assertFalse(
            tracker.isGestureValidForDispatch(
                gesture = gesture,
                destroyed = false,
                isBackgroundMode = true,
                activeDisplayId = 5,
                activeDisplayGeneration = 7L,
                isAutomationRunning = true,
            ),
        )
        tracker.invalidateAll()
        assertFalse(
            tracker.isGestureValidForDispatch(
                gesture = gesture,
                destroyed = false,
                isBackgroundMode = true,
                activeDisplayId = 5,
                activeDisplayGeneration = 7L,
                isAutomationRunning = false,
            ),
        )
    }
}
