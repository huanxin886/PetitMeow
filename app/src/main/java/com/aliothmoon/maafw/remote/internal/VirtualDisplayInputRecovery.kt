package com.aliothmoon.maafw.remote.internal

import android.os.SystemClock
import android.view.Display
import com.aliothmoon.maafw.third.Ln
import java.util.ArrayDeque

/**
 * L1~L3 原地输入自愈的线程安全只读诊断快照，供 AIDL #132 与 `display.json` 遥测统一消费。
 */
data class InputRecoverySnapshot(
    val lastResult: String,
    val circuitBroken: Boolean,
    val totalRecoveryCount: Long,
    val totalThrottledCount: Long,
    val totalCircuitBreakCount: Long,
)

/**
 * 虚拟屏触控原地恢复（L1~L3）的脱敏结构化诊断结果。
 * 绝不输出敏感路径、凭据或账号标识；可直接日志落盘或经 AIDL #114 回传上层诊断。
 */
data class VirtualDisplayInputRecoveryResult(
    val displayId: Int,
    val reason: String,
    val executed: Boolean,
    val recovered: Boolean,
    val rejectedReason: String? = null,
    val throttled: Boolean = false,
    val circuitBroken: Boolean = false,
    val needsRecreateMarked: Boolean = false,
    val windowRecoveryCount: Int = 0,
    val totalRecoveryCount: Long = 0L,
    val totalThrottledCount: Long = 0L,
    val totalCircuitBreakCount: Long = 0L,
    val l1SlotCleaned: Boolean = false,
    val l1VerifierStuckClearedCount: Int = 0,
    val l1ReleasedAutomationContacts: Int = 0,
    val l2UserActivityInvoked: Boolean = false,
    val l2TaskFocused: Boolean = false,
    val l2WindowFocused: Boolean = false,
    val l2InputFocused: Boolean = false,
    val l2SyncInputTransactionsOk: Boolean = false,
    val l2PrimaryFocusProtected: Boolean = false,
    val l3ProbeAttempted: Boolean = false,
    val l3ProbeSucceeded: Boolean = false,
    val stickyFallbackPolluted: Boolean = false,
    val compatUntrustedDisplay: Boolean = false,
    val steps: List<String> = emptyList(),
) {
    fun toJson(): String = buildString {
        append('{')
        append("\"displayId\":").append(displayId)
        append(",\"reason\":").append(jsonString(reason))
        append(",\"executed\":").append(executed)
        append(",\"recovered\":").append(recovered)
        append(",\"rejectedReason\":").append(rejectedReason?.let(::jsonString) ?: "null")
        append(",\"throttled\":").append(throttled)
        append(",\"circuitBroken\":").append(circuitBroken)
        append(",\"needsRecreateMarked\":").append(needsRecreateMarked)
        append(",\"windowRecoveryCount\":").append(windowRecoveryCount)
        append(",\"totalRecoveryCount\":").append(totalRecoveryCount)
        append(",\"totalThrottledCount\":").append(totalThrottledCount)
        append(",\"totalCircuitBreakCount\":").append(totalCircuitBreakCount)
        append(",\"l1SlotCleaned\":").append(l1SlotCleaned)
        append(",\"l1VerifierStuckClearedCount\":").append(l1VerifierStuckClearedCount)
        append(",\"l1ReleasedAutomationContacts\":").append(l1ReleasedAutomationContacts)
        append(",\"l2UserActivityInvoked\":").append(l2UserActivityInvoked)
        append(",\"l2TaskFocused\":").append(l2TaskFocused)
        append(",\"l2WindowFocused\":").append(l2WindowFocused)
        append(",\"l2InputFocused\":").append(l2InputFocused)
        append(",\"l2SyncInputTransactionsOk\":").append(l2SyncInputTransactionsOk)
        append(",\"l2PrimaryFocusProtected\":").append(l2PrimaryFocusProtected)
        append(",\"l3ProbeAttempted\":").append(l3ProbeAttempted)
        append(",\"l3ProbeSucceeded\":").append(l3ProbeSucceeded)
        append(",\"stickyFallbackPolluted\":").append(stickyFallbackPolluted)
        append(",\"compatUntrustedDisplay\":").append(compatUntrustedDisplay)
        append(",\"steps\":[")
        steps.forEachIndexed { idx, step ->
            if (idx > 0) append(',')
            append(jsonString(step))
        }
        append("]}")
    }

    private companion object {
        fun jsonString(raw: String): String = buildString(raw.length + 2) {
            append('"')
            for (ch in raw) {
                when (ch) {
                    '"' -> append("\\\"")
                    '\\' -> append("\\\\")
                    '\n' -> append("\\n")
                    '\r' -> append("\\r")
                    '\t' -> append("\\t")
                    else -> if (ch.code < 0x20) {
                        append("\\u").append(ch.code.toString(16).padStart(4, '0'))
                    } else {
                        append(ch)
                    }
                }
            }
            append('"')
        }
    }
}

