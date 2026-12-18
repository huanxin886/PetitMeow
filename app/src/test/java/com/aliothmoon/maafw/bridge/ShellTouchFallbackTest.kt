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
 * 核验虚拟屏触控兜底链路（ShellTouchFallback + InputControlUtils + DriverClass + 预览租约）：
 * 1. 参数安全（无 sh -c 拼接、displayId <= 0 强拒、坐标与时长钳制、超时/非零退出如实失败）；
 * 2. INJECT_EVENTS SecurityException 首击即切换 shell 兜底并锁定粘性，普通 DROPPED 绝不锁死 stickyDisplayId；
 * 3. 预览单指手操独立计数且无 40ms 阻塞重试，不受自动化普通 DROPPED 污染，恢复 DELIVERED 即瞬时回到实时拖动与长按；
 * 4. 与 InputLease 隔离边界及 T04 代次/令牌校验兼容。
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

        // 130ms 默认点击与 190ms 低帧补睡上限均必须保持 tap，避免在快捷食物槽上转成 swipe 长按
        val normalClickTap = ShellTouchFallback.buildTapArgs(5, 1165, 257, 130L, 1280, 720)
        assertEquals(listOf("input", "-d", "5", "tap", "1165", "257"), normalClickTap)
        val paddedCapTap = ShellTouchFallback.buildTapArgs(5, 1165, 257, TapHoldPolicy.CAP_MS, 1280, 720)
        assertEquals(listOf("input", "-d", "5", "tap", "1165", "257"), paddedCapTap)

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
        assertTrue(diag.stickyShellFallbackActive)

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

        // 恢复正常执行后 shell 成功返回 true，且普通 DROPPED 绝不锁定粘性兜底
        shouldSucceed = true
        assertTrue(DriverClass.touchDown(300, 300, 0, 5))
        assertTrue(DriverClass.touchUp(300, 300, 0, 5))
        assertEquals(1L, ShellTouchFallback.getSuccessCount())
        assertFalse(ShellTouchFallback.isStickyForDisplay(5))
        assertFalse(InputControlUtils.getDiagnostics().stickyShellFallbackActive)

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
                    shouldFallback = { _, _, _ -> true },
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
                shouldFallback = { _, _, _ -> true },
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
                    shouldFallback = { _, _, _ -> true },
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
    fun `transient DROPPED does not lock stickyDisplayId and next preview press runs real-time DOWN MOVE UP`() {
        val leaseManager = InputLeaseManager(isAutomationRunning = { false })
        val tracker = PreviewShellGestureTracker()
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns "DISPATCHER_DROPPED"

        // 连续 3 次瞬时普通 DROPPED（< 预览阈值 4）：无 40ms 阻塞重试、不切松手回放、不锁定 stickyDisplayId
        for (attempt in 1..3) {
            val accepted = executePreviewTouchDown(
                leaseManager = leaseManager,
                contact = 15,
                onAccepted = {
                    tracker.onDown(
                        displayId = 5,
                        contact = 15,
                        x = 120 + attempt * 10,
                        y = 240,
                        nowUptimeMs = 1_000L * attempt,
                        activePreviewContactCount = leaseManager.activeContactCount(
                            com.aliothmoon.maafw.remote.internal.InputLeaseOwner.PREVIEW,
                        ),
                        isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                        isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                        directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                        isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                        displayGeneration = 7L,
                    )
                },
            )
            assertFalse("Transient DROPPED #$attempt must not switch to shell fallback", accepted)
            assertNull(leaseManager.activeOwnerOf(15))
            assertEquals(attempt, tracker.consecutiveDropCount())
            assertFalse(tracker.onMove(15, 200, 240))
            assertNull(tracker.onUp(15, 200, 240, 1_000L * attempt + 50L))
        }
        // 每次按下仅直注 1 次，严禁在 Binder 线程 sleep 重试
        verify(exactly = 3) { inputManager.injectInputEvent(any(), any()) }
        verify(exactly = 0) { SystemClock.sleep(any()) }
        assertEquals(0L, ShellTouchFallback.getAttemptCount())
        assertFalse(ShellTouchFallback.isStickyForDisplay(5))

        // 随后直注入恢复 DELIVERED：清零计数并实时透传 DOWN -> MOVE -> UP（支持长按行走不吞 MOVE）
        every { inputManager.injectInputEvent(any(), any()) } returns true
        val liveDown = executePreviewTouchDown(
            leaseManager = leaseManager,
            contact = 15,
            onAccepted = {
                tracker.onDown(
                    displayId = 5,
                    contact = 15,
                    x = 300,
                    y = 500,
                    nowUptimeMs = 5_000L,
                    activePreviewContactCount = leaseManager.activeContactCount(
                        com.aliothmoon.maafw.remote.internal.InputLeaseOwner.PREVIEW,
                    ),
                    isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                    isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                    directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                    isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                    displayGeneration = 7L,
                )
            },
        )
        assertTrue(liveDown)
        assertEquals(0, tracker.consecutiveDropCount())
        assertTrue(InputControlUtils.hasActiveSlot(15))

        assertTrue(
            executePreviewTouchMove(leaseManager, 15) {
                assertFalse("Real-time drag/hold MOVE must not be swallowed by shell tracker", tracker.onMove(15, 360, 500))
                assertTrue(InputControlUtils.move(360, 500, 15, 5))
            },
        )
        assertTrue(
            executePreviewTouchMove(leaseManager, 15) {
                assertFalse(tracker.onMove(15, 420, 500))
                assertTrue(InputControlUtils.move(420, 500, 15, 5))
            },
        )
        assertTrue(
            executePreviewTouchUp(leaseManager, 15) {
                assertNull(tracker.onUp(15, 420, 500, 6_200L))
                assertTrue(InputControlUtils.up(420, 500, 15, 5))
            },
        )
        assertFalse(InputControlUtils.hasActiveSlot(15))
        assertEquals(0L, ShellTouchFallback.getAttemptCount())
        assertFalse(ShellTouchFallback.isStickyForDisplay(5))
    }

    @Test
    fun `automation and tool non-SecurityException fallback do not pollute preview touch or lock stickyDisplayId`() {
        val commands = mutableListOf<List<String>>()
        ShellTouchFallback.setExecutorForTest { argv, _ ->
            commands += argv
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns "DISPATCHER_DROPPED"

        // 1. 自动化 DriverClass 触发普通 DROPPED 兜底成功（allowSticky = false）
        assertFalse(DriverClass.touchDown(200, 200, 0, 5))
        assertFalse(DriverClass.touchUp(200, 200, 0, 5))
        assertTrue(DriverClass.touchDown(200, 200, 0, 5))
        assertTrue(DriverClass.touchUp(200, 200, 0, 5))

        // 2. 工具侧 tapVirtualDisplay / swipeVirtualDisplay 普通 DROPPED 非粘性兜底成功
        assertTrue(ShellTouchFallback.dispatchTap(5, 300, 300, 30L, 1280, 720, false))
        assertTrue(ShellTouchFallback.dispatchSwipe(5, 100, 200, 400, 200, 160L, 1280, 720, false))

        assertEquals(3, commands.size)
        assertTrue(InputControlUtils.getConsecutiveDirectFailures() >= 4)
        assertFalse("Ordinary DROPPED fallback must never lock stickyDisplayId", ShellTouchFallback.isStickyForDisplay(5))
        assertFalse(InputControlUtils.getDiagnostics().stickyShellFallbackActive)

        // 3. 预览手操使用独立丢弃计数：即使自动化全局连续失败 >= 4，预览遇单次普通 DROPPED 也不得被误切入 shell 兜底
        val tracker = PreviewShellGestureTracker()
        assertEquals(0, tracker.consecutiveDropCount())
        val droppedPreview = tracker.onDown(
            displayId = 5,
            contact = 15,
            x = 500,
            y = 300,
            nowUptimeMs = 2_000L,
            activePreviewContactCount = 1,
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
            directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
            isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
            displayGeneration = 7L,
        )
        assertFalse(droppedPreview)
        assertEquals(1, tracker.consecutiveDropCount())
        assertFalse(tracker.onMove(15, 560, 300))
        assertNull(tracker.onUp(15, 560, 300, 2_150L))

        // 4. 预览下一次按下直注入恢复 DELIVERED，实时拖动与抬指正常执行
        every { inputManager.injectInputEvent(any(), any()) } returns true
        assertTrue(
            tracker.onDown(
                displayId = 5,
                contact = 15,
                x = 500,
                y = 300,
                nowUptimeMs = 3_000L,
                activePreviewContactCount = 1,
                isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                displayGeneration = 7L,
            ),
        )
        assertEquals(0, tracker.consecutiveDropCount())
        assertFalse(tracker.onMove(15, 620, 300))
        assertTrue(InputControlUtils.move(620, 300, 15, 5))
        assertNull(tracker.onUp(15, 620, 300, 3_400L))
        assertTrue(InputControlUtils.up(620, 300, 15, 5))
    }

    @Test
    fun `preview INJECT_EVENTS SecurityException activates PreviewShellGestureTracker immediately with sticky lock and enforces T04 token and generation`() {
        val commands = mutableListOf<List<String>>()
        ShellTouchFallback.setExecutorForTest { argv, _ ->
            commands += argv
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns "SECURITY_EXCEPTION_INJECT_EVENTS"

        val tracker = PreviewShellGestureTracker()
        var directAttempts = 0
        var switched = false
        var switchedSecEx = false

        // 1. 明确 SecurityException("INJECT_EVENTS") 首击立即接管，无 40ms 重试，并标记 allowSticky = true
        val acceptedFirstClick = tracker.onDown(
            displayId = 5,
            contact = 15,
            x = 120,
            y = 240,
            nowUptimeMs = 1_000L,
            activePreviewContactCount = 1,
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
            directDown = { dx, dy, c, did ->
                directAttempts++
                InputControlUtils.down(dx, dy, c, did)
            },
            logFallbackSwitch = { _, secEx, _ ->
                switched = true
                switchedSecEx = secEx
            },
            isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
            displayGeneration = 7L,
            startedDuringAutomation = false,
        )
        assertTrue(acceptedFirstClick)
        assertEquals(1, directAttempts)
        verify(exactly = 0) { SystemClock.sleep(any()) }
        assertTrue(switched)
        assertTrue(switchedSecEx)
        assertTrue(tracker.onMove(15, 130, 250))

        val gesture = tracker.onUp(15, 130, 250, 1_120L)
        assertNotNull(gesture)
        assertTrue("SecurityException fallback must permit sticky lock", gesture!!.allowSticky)
        assertEquals(7L, gesture.displayGeneration)

        // 代次/令牌一致且无自动任务抢占时放行（T04）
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
        // 自动任务启动抢占（未随自动化发起的手势） -> 作废（T04）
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

        // 发射成功后锁定 stickyDisplayId，后续点击直接跳过 directDown（云手机零退化）
        assertTrue(
            ShellTouchFallback.dispatchGesture(
                gesture.displayId,
                gesture.startX,
                gesture.startY,
                gesture.endX,
                gesture.endY,
                gesture.durationMs,
                1280,
                720,
                gesture.allowSticky,
            ),
        )
        assertEquals(1, commands.size)
        assertTrue(ShellTouchFallback.isStickyForDisplay(5))
        assertTrue(InputControlUtils.getDiagnostics().stickyShellFallbackActive)

        var secondPressDirectAttempts = 0
        assertTrue(
            tracker.onDown(
                displayId = 5,
                contact = 15,
                x = 400,
                y = 400,
                nowUptimeMs = 2_000L,
                activePreviewContactCount = 1,
                isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                directDown = { dx, dy, c, did ->
                    secondPressDirectAttempts++
                    InputControlUtils.down(dx, dy, c, did)
                },
                isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                displayGeneration = 7L,
            ),
        )
        assertEquals(0, secondPressDirectAttempts)
        val secondGesture = tracker.onUp(15, 400, 400, 2_040L)
        assertNotNull(secondGesture)
        assertTrue(secondGesture!!.allowSticky)

        // invalidateAll 递增令牌作废已入队旧手势（T04）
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

    @Test
    fun `preview non-sticky fallback after 4 consecutive drops auto-recovers immediately once directDown returns DELIVERED`() {
        val commands = mutableListOf<List<String>>()
        ShellTouchFallback.setExecutorForTest { argv, _ ->
            commands += argv
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns "DISPATCHER_DROPPED"

        val tracker = PreviewShellGestureTracker()
        var fallbackSwitches = 0
        var lastSwitchedSecEx = true

        // 前 3 次独立按下持续普通 DROPPED：不切入兜底
        for (i in 1..3) {
            val accepted = tracker.onDown(
                displayId = 5,
                contact = 15,
                x = 100,
                y = 100,
                nowUptimeMs = 1_000L * i,
                activePreviewContactCount = 1,
                isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                logFallbackSwitch = { _, secEx, _ ->
                    fallbackSwitches++
                    lastSwitchedSecEx = secEx
                },
                isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                displayGeneration = 7L,
            )
            assertFalse(accepted)
            assertEquals(i, tracker.consecutiveDropCount())
        }
        assertEquals(0, fallbackSwitches)

        // 第 4 次独立按下达到阈值 4：仅触发单次非粘性兜底（allowSticky = false）
        val fourthAccepted = tracker.onDown(
            displayId = 5,
            contact = 15,
            x = 150,
            y = 200,
            nowUptimeMs = 4_000L,
            activePreviewContactCount = 1,
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
            directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
            logFallbackSwitch = { _, secEx, _ ->
                fallbackSwitches++
                lastSwitchedSecEx = secEx
            },
            isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
            displayGeneration = 7L,
        )
        assertTrue(fourthAccepted)
        assertEquals(1, fallbackSwitches)
        assertFalse(lastSwitchedSecEx)
        assertEquals(4, tracker.consecutiveDropCount())
        assertTrue(tracker.onMove(15, 250, 200))

        val nonStickyGesture = tracker.onUp(15, 350, 200, 4_200L)
        assertNotNull(nonStickyGesture)
        assertFalse("Consecutive ordinary DROPPED fallback must remain non-sticky", nonStickyGesture!!.allowSticky)
        assertTrue(
            ShellTouchFallback.dispatchGesture(
                nonStickyGesture.displayId,
                nonStickyGesture.startX,
                nonStickyGesture.startY,
                nonStickyGesture.endX,
                nonStickyGesture.endY,
                nonStickyGesture.durationMs,
                1280,
                720,
                nonStickyGesture.allowSticky,
            ),
        )
        assertEquals(1, commands.size)
        assertFalse("Successful non-sticky shell fallback must not lock stickyDisplayId", ShellTouchFallback.isStickyForDisplay(5))
        assertFalse(InputControlUtils.getDiagnostics().stickyShellFallbackActive)

        // 第 5 次按下仍优先探测 directDown；一旦返回 DELIVERED 立即清零计数、恢复实时跟手拖动与长按
        every { inputManager.injectInputEvent(any(), any()) } returns true
        var fifthDirectCalls = 0
        assertTrue(
            tracker.onDown(
                displayId = 5,
                contact = 15,
                x = 400,
                y = 400,
                nowUptimeMs = 5_000L,
                activePreviewContactCount = 1,
                isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                directDown = { dx, dy, c, did ->
                    fifthDirectCalls++
                    InputControlUtils.down(dx, dy, c, did)
                },
                isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                displayGeneration = 7L,
            ),
        )
        assertEquals(1, fifthDirectCalls)
        assertEquals(0, tracker.consecutiveDropCount())
        assertFalse(tracker.onMove(15, 480, 400))
        assertTrue(InputControlUtils.move(480, 400, 15, 5))
        assertNull(tracker.onUp(15, 480, 400, 5_600L))
        assertTrue(InputControlUtils.up(480, 400, 15, 5))
        assertEquals(InputControlUtils.BACKEND_INJECT, InputControlUtils.getDiagnostics().backend)

        // 恢复后偶发单次普通 DROPPED 重新从 1 计数，不会立刻退回兜底
        every { inputManager.injectInputEvent(any(), any()) } returns false
        assertFalse(
            tracker.onDown(
                displayId = 5,
                contact = 15,
                x = 400,
                y = 400,
                nowUptimeMs = 6_000L,
                activePreviewContactCount = 1,
                isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                displayGeneration = 7L,
            ),
        )
        assertEquals(1, tracker.consecutiveDropCount())
    }
}
