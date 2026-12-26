package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.remote.executeStaleFrameVerdict
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.third.Ln
import io.mockk.every
import io.mockk.just
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicBoolean

class VirtualDisplayInputRecoveryTest {

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
        every { Ln.e(any(), any()) } just runs
        ShellTouchFallback.resetForTest()
    }

    @After
    fun tearDown() {
        ShellTouchFallback.resetForTest()
        unmockkStatic(Ln::class)
    }

    @Test
    fun `displayId 小于等于 0 直接拒拦且绝不执行任何动作或碰主屏`() {
        val actions = mutableListOf<String>()
        var recreateMarked = 0
        val recoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { 10_000L },
            abortPendingAutomationAttempts = { actions += "abort" },
            cancelVirtualDisplayTouches = {
                actions += "cancel:$it"
                true
            },
            releaseAutomationLease = {
                actions += "release_lease"
                emptySet()
            },
            sendUserActivity = {
                actions += "ua:$it"
                true
            },
            focusTargetTaskOrRepin = {
                actions += "focus_task:$it"
                true
            },
            setWindowFocusedDisplay = {
                actions += "wm_focus:$it"
                true
            },
            setInputFocusedDisplay = {
                actions += "im_focus:$it"
                true
            },
            syncInputTransactions = {
                actions += "sync_tx"
                true
            },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = { false },
            clearStickyDisplayIfMatches = {},
            dispatchNonStickyProbe = {
                actions += "probe:$it"
                true
            },
            markVirtualDisplayNeedsRecreate = { recreateMarked++ },
            logInfo = {},
            logWarn = {},
        )

        for (badDisplayId in listOf(0, -1, -99)) {
            val result = recoverer.recoverVirtualDisplayInputInPlace(badDisplayId, "silent_touch_unresponsive")
            assertFalse("displayId=$badDisplayId must be rejected", result.executed)
            assertFalse(result.recovered)
            assertEquals(VirtualDisplayInputRecoverer.REJECT_INVALID_DISPLAY_ID, result.rejectedReason)
            assertEquals(0, result.windowRecoveryCount)
            assertEquals(0L, result.totalRecoveryCount)
        }
        assertTrue(actions.isEmpty())
        assertEquals(0, recreateMarked)
    }

    @Test
    fun `严格按 L1 到 L2 到 L3 顺序执行并开启主屏防失焦保护`() {
        val trace = mutableListOf<String>()
        val lease = InputLeaseManager(isAutomationRunning = { true })
        assertNotNull(lease.tryAcquireAutomationContact(0))
        assertNotNull(lease.tryAcquireAutomationContact(1))
        assertNotNull(lease.tryAcquirePreviewContact(15))

        val recoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { 20_000L },
            abortPendingAutomationAttempts = { trace += "L1:abort" },
            cancelVirtualDisplayTouches = { vd ->
                trace += "L1:cancel:$vd"
                true
            },
            releaseAutomationLease = {
                val released = lease.releaseByOwner(InputLeaseOwner.AUTOMATION)
                trace += "L1:release:${released.sorted()}"
                released
            },
            sendUserActivity = { vd ->
                trace += "L2:ua:$vd"
                true
            },
            focusTargetTaskOrRepin = { vd ->
                trace += "L2:task:$vd"
                true
            },
            setWindowFocusedDisplay = { id ->
                trace += "L2:wm:$id"
                true
            },
            setInputFocusedDisplay = { id ->
                trace += "L2:im:$id"
                true
            },
            syncInputTransactions = {
                trace += "L2:sync"
                true
            },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            clearStickyDisplayIfMatches = ShellTouchFallback::clearStickyDisplayIfMatches,
            dispatchNonStickyProbe = { vd ->
                trace += "L3:probe:$vd"
                true
            },
            markVirtualDisplayNeedsRecreate = { throw AssertionError("must not trip breaker on first recovery") },
            logInfo = {},
            logWarn = {},
        )

        val result = recoverer.recoverVirtualDisplayInputInPlace(
            displayId = 7,
            reason = "silent_touch_unresponsive:touches=4,staticMs=6500",
            runProbeIfNeeded = true,
        )

        assertTrue(result.executed)
        assertTrue(result.recovered)
        assertNull(result.rejectedReason)
        assertTrue(result.l1SlotCleaned)
        assertEquals(2, result.l1ReleasedAutomationContacts)
        assertTrue(result.l2UserActivityInvoked)
        assertTrue(result.l2TaskFocused)
        assertTrue(result.l2WindowFocused)
        assertTrue(result.l2InputFocused)
        assertTrue(result.l2SyncInputTransactionsOk)
        assertTrue(result.l2PrimaryFocusProtected)
        assertTrue(result.l3ProbeAttempted)
        assertTrue(result.l3ProbeSucceeded)
        assertFalse(result.stickyFallbackPolluted)
        // L1 仅释放 AUTOMATION 租约，不影响预览手操租约
        assertEquals(0, lease.activeContactCount(InputLeaseOwner.AUTOMATION))
        assertEquals(1, lease.activeContactCount(InputLeaseOwner.PREVIEW))

        assertEquals(
            listOf(
                "L1:abort",
                "L1:cancel:7",
                "L1:release:[0, 1]",
                "L2:ua:7",
                "L2:task:7",
                "L2:wm:7",
                "L2:im:7",
                "L2:sync",
                "L2:wm:0",
                "L2:im:0",
                "L2:sync",
                "L3:probe:7",
            ),
            trace,
        )
        assertEquals(
            listOf(
                VirtualDisplayInputRecoverer.STEP_L1_ABORT_ATTEMPTS,
                VirtualDisplayInputRecoverer.STEP_L1_CANCEL_SLOTS,
                VirtualDisplayInputRecoverer.STEP_L1_RELEASE_LEASE,
                VirtualDisplayInputRecoverer.STEP_L2_USER_ACTIVITY,
                VirtualDisplayInputRecoverer.STEP_L2_FOCUS_TASK,
                VirtualDisplayInputRecoverer.STEP_L2_SET_FOCUSED_DISPLAY,
                VirtualDisplayInputRecoverer.STEP_L2_SYNC_INPUT_TRANSACTIONS,
                VirtualDisplayInputRecoverer.STEP_L2_PROTECT_PRIMARY_FOCUS,
                VirtualDisplayInputRecoverer.STEP_L3_NON_STICKY_PROBE,
            ),
            result.steps,
        )
        val json = result.toJson()
        assertTrue(json.contains("\"displayId\":7"))
        assertTrue(json.contains("\"executed\":true"))
        assertTrue(json.contains("\"l2SyncInputTransactionsOk\":true"))
        assertTrue(json.contains("\"l2PrimaryFocusProtected\":true"))
    }

    @Test
    fun `10s 冷却节流与 5 分钟 3 次熔断触发 markVirtualDisplayNeedsRecreate 且窗口滑出后可恢复`() {
        var nowMs = 100_000L
        var executedCalls = 0
        var recreateMarks = 0
        val recoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { nowMs },
            abortPendingAutomationAttempts = { executedCalls++ },
            cancelVirtualDisplayTouches = { true },
            releaseAutomationLease = { emptySet() },
            sendUserActivity = { true },
            focusTargetTaskOrRepin = { true },
            setWindowFocusedDisplay = { true },
            setInputFocusedDisplay = { true },
            syncInputTransactions = { true },
            shouldProtectPrimaryFocus = { false },
            isStickyDisplay = { false },
            clearStickyDisplayIfMatches = {},
            dispatchNonStickyProbe = { true },
            markVirtualDisplayNeedsRecreate = { recreateMarks++ },
            logInfo = {},
            logWarn = {},
        )

        // 第 1 次成功
        val r1 = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertTrue(r1.executed)
        assertEquals(1, r1.windowRecoveryCount)
        assertEquals(0, recreateMarks)

        // 冷却未满（仅 9_999ms < 10_000ms）被节流，不消耗窗口次数、不触发熔断
        nowMs += 9_999L
        val throttled = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertFalse(throttled.executed)
        assertTrue(throttled.throttled)
        assertFalse(throttled.circuitBroken)
        assertEquals(VirtualDisplayInputRecoverer.REJECT_COOLDOWN_THROTTLED, throttled.rejectedReason)
        assertEquals(1, throttled.windowRecoveryCount)
        assertEquals(1L, throttled.totalThrottledCount)
        assertEquals(0, recreateMarks)

        // 满 10s 后第 2 次成功
        nowMs += 1L
        val r2 = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertTrue(r2.executed)
        assertEquals(2, r2.windowRecoveryCount)

        // 再过 15s 第 3 次成功（达到 5 分钟窗口上限 3 次）
        nowMs += 15_000L
        val r3 = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertTrue(r3.executed)
        assertEquals(3, r3.windowRecoveryCount)
        assertEquals(0, recreateMarks)

        // 5 分钟内第 4 次（已过 10s 冷却）触发熔断并标记 markVirtualDisplayNeedsRecreate()
        nowMs += 20_000L
        val tripped = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertFalse(tripped.executed)
        assertFalse(tripped.throttled)
        assertTrue(tripped.circuitBroken)
        assertTrue(tripped.needsRecreateMarked)
        assertEquals(VirtualDisplayInputRecoverer.REJECT_CIRCUIT_BREAKER_OPEN, tripped.rejectedReason)
        assertEquals(3, tripped.windowRecoveryCount)
        assertEquals(1L, tripped.totalCircuitBreakCount)
        assertEquals(1, recreateMarks)
        assertEquals(3, executedCalls)

        // 熔断后冷却期内持续高频触发必须静默节流，不重复标记重建也不膨胀熔断计数
        for (step in 1..10) {
            nowMs += 500L
            val suppressed = recoverer.recoverVirtualDisplayInputInPlace(5, "direct_touch_move_dropped_c1")
            assertFalse(suppressed.executed)
            assertTrue(suppressed.circuitBroken)
            assertTrue(suppressed.throttled)
            assertFalse(suppressed.needsRecreateMarked)
            assertEquals(1L, suppressed.totalCircuitBreakCount)
        }
        assertEquals(1, recreateMarks)
        assertEquals(3, executedCalls)

        // 等第 1 次时间戳滑出 5 分钟窗口（100_000 + 300_000 = 400_000），窗口释放为 2/3，允许再次原地恢复
        nowMs = 400_000L
        val r4 = recoverer.recoverVirtualDisplayInputInPlace(5, "silent_touch_unresponsive")
        assertTrue(r4.executed)
        assertFalse(r4.circuitBroken)
        assertEquals(3, r4.windowRecoveryCount)
        assertEquals(4, executedCalls)
    }

    @Test
    fun `L3 非粘性探针绝不污染 stickyDisplayId 且不破坏云手机 SecurityException 粘性逻辑`() {
        val capturedArgv = mutableListOf<List<String>>()
        ShellTouchFallback.setExecutorForTest { argv, _ ->
            capturedArgv += argv
            ShellTouchFallback.ExecResult(true, false, 0, "")
        }

        val recoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { 50_000L },
            abortPendingAutomationAttempts = {},
            cancelVirtualDisplayTouches = { true },
            releaseAutomationLease = { emptySet() },
            sendUserActivity = { true },
            focusTargetTaskOrRepin = { true },
            setWindowFocusedDisplay = { false },
            setInputFocusedDisplay = { false },
            syncInputTransactions = { false },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            clearStickyDisplayIfMatches = ShellTouchFallback::clearStickyDisplayIfMatches,
            dispatchNonStickyProbe = { vd ->
                ShellTouchFallback.dispatchTap(vd, 540, 1, 20L, 1080, 1920, false)
            },
            markVirtualDisplayNeedsRecreate = {},
            logInfo = {},
            logWarn = {},
        )

        // 普通 Shizuku/Root 设备：探针成功，但严禁污染 stickyDisplayId
        val result = recoverer.recoverVirtualDisplayInputInPlace(9, "silent_touch_unresponsive", runProbeIfNeeded = true)
        assertTrue(result.executed)
        assertTrue(result.l3ProbeAttempted)
        assertTrue(result.l3ProbeSucceeded)
        assertFalse(result.stickyFallbackPolluted)
        assertFalse(ShellTouchFallback.isStickyForDisplay(9))
        assertFalse(ShellTouchFallback.hasStickyDisplay())
        assertEquals(listOf("input", "-d", "9", "tap", "540", "1"), capturedArgv.single())

        // 云手机此前因 SecurityException 已建立的粘性标记：L3 探针不得破坏或误清
        assertTrue(ShellTouchFallback.dispatchTap(9, 100, 100, 20L, 1080, 1920, true))
        assertTrue(ShellTouchFallback.isStickyForDisplay(9))

        recoverer.resetWindowForDisplayChange()
        val afterSticky = recoverer.recoverVirtualDisplayInputInPlace(9, "silent_touch_unresponsive", runProbeIfNeeded = true)
        assertTrue(afterSticky.l3ProbeAttempted)
        assertTrue(afterSticky.l3ProbeSucceeded)
        assertFalse(afterSticky.stickyFallbackPolluted)
        assertTrue("existing SecurityException sticky fallback must remain intact", ShellTouchFallback.isStickyForDisplay(9))
    }

    @Test
    fun `SilentTouchLossDetector 在持续投递触控且画面零变化时准确触发并防冷启动与正常响应误报`() {
        val detector = SilentTouchLossDetector(minUnresponsiveTouches = 4L, minStaticDurationMs = 6_000L)

        // 冷启动期间忽略
        assertNull(
            detector.onSample(
                nowElapsedMs = 1_000L,
                displayId = 4,
                inColdStartWindow = true,
                producedFrameSeq = 10L,
                isBlankSeeded = false,
                contentHash = 0xAAAAL,
                deliveredAutomationTouchCount = 10L,
            ),
        )

        // 建立静止基线（hash=0x1111, touchCount=10）
        assertNull(detector.onSample(10_000L, 4, false, 20L, false, 0x1111L, 10L))
        // 首次有触控增量，开始计时（11_000ms）
        assertNull(detector.onSample(11_000L, 4, false, 25L, false, 0x1111L, 11L))
        // 画面响应（contentHash 变化），重置窗口不误报
        assertNull(detector.onSample(15_000L, 4, false, 35L, false, 0x2222L, 14L))

        // 进入真静默失焦：hash 长期停在 0x2222，但连续投递 4 次自动化触控且满 6_000ms
        assertNull(detector.onSample(16_000L, 4, false, 40L, false, 0x2222L, 15L))
        assertNull(detector.onSample(21_999L, 4, false, 50L, false, 0x2222L, 18L))
        val signal = detector.onSample(22_000L, 4, false, 55L, false, 0x2222L, 18L)
        assertNotNull(signal)
        assertEquals(4, signal!!.displayId)
        assertEquals(4L, signal.unresponsiveTouchCount)
        assertEquals(6_000L, signal.staticDurationMs)

        // 触发后立即推进基线，下一 tick 不重复触发
        assertNull(detector.onSample(22_500L, 4, false, 56L, false, 0x2222L, 18L))

        // 降级路径 contentHash == 0L（原生健康数组不可用）必须直接过滤，绝不将恒 0 哈希误判为静默失效
        assertNull(detector.onSample(30_000L, 4, false, 70L, false, 0L, 20L))
        assertNull(detector.onSample(32_000L, 4, false, 75L, false, 0L, 24L))
        assertNull(detector.onSample(45_000L, 4, false, 95L, false, 0L, 35L))
    }

    @Test
    fun `executeStaleFrameVerdict 在 CONTROLLED_RECOVER 时接入原地输入恢复并记录同步结果`() {
        val verdict = FrameHealthVerdict(
            status = FrameHealthStatus.CAPTURE_STALE,
            errorCode = DisplayErrorCodes.CAPTURE_STALE,
            allowBusinessInput = false,
            recoveryAction = RecoveryAction.CONTROLLED_RECOVER,
            recoveryAttempts = 1,
            recoveryBudget = 1,
            producedFrameSeq = 120L,
            frameAgeMs = 12_000L,
            bufferReadCount = 20L,
            detail = "stalled",
        )
        var recoveredVdId = -1
        val outcome = executeStaleFrameVerdict(
            verdict = verdict,
            releaseAutomationTouches = {},
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { 6 },
            currentDisplayGeneration = { 2L },
            resolveTargetPackage = { "com.miHoYo.Planet" },
            isTargetOnDisplay = { _, _ -> true },
            ensureDisplayAwake = { true },
            refreshDisplayReadback = { true },
            repinAppToDisplay = { _, _ -> true },
            recoverInputInPlace = { vdId ->
                recoveredVdId = vdId
                VirtualDisplayInputRecoveryResult(
                    displayId = vdId,
                    reason = "stale_frame_controlled_recover",
                    executed = true,
                    recovered = true,
                    l1SlotCleaned = true,
                    l2SyncInputTransactionsOk = true,
                )
            },
            onStopForFailure = { _, _ -> throw AssertionError("must not stop on in-place recovery success") },
            logInfo = {},
            logWarn = {},
        )

        assertNotNull(outcome)
        assertTrue(outcome!!.executed)
        assertEquals(6, recoveredVdId)
        assertTrue(outcome.detail.contains("inputRecovered=true"))
        assertTrue(outcome.detail.contains("syncTx=true"))
    }

    @Test
    fun `L1 原地自愈融合 Android 14+ InputVerifier 卡死触点清洗且严禁触碰 Display 0`() {
        val clearedDisplays = mutableListOf<Int>()
        val recoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { 30_000L },
            abortPendingAutomationAttempts = {},
            cancelVirtualDisplayTouches = { false }, // 模拟本地槽位失步导致普通 cancel 未送达
            clearStuckVerifierPointers = { vd ->
                clearedDisplays += vd
                2
            },
            releaseAutomationLease = { emptySet() },
            sendUserActivity = { true },
            focusTargetTaskOrRepin = { true },
            setWindowFocusedDisplay = { true },
            setInputFocusedDisplay = { true },
            syncInputTransactions = { true },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = { false },
            clearStickyDisplayIfMatches = {},
            dispatchNonStickyProbe = { true },
            markVirtualDisplayNeedsRecreate = {},
            logInfo = {},
            logWarn = {},
        )

        // Display #0 必须被硬护栏拦截，绝不调用 InputVerifier 清洗
        val primary = recoverer.recoverVirtualDisplayInputInPlace(0, "manual_probe")
        assertFalse(primary.executed)
        assertEquals(VirtualDisplayInputRecoverer.REJECT_INVALID_DISPLAY_ID, primary.rejectedReason)
        assertTrue(clearedDisplays.isEmpty())

        // 虚拟屏 #8 在 L1 执行卡死指针清洗并记入步骤与 JSON 诊断
        val vdRes = recoverer.recoverVirtualDisplayInputInPlace(8, "silent_touch_unresponsive")
        assertTrue(vdRes.executed)
        assertTrue(vdRes.recovered)
        assertTrue(vdRes.l1SlotCleaned)
        assertEquals(2, vdRes.l1VerifierStuckClearedCount)
        assertEquals(listOf(8), clearedDisplays)
        assertTrue(vdRes.steps.contains(VirtualDisplayInputRecoverer.STEP_L1_CLEAR_VERIFIER_STUCK))
        assertTrue(vdRes.toJson().contains("\"l1VerifierStuckClearedCount\":2"))
    }

    @Test
    fun `降档非受信任或组 0 屏按敏锐阈值触发受控对比探针且受冷却约束，可信独立屏零影响`() {
        // 1. SilentTouchLossDetector：兼容屏 2 次触控 + 2.5s 无画面变化触发，可信屏同条件下绝不误触发
        val compatDetector = SilentTouchLossDetector()
        assertNull(compatDetector.onSample(10_000L, 4, false, 20L, false, 0x3333L, 10L, untrustedOrSharedGroup = true))
        assertNull(compatDetector.onSample(10_500L, 4, false, 22L, false, 0x3333L, 11L, untrustedOrSharedGroup = true))
        assertNull(compatDetector.onSample(12_999L, 4, false, 24L, false, 0x3333L, 12L, untrustedOrSharedGroup = true))
        val compatSignal = compatDetector.onSample(13_000L, 4, false, 26L, false, 0x3333L, 12L, untrustedOrSharedGroup = true)
        assertNotNull(compatSignal)
        assertEquals(2L, compatSignal!!.unresponsiveTouchCount)
        assertEquals(2_500L, compatSignal.staticDurationMs)

        val trustedDetector = SilentTouchLossDetector()
        assertNull(trustedDetector.onSample(10_000L, 4, false, 20L, false, 0x3333L, 10L, untrustedOrSharedGroup = false))
        assertNull(trustedDetector.onSample(10_500L, 4, false, 22L, false, 0x3333L, 11L, untrustedOrSharedGroup = false))
        assertNull(trustedDetector.onSample(15_999L, 4, false, 30L, false, 0x3333L, 13L, untrustedOrSharedGroup = false))

        // 2. VirtualDisplayInputRecoverer：普通异常且 L2 表面成功时，仅兼容屏补发单次非粘性探针且遵守冷却
        var nowMs = 50_000L
        var compatProbes = 0
        val compatRecoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { nowMs },
            abortPendingAutomationAttempts = {},
            cancelVirtualDisplayTouches = { true },
            releaseAutomationLease = { emptySet() },
            sendUserActivity = { true },
            focusTargetTaskOrRepin = { true },
            setWindowFocusedDisplay = { true },
            setInputFocusedDisplay = { true },
            syncInputTransactions = { true },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            clearStickyDisplayIfMatches = ShellTouchFallback::clearStickyDisplayIfMatches,
            dispatchNonStickyProbe = {
                compatProbes++
                true
            },
            markVirtualDisplayNeedsRecreate = {},
            isUntrustedOrSharedGroupDisplay = { true },
            logInfo = {},
            logWarn = {},
        )
        val compatRes = compatRecoverer.recoverVirtualDisplayInputInPlace(6, "direct_touch_down_dropped_c0_n2")
        assertTrue(compatRes.executed)
        assertTrue(compatRes.compatUntrustedDisplay)
        assertTrue(compatRes.l3ProbeAttempted)
        assertTrue(compatRes.l3ProbeSucceeded)
        assertFalse(compatRes.stickyFallbackPolluted)
        assertEquals(1, compatProbes)
        assertTrue(compatRes.toJson().contains("\"compatUntrustedDisplay\":true"))

        // 冷却期内再次请求被节流，绝不无限重试探针
        nowMs += 3_000L
        val throttled = compatRecoverer.recoverVirtualDisplayInputInPlace(6, "compat_untrusted_unresponsive:touches=2,staticMs=2500")
        assertFalse(throttled.executed)
        assertTrue(throttled.throttled)
        assertEquals(1, compatProbes)

        // 3. 可信独立屏（isUntrustedOrSharedGroupDisplay = false）在普通异常且 L2 成功时绝不触发额外 L3 探针
        var trustedProbes = 0
        val trustedRecoverer = VirtualDisplayInputRecoverer(
            nowElapsedMs = { 80_000L },
            abortPendingAutomationAttempts = {},
            cancelVirtualDisplayTouches = { true },
            releaseAutomationLease = { emptySet() },
            sendUserActivity = { true },
            focusTargetTaskOrRepin = { true },
            setWindowFocusedDisplay = { true },
            setInputFocusedDisplay = { true },
            syncInputTransactions = { true },
            shouldProtectPrimaryFocus = { true },
            isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
            clearStickyDisplayIfMatches = ShellTouchFallback::clearStickyDisplayIfMatches,
            dispatchNonStickyProbe = {
                trustedProbes++
                true
            },
            markVirtualDisplayNeedsRecreate = {},
            isUntrustedOrSharedGroupDisplay = { false },
            logInfo = {},
            logWarn = {},
        )
        val trustedRes = trustedRecoverer.recoverVirtualDisplayInputInPlace(7, "direct_touch_down_dropped_c0_n2")
        assertTrue(trustedRes.executed)
        assertFalse(trustedRes.compatUntrustedDisplay)
        assertFalse(trustedRes.l3ProbeAttempted)
        assertEquals(0, trustedProbes)
    }
}