/**
 * 虚拟屏触控原地阶梯自愈执行器（Root 与 Shizuku 均可用，绝不重建虚拟屏、绝不触碰 Display #0）：
 * - 硬护栏：`displayId <= 0` 直接拒拦；单次冷却 `>= 10s`；5 分钟滑动窗口最多执行 3 次，
 *   超限触发熔断停止重复恢复并仅通过 [markVirtualDisplayNeedsRecreate] 标记下次安全时机重建；
 * - L1（槽位清洗）：`abortPendingAutomationAttempts` -> `InputControlUtils.cancelWithResult(vdId)` -> `inputLease.releaseByOwner(AUTOMATION)`；
 * - L2（焦点与输入事务重同步）：`PowerManager.userActivity(vdId)` -> `setFocusedRootTask/repinAppToDisplay` ->
 *   `WindowManager.setFocusedDisplay(vdId)` + `InputManager.setFocusedDisplay(vdId)` + `IWindowManager.syncInputTransactions()`，
 *   并在物理主屏亮屏交互且未开启 focusBoost 时立即归还 Display #0 焦点（全程绝不向 Display #0 注入任何事件）；
 * - L3（非粘性单指探针）：按需执行一次 `allowSticky = false` 的单指 `ShellTouchFallback` 探针，
 *   严禁污染 `stickyDisplayId`，不破坏云手机 `SecurityException` 秒切逻辑。
 */
internal class VirtualDisplayInputRecoverer(
    private val nowElapsedMs: () -> Long = { SystemClock.elapsedRealtime() },
    private val cooldownMs: Long = MIN_COOLDOWN_MS,
    private val slidingWindowMs: Long = SLIDING_WINDOW_MS,
    private val maxRecoveriesPerWindow: Int = MAX_RECOVERIES_PER_WINDOW,
    private val abortPendingAutomationAttempts: () -> Unit,
    private val cancelVirtualDisplayTouches: (displayId: Int) -> Boolean,
    private val clearStuckVerifierPointers: (displayId: Int) -> Int = { 0 },
    private val releaseAutomationLease: () -> Set<Int>,
    private val sendUserActivity: (displayId: Int) -> Boolean,
    private val focusTargetTaskOrRepin: (displayId: Int) -> Boolean,
    private val setWindowFocusedDisplay: (displayId: Int) -> Boolean,
    private val setInputFocusedDisplay: (displayId: Int) -> Boolean,
    private val syncInputTransactions: () -> Boolean,
    private val shouldProtectPrimaryFocus: () -> Boolean,
    private val isStickyDisplay: (displayId: Int) -> Boolean,
    private val clearStickyDisplayIfMatches: (displayId: Int) -> Unit,
    private val dispatchNonStickyProbe: (displayId: Int) -> Boolean,
    private val markVirtualDisplayNeedsRecreate: () -> Unit,
    private val isUntrustedOrSharedGroupDisplay: (displayId: Int) -> Boolean = { false },
    private val logInfo: (String) -> Unit = Ln::i,
    private val logWarn: (String) -> Unit = Ln::w,
) {
    private val stateLock = Any()
    private val recentRecoveryTimestamps = ArrayDeque<Long>()
    private var lastRecoveryElapsedMs: Long = NO_TIMESTAMP
    private var lastCircuitBreakNoticeElapsedMs: Long = NO_TIMESTAMP
    private var circuitBreakerLatched: Boolean = false
    private var inProgress: Boolean = false
    private var totalRecoveryCount: Long = 0L
    private var totalThrottledCount: Long = 0L
    private var totalCircuitBreakCount: Long = 0L
    private var lastResultSummary: String = LAST_RESULT_NONE

    fun snapshotDiagnostics(): InputRecoverySnapshot = synchronized(stateLock) {
        val now = nowElapsedMs()
        val effectiveCooldown = cooldownMs.coerceAtLeast(MIN_COOLDOWN_MS)
        val effectiveWindow = slidingWindowMs.coerceAtLeast(effectiveCooldown)
        val effectiveLimit = maxRecoveriesPerWindow.coerceAtLeast(1)
        pruneWindowLocked(now, effectiveWindow)
        val windowFull = recentRecoveryTimestamps.size >= effectiveLimit
        if (!windowFull) {
            circuitBreakerLatched = false
        }
        InputRecoverySnapshot(
            lastResult = lastResultSummary,
            circuitBroken = circuitBreakerLatched,
            totalRecoveryCount = totalRecoveryCount,
            totalThrottledCount = totalThrottledCount,
            totalCircuitBreakCount = totalCircuitBreakCount,
        )
    }

    fun recoverVirtualDisplayInputInPlace(
        displayId: Int,
        reason: String = "unspecified",
        runProbeIfNeeded: Boolean = true,
    ): VirtualDisplayInputRecoveryResult {
        val cleanReason = sanitizeReason(reason)
        if (displayId <= Display.DEFAULT_DISPLAY) {
            val snapshot = synchronized(stateLock) {
                lastResultSummary = "rejected:$REJECT_INVALID_DISPLAY_ID"
                CounterSnapshot(
                    windowCount = recentRecoveryTimestamps.size,
                    totalRecoveries = totalRecoveryCount,
                    totalThrottled = totalThrottledCount,
                    totalCircuitBreaks = totalCircuitBreakCount,
                )
            }
            val rejected = VirtualDisplayInputRecoveryResult(
                displayId = displayId,
                reason = cleanReason,
                executed = false,
                recovered = false,
                rejectedReason = REJECT_INVALID_DISPLAY_ID,
                windowRecoveryCount = snapshot.windowCount,
                totalRecoveryCount = snapshot.totalRecoveries,
                totalThrottledCount = snapshot.totalThrottled,
                totalCircuitBreakCount = snapshot.totalCircuitBreaks,
            )
            logWarn("$TAG: rejected displayId=$displayId reason=$cleanReason (primary/invalid display forbidden)")
            return rejected
        }

        val now = nowElapsedMs()
        val effectiveCooldown = cooldownMs.coerceAtLeast(MIN_COOLDOWN_MS)
        val effectiveWindow = slidingWindowMs.coerceAtLeast(effectiveCooldown)
        val effectiveLimit = maxRecoveriesPerWindow.coerceAtLeast(1)

        var triggerCircuitBreakerNotice = false
        var suppressSkipLog = false
        val guardFailure: VirtualDisplayInputRecoveryResult? = synchronized(stateLock) {
            pruneWindowLocked(now, effectiveWindow)
            when {
                inProgress -> {
                    lastResultSummary = "rejected:$REJECT_IN_PROGRESS"
                    VirtualDisplayInputRecoveryResult(
                        displayId = displayId,
                        reason = cleanReason,
                        executed = false,
                        recovered = false,
                        rejectedReason = REJECT_IN_PROGRESS,
                        windowRecoveryCount = recentRecoveryTimestamps.size,
                        totalRecoveryCount = totalRecoveryCount,
                        totalThrottledCount = totalThrottledCount,
                        totalCircuitBreakCount = totalCircuitBreakCount,
                    )
                }

                lastRecoveryElapsedMs != NO_TIMESTAMP && (now - lastRecoveryElapsedMs) < effectiveCooldown -> {
                    totalThrottledCount += 1L
                    lastResultSummary = LAST_RESULT_THROTTLED
                    VirtualDisplayInputRecoveryResult(
                        displayId = displayId,
                        reason = cleanReason,
                        executed = false,
                        recovered = false,
                        rejectedReason = REJECT_COOLDOWN_THROTTLED,
                        throttled = true,
                        windowRecoveryCount = recentRecoveryTimestamps.size,
                        totalRecoveryCount = totalRecoveryCount,
                        totalThrottledCount = totalThrottledCount,
                        totalCircuitBreakCount = totalCircuitBreakCount,
                    )
                }

                recentRecoveryTimestamps.size >= effectiveLimit -> {
                    // 熔断后按冷却间隔节流告警与重复标记，杜绝持续丢包时在 5 分钟窗口内日志刷屏与计数膨胀
                    val shouldNotify = !circuitBreakerLatched ||
                        lastCircuitBreakNoticeElapsedMs == NO_TIMESTAMP ||
                        (now - lastCircuitBreakNoticeElapsedMs) >= effectiveCooldown
                    if (shouldNotify) {
                        circuitBreakerLatched = true
                        lastCircuitBreakNoticeElapsedMs = now
                        totalCircuitBreakCount += 1L
                        triggerCircuitBreakerNotice = true
                    } else {
                        suppressSkipLog = true
                    }
                    lastResultSummary = LAST_RESULT_CIRCUIT_BROKEN
                    VirtualDisplayInputRecoveryResult(
                        displayId = displayId,
                        reason = cleanReason,
                        executed = false,
                        recovered = false,
                        rejectedReason = REJECT_CIRCUIT_BREAKER_OPEN,
                        throttled = !shouldNotify,
                        circuitBroken = true,
                        needsRecreateMarked = shouldNotify,
                        windowRecoveryCount = recentRecoveryTimestamps.size,
                        totalRecoveryCount = totalRecoveryCount,
                        totalThrottledCount = totalThrottledCount,
                        totalCircuitBreakCount = totalCircuitBreakCount,
                    )
                }

                else -> {
                    inProgress = true
                    circuitBreakerLatched = false
                    lastCircuitBreakNoticeElapsedMs = NO_TIMESTAMP
                    lastRecoveryElapsedMs = now
                    recentRecoveryTimestamps.addLast(now)
                    totalRecoveryCount += 1L
                    null
                }
            }
        }

        if (guardFailure != null) {
            if (triggerCircuitBreakerNotice) {
                runCatching { markVirtualDisplayNeedsRecreate() }
                    .onFailure { logWarn("$TAG: markVirtualDisplayNeedsRecreate failed: ${it.message}") }
                logWarn(
                    "$TAG: circuit breaker tripped displayId=$displayId reason=$cleanReason " +
                        "windowCount=${guardFailure.windowRecoveryCount}/$effectiveLimit; marked needsRecreate",
                )
            } else if (!suppressSkipLog) {
                logInfo(
                    "$TAG: skipped displayId=$displayId reason=$cleanReason rejected=${guardFailure.rejectedReason} " +
                        "windowCount=${guardFailure.windowRecoveryCount}/$effectiveLimit",
                )
            }
            return guardFailure
        }

        val steps = ArrayList<String>(10)
        return try {
            // L1: 槽位清洗（先废止在途自动化尝试，再下发 ACTION_CANCEL 洗净卡住多指槽位，最后释放 AUTOMATION 租约）
            steps += STEP_L1_ABORT_ATTEMPTS
            runCatching { abortPendingAutomationAttempts() }
                .onFailure { logWarn("$TAG: L1 abortPendingAutomationAttempts failed: ${it.message}") }

            steps += STEP_L1_CANCEL_SLOTS
            val l1CancelOk = runCatching { cancelVirtualDisplayTouches(displayId) }.getOrDefault(false)

            // Android 14+ InputVerifier 若残留卡死注入指针（即使本地槽位已空），在 L1 同步以 FLAG_CANCELED 清洗（仅 displayId > 0）
            val l1VerifierCleared = runCatching { clearStuckVerifierPointers(displayId) }.getOrDefault(0).coerceAtLeast(0)
            if (l1VerifierCleared > 0) {
                steps += STEP_L1_CLEAR_VERIFIER_STUCK
            }
            val l1Cleaned = l1CancelOk || l1VerifierCleared > 0

            steps += STEP_L1_RELEASE_LEASE
            val releasedContacts = runCatching { releaseAutomationLease() }.getOrDefault(emptySet())

            // L2: 焦点与输入事务重同步（全程仅针对 vdId，主屏活跃且未开 focusBoost 时立刻归还主屏焦点防失焦）
            steps += STEP_L2_USER_ACTIVITY
            val l2UserActivityOk = runCatching { sendUserActivity(displayId) }.getOrDefault(false)

            steps += STEP_L2_FOCUS_TASK
            val l2TaskFocused = runCatching { focusTargetTaskOrRepin(displayId) }.getOrDefault(false)

            val protectPrimary = runCatching { shouldProtectPrimaryFocus() }.getOrDefault(true)
            steps += STEP_L2_SET_FOCUSED_DISPLAY
            val l2WmFocused = runCatching { setWindowFocusedDisplay(displayId) }.getOrDefault(false)
            val l2ImFocused = runCatching { setInputFocusedDisplay(displayId) }.getOrDefault(false)

            steps += STEP_L2_SYNC_INPUT_TRANSACTIONS
            val l2SyncOk = runCatching { syncInputTransactions() }.getOrDefault(false)

            var primaryProtected = true
            if (protectPrimary && (l2WmFocused || l2ImFocused)) {
                // 仅恢复主屏窗口/输入焦点归属，绝不向 Display #0 注入任何触摸或按键事件
                steps += STEP_L2_PROTECT_PRIMARY_FOCUS
                val wmRestored = if (l2WmFocused) {
                    runCatching { setWindowFocusedDisplay(Display.DEFAULT_DISPLAY) }.getOrDefault(false)
                } else {
                    true
                }
                val imRestored = if (l2ImFocused) {
                    runCatching { setInputFocusedDisplay(Display.DEFAULT_DISPLAY) }.getOrDefault(false)
                } else {
                    true
                }
                runCatching { syncInputTransactions() }
                primaryProtected = wmRestored && imRestored
            }

            // L3: 非粘性单指探针验证（绝不污染 stickyDisplayId，保留云手机 SecurityException 秒切逻辑）
            // 仅在 !effTrusted || displayGroupId == 0 降档兼容屏下，即使 L2 表面返回成功，
            // 仍按同一套有界冷却与窗口熔断预算执行单次非粘性 ShellTouchFallback 对比探针，绝不污染可信屏路径。
            val compatUntrustedDisplay = runCatching { isUntrustedOrSharedGroupDisplay(displayId) }.getOrDefault(false)
            val needL3Probe = runProbeIfNeeded && (
                compatUntrustedDisplay ||
                    shouldRunProbe(cleanReason) ||
                    !l2SyncOk ||
                    (!l2TaskFocused && !l2WmFocused && !l2ImFocused)
            )
            var l3Attempted = false
            var l3Succeeded = false
            var stickyPolluted = false
            if (needL3Probe) {
                val stickyBefore = runCatching { isStickyDisplay(displayId) }.getOrDefault(false)
                steps += STEP_L3_NON_STICKY_PROBE
                l3Attempted = true
                l3Succeeded = runCatching { dispatchNonStickyProbe(displayId) }.getOrDefault(false)
                val stickyAfter = runCatching { isStickyDisplay(displayId) }.getOrDefault(false)
                if (!stickyBefore && stickyAfter) {
                    stickyPolluted = true
                    runCatching { clearStickyDisplayIfMatches(displayId) }
                    logWarn("$TAG: L3 probe unexpectedly set stickyDisplayId=$displayId; cleared defensively")
                }
            }

            val l2AnyOk = l2TaskFocused || l2WmFocused || l2ImFocused || l2SyncOk
            val recovered = l1Cleaned && (l2AnyOk || l3Succeeded)
            val counters = synchronized(stateLock) {
                lastResultSummary = if (recovered) LAST_RESULT_RECOVERED else LAST_RESULT_UNRECOVERED
                CounterSnapshot(
                    windowCount = recentRecoveryTimestamps.size,
                    totalRecoveries = totalRecoveryCount,
                    totalThrottled = totalThrottledCount,
                    totalCircuitBreaks = totalCircuitBreakCount,
                )
            }
            val result = VirtualDisplayInputRecoveryResult(
                displayId = displayId,
                reason = cleanReason,
                executed = true,
                recovered = recovered,
                windowRecoveryCount = counters.windowCount,
                totalRecoveryCount = counters.totalRecoveries,
                totalThrottledCount = counters.totalThrottled,
                totalCircuitBreakCount = counters.totalCircuitBreaks,
                l1SlotCleaned = l1Cleaned,
                l1VerifierStuckClearedCount = l1VerifierCleared,
                l1ReleasedAutomationContacts = releasedContacts.size,
                l2UserActivityInvoked = l2UserActivityOk,
                l2TaskFocused = l2TaskFocused,
                l2WindowFocused = l2WmFocused,
                l2InputFocused = l2ImFocused,
                l2SyncInputTransactionsOk = l2SyncOk,
                l2PrimaryFocusProtected = primaryProtected,
                l3ProbeAttempted = l3Attempted,
                l3ProbeSucceeded = l3Succeeded,
                stickyFallbackPolluted = stickyPolluted,
                compatUntrustedDisplay = compatUntrustedDisplay,
                steps = steps.toList(),
            )
            logInfo(
                "$TAG: executed displayId=$displayId reason=$cleanReason recovered=$recovered " +
                    "compatUntrusted=$compatUntrustedDisplay window=${result.windowRecoveryCount}/$effectiveLimit " +
                    "l1Cancel=$l1CancelOk l1VerifierCleared=$l1VerifierCleared " +
                    "l1LeaseReleased=${releasedContacts.size} l2=(ua=$l2UserActivityOk,task=$l2TaskFocused," +
                    "wm=$l2WmFocused,im=$l2ImFocused,sync=$l2SyncOk,primaryProtected=$primaryProtected) " +
                    "l3=(attempted=$l3Attempted,ok=$l3Succeeded,stickyPolluted=$stickyPolluted)",
            )
            result
        } finally {
            synchronized(stateLock) {
                inProgress = false
            }
        }
    }

    /** 虚拟屏重建或停止时重置滑动窗口、冷却与熔断节流态，保留累计诊断计数。 */
    fun resetWindowForDisplayChange() {
        synchronized(stateLock) {
            recentRecoveryTimestamps.clear()
            lastRecoveryElapsedMs = NO_TIMESTAMP
            lastCircuitBreakNoticeElapsedMs = NO_TIMESTAMP
            circuitBreakerLatched = false
        }
    }

    private data class CounterSnapshot(
        val windowCount: Int,
        val totalRecoveries: Long,
        val totalThrottled: Long,
        val totalCircuitBreaks: Long,
    )

    private fun snapshotCounters(): CounterSnapshot = synchronized(stateLock) {
        CounterSnapshot(
            windowCount = recentRecoveryTimestamps.size,
            totalRecoveries = totalRecoveryCount,
            totalThrottled = totalThrottledCount,
            totalCircuitBreaks = totalCircuitBreakCount,
        )
    }

    private fun pruneWindowLocked(nowMs: Long, windowMs: Long) {
        while (recentRecoveryTimestamps.isNotEmpty()) {
            val oldest = recentRecoveryTimestamps.peekFirst() ?: break
            if (nowMs - oldest >= windowMs) {
                recentRecoveryTimestamps.removeFirst()
            } else {
                break
            }
        }
    }

    private fun shouldRunProbe(reason: String): Boolean =
        reason.startsWith("silent_touch_unresponsive") ||
            reason.startsWith("compat_untrusted_unresponsive") ||
            reason.startsWith("stale_frame_controlled_recover") ||
            reason.startsWith("manual_probe")

    private fun sanitizeReason(raw: String): String {
        val trimmed = raw.trim().ifEmpty { "unspecified" }
        return if (trimmed.length <= 96) trimmed else trimmed.substring(0, 96)
    }

    companion object {
        const val TAG = "VdInputRecovery"
        const val MIN_COOLDOWN_MS = 10_000L
        const val SLIDING_WINDOW_MS = 5 * 60_000L
        const val MAX_RECOVERIES_PER_WINDOW = 3

        const val REJECT_INVALID_DISPLAY_ID = "invalid_display_id"
        const val REJECT_IN_PROGRESS = "recovery_in_progress"
        const val REJECT_COOLDOWN_THROTTLED = "cooldown_throttled"
        const val REJECT_CIRCUIT_BREAKER_OPEN = "circuit_breaker_open"

        const val LAST_RESULT_NONE = "none"
        const val LAST_RESULT_RECOVERED = "recovered"
        const val LAST_RESULT_UNRECOVERED = "unrecovered"
        const val LAST_RESULT_THROTTLED = "throttled"
        const val LAST_RESULT_CIRCUIT_BROKEN = "circuit_broken"

        const val STEP_L1_ABORT_ATTEMPTS = "L1_ABORT_ATTEMPTS"
        const val STEP_L1_CANCEL_SLOTS = "L1_CANCEL_SLOTS"
        const val STEP_L1_CLEAR_VERIFIER_STUCK = "L1_CLEAR_VERIFIER_STUCK"
        const val STEP_L1_RELEASE_LEASE = "L1_RELEASE_AUTOMATION_LEASE"
        const val STEP_L2_USER_ACTIVITY = "L2_USER_ACTIVITY"
        const val STEP_L2_FOCUS_TASK = "L2_FOCUS_TASK_OR_REPIN"
        const val STEP_L2_SET_FOCUSED_DISPLAY = "L2_SET_FOCUSED_DISPLAY"
        const val STEP_L2_SYNC_INPUT_TRANSACTIONS = "L2_SYNC_INPUT_TRANSACTIONS"
        const val STEP_L2_PROTECT_PRIMARY_FOCUS = "L2_PROTECT_PRIMARY_FOCUS"
        const val STEP_L3_NON_STICKY_PROBE = "L3_NON_STICKY_PROBE"

        private const val NO_TIMESTAMP = Long.MIN_VALUE
    }
}

/** 运行期连续触控已投递但虚拟屏画面/状态零反馈的检测结果。 */
internal data class SilentTouchLossSignal(
    val displayId: Int,
    val unresponsiveTouchCount: Long,
    val staticDurationMs: Long,
    val contentHash: Long,
)

/**
 * 纯逻辑运行期静默触控失效检测器：
 * 当虚拟屏（`displayId > 0`）在非冷启动期持续有自动化触控确认投递（`injectInputEvent` 返回 true），
 * 但连续多轮画面内容摘要（`contentHash`）毫无变化且持续达到阈值时长时，产出原地自愈触发信号。
 */
internal class SilentTouchLossDetector(
    private val minUnresponsiveTouches: Long = DEFAULT_MIN_UNRESPONSIVE_TOUCHES,
    private val minStaticDurationMs: Long = DEFAULT_MIN_STATIC_DURATION_MS,
) {
    private var trackedDisplayId: Int = -1
    private var baselineContentHash: Long? = null
    private var baselineTouchCount: Long = 0L
    private var firstTouchOnStaticMs: Long = -1L

    fun reset() {
        trackedDisplayId = -1
        baselineContentHash = null
        baselineTouchCount = 0L
        firstTouchOnStaticMs = -1L
    }

    fun onSample(
        nowElapsedMs: Long,
        displayId: Int,
        inColdStartWindow: Boolean,
        producedFrameSeq: Long,
        isBlankSeeded: Boolean,
        contentHash: Long,
        deliveredAutomationTouchCount: Long,
        untrustedOrSharedGroup: Boolean = false,
    ): SilentTouchLossSignal? {
        if (displayId <= Display.DEFAULT_DISPLAY ||
            inColdStartWindow ||
            producedFrameSeq <= 0L ||
            isBlankSeeded ||
            contentHash == 0L
        ) {
            reset()
            return null
        }
        if (displayId != trackedDisplayId || baselineContentHash == null || baselineContentHash != contentHash) {
            trackedDisplayId = displayId
            baselineContentHash = contentHash
            baselineTouchCount = deliveredAutomationTouchCount
            firstTouchOnStaticMs = -1L
            return null
        }
        val deltaTouches = (deliveredAutomationTouchCount - baselineTouchCount).coerceAtLeast(0L)
        if (deltaTouches <= 0L) {
            return null
        }
        if (firstTouchOnStaticMs < 0L) {
            firstTouchOnStaticMs = nowElapsedMs
            return null
        }
        val (effectiveMinTouches, effectiveMinStaticMs) = resolveEffectiveThresholds(untrustedOrSharedGroup)
        val staticDurationMs = (nowElapsedMs - firstTouchOnStaticMs).coerceAtLeast(0L)
        if (deltaTouches >= effectiveMinTouches && staticDurationMs >= effectiveMinStaticMs) {
            // 触发后推进基线，避免下个 500ms tick 连续重复触发
            baselineTouchCount = deliveredAutomationTouchCount
            firstTouchOnStaticMs = -1L
            return SilentTouchLossSignal(
                displayId = displayId,
                unresponsiveTouchCount = deltaTouches,
                staticDurationMs = staticDurationMs,
                contentHash = contentHash,
            )
        }
        return null
    }

    private fun resolveEffectiveThresholds(untrustedOrSharedGroup: Boolean): Pair<Long, Long> =
        if (untrustedOrSharedGroup) {
            minOf(minUnresponsiveTouches, COMPAT_UNTRUSTED_MIN_UNRESPONSIVE_TOUCHES) to
                minOf(minStaticDurationMs, COMPAT_UNTRUSTED_MIN_STATIC_DURATION_MS)
        } else {
            minUnresponsiveTouches to minStaticDurationMs
        }

    companion object {
        const val DEFAULT_MIN_UNRESPONSIVE_TOUCHES = 4L
        const val DEFAULT_MIN_STATIC_DURATION_MS = 6_000L
        /** 仅 !effTrusted || displayGroupId == 0 降档兼容屏使用更敏锐阈值，覆盖 open_phone 2-3 次重试无响应场景。 */
        const val COMPAT_UNTRUSTED_MIN_UNRESPONSIVE_TOUCHES = 2L
        const val COMPAT_UNTRUSTED_MIN_STATIC_DURATION_MS = 2_500L
    }
}
