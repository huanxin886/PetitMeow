package com.aliothmoon.maafw.bridge

import android.view.Display

/** 按 displayId 维护的 Android 14+ InputVerifier 自愈会话诊断结果（与全局 display.json 遥测独立） */
data class TouchSessionDiagnostics(
    val recovered: Boolean = false,
    val recoveryKind: String? = null,
    val lastFailureReason: String? = null,
)

internal data class InjectResult(
    val result: InputControlUtils.TouchResult,
    val failureReason: String? = null,
    /** 仅当 InputManager 确认底层 injectInputEvent 返回 false（非 SecurityException/反射/切屏失败）时为 true */
    val dispatcherDropped: Boolean = false,
    val elapsedMs: Long = 0L,
) {
    val ok: Boolean get() = result == InputControlUtils.TouchResult.DELIVERED
}

internal interface TouchTransport {
    fun injectMotion(
        displayId: Int,
        downTimeMs: Long,
        eventTimeMs: Long,
        actionMasked: Int,
        changingIndex: Int,
        pointers: List<TouchPointerSequence.Pointer>,
        flags: Int,
        waitForFinish: Boolean,
        isInternalRecovery: Boolean = false,
    ): InjectResult

    fun onPlanFailed(
        step: TouchPointerSequence.Step,
        kind: TouchPointerSequence.Kind,
        x: Int,
        y: Int,
        contact: Int,
        displayId: Int,
        currentSlots: List<TouchPointerSequence.Pointer>,
    ) = Unit

    fun onCancelFirst(
        displayId: Int,
        currentSlots: List<TouchPointerSequence.Pointer>,
    ) = Unit

    fun onStreamEnded(displayId: Int) = Unit

    fun queryStuckPointers(displayId: Int): List<Int>
    fun uptimeMillis(): Long
    fun nextEventTimeMs(): Long = uptimeMillis()
    fun logWarn(message: String)
    fun logInfo(message: String)
}

/**
 * 按 displayId 严格隔离触控槽位；兼容 Android 14+ InputVerifier（`FLAG_CANCELED`、卡死指针自愈与失败清理）。
 *
 * 完整保留本仓既有契约：
 * - 四态 [InputControlUtils.TouchResult]（含 `NOOP`：未按下槽位的 Move/Up）；
 * - `DOWN`/`POINTER_DOWN`/`UP`/`POINTER_UP` 边界事件使用 `WAIT_FOR_FINISH` 保序（Shizuku 多指防乱序）；
 * - `SecurityException` 等非派发拒绝绝不误触发 `CANCEL`/`dumpsys`，不干扰云手机粘性兜底秒切；
 * - [clearStuckVerifierPointers] 严格限制 `displayId > 0`，绝不向物理主屏 `Display #0` 注入自动触控。
 */
internal class TouchInjectionSession(
    private val transport: TouchTransport,
    /** 仅 Android 14+（API 34+）存在 InputVerifier 卡死指针机制；低版本保留分屏隔离与 FLAG_CANCELED，跳过无意义的 CANCEL/dumpsys 探测 */
    private val verifierRecoveryEnabled: () -> Boolean = { true },
) {
    private class DisplayState(
        var slots: List<TouchPointerSequence.Pointer> = emptyList(),
        var gestureDownTimeMs: Long = 0L,
    )

    private class MutableDiagnostics {
        var recovered: Boolean = false
        var recoveryKind: String? = null
        var lastFailureReason: String? = null

        fun snapshot(): TouchSessionDiagnostics = TouchSessionDiagnostics(
            recovered = recovered,
            recoveryKind = recoveryKind,
            lastFailureReason = lastFailureReason,
        )
    }

    private val displayStates = HashMap<Int, DisplayState>()
    private val diagnosticsByDisplay = HashMap<Int, MutableDiagnostics>()
    private val lastDumpsysMsByDisplay = HashMap<Int, Long>()
    private val lastLogMsByKey = HashMap<String, Long>()

    @Synchronized
    fun resetDiagnostics(displayId: Int) {
        diagnosticsByDisplay.remove(displayId)
    }

    @Synchronized
    fun consumeDiagnostics(displayId: Int): TouchSessionDiagnostics =
        diagnosticsByDisplay.remove(displayId)?.snapshot() ?: TouchSessionDiagnostics()

    @Synchronized
    fun hasActiveContacts(displayId: Int): Boolean =
        !displayStates[displayId]?.slots.isNullOrEmpty()

    @Synchronized
    fun hasAnyActiveContacts(): Boolean =
        displayStates.values.any { it.slots.isNotEmpty() }

    @Synchronized
    fun hasActiveSlot(displayId: Int, contact: Int): Boolean =
        findActiveSlot(displayId, contact) != null

    @Synchronized
    fun hasActiveSlotAnyDisplay(contact: Int): Boolean =
        displayStates.values.any { state -> state.slots.any { it.contact == contact } }

    @Synchronized
    fun findActiveSlot(displayId: Int, contact: Int): TouchPointerSequence.Pointer? =
        displayStates[displayId]?.slots?.firstOrNull { it.contact == contact }

    @Synchronized
    fun slotsSnapshot(displayId: Int): List<TouchPointerSequence.Pointer> =
        displayStates[displayId]?.slots ?: emptyList()

    /** 虚拟屏销毁/重建时清理该屏本地状态，不向已销毁屏发事件，也绝不干扰其他屏（含 Display #0）。 */
    @Synchronized
    fun clearDisplayState(displayId: Int) {
        displayStates.remove(displayId)
        diagnosticsByDisplay.remove(displayId)
        lastDumpsysMsByDisplay.remove(displayId)
    }

    @Synchronized
    fun resetForTest() {
        displayStates.clear()
        diagnosticsByDisplay.clear()
        lastDumpsysMsByDisplay.clear()
        lastLogMsByKey.clear()
    }

    @Synchronized
    fun apply(
        kind: TouchPointerSequence.Kind,
        x: Int,
        y: Int,
        contact: Int,
        displayId: Int,
    ): InputControlUtils.TouchResult {
        val currentSlots = displayStates[displayId]?.slots ?: emptyList()
        val step = TouchPointerSequence.plan(kind, currentSlots, contact, x.toFloat(), y.toFloat())
        if (!step.ok) {
            transport.onPlanFailed(step, kind, x, y, contact, displayId, currentSlots)
            return InputControlUtils.TouchResult.FAILED
        }
        if (step.noop) {
            return InputControlUtils.TouchResult.NOOP
        }
        return injectStep(step, displayId)
    }

    @Synchronized
    fun cancel(displayId: Int) {
        cancelWithResult(displayId)
    }

    @Synchronized
    fun cancelWithResult(displayId: Int): Boolean {
        val state = displayStates.remove(displayId) ?: return true
        if (state.slots.isEmpty()) return true
        val res = sendCancel(
            displayId = displayId,
            pointers = state.slots,
            downTimeMs = state.gestureDownTimeMs,
            waitForFinish = true,
        )
        if (res.ok) {
            transport.onStreamEnded(displayId)
        } else {
            logWarnRateLimited(
                displayId,
                "CANCEL_FAIL",
                "display=$displayId action=CANCEL failed reason=${res.failureReason ?: "unknown"}",
            )
        }
        return res.ok
    }

    /**
     * 供虚拟屏 L1 原地自愈调用：查询 Android 14+ InputVerifier 上属于该虚拟屏（`displayId > 0`）的卡死注入指针并下发
     * 带 `FLAG_CANCELED` 的 `ACTION_CANCEL` 清洗。严格拒绝 `displayId <= 0`，绝不向物理主屏 `Display #0` 注入自动触控。
     */
    @Synchronized
    fun clearStuckVerifierPointers(displayId: Int): Int {
        if (displayId <= Display.DEFAULT_DISPLAY) return 0
        if (!verifierRecoveryEnabled()) return 0
        val stuckIds = queryStuckPointersRateLimited(displayId)
        if (stuckIds.isEmpty()) return 0
        val stuckPointers = stuckIds.map {
            TouchPointerSequence.Pointer(contact = it, x = 0f, y = 0f, pointerId = it)
        }
        val cancelRes = sendCancel(
            displayId = displayId,
            pointers = stuckPointers,
            downTimeMs = transport.nextEventTimeMs(),
            waitForFinish = false,
            isInternalRecovery = true,
        )
        if (cancelRes.ok) {
            displayStates.remove(displayId)
            transport.onStreamEnded(displayId)
            recordRecovery(displayId, "l1_verifier_cancel")
            logInfoRateLimited(
                displayId,
                "L1_VERIFIER_CLEAR",
                "display=$displayId L1 cleared stuck verifier pointers=$stuckIds",
            )
            return stuckIds.size
        }
        logWarnRateLimited(
            displayId,
            "L1_VERIFIER_CLEAR_FAIL",
            "display=$displayId L1 stuck verifier cancel failed stuck=$stuckIds " +
                "reason=${cancelRes.failureReason ?: "unknown"}",
        )
        return 0
    }

    internal fun activeDisplayCountForTest(): Int = displayStates.size

    private fun injectStep(step: TouchPointerSequence.Step, displayId: Int): InputControlUtils.TouchResult {
        if (step.cancelFirst) {
            transport.onCancelFirst(displayId, displayStates[displayId]?.slots ?: emptyList())
            cancelWithResult(displayId)
        }

        val state = displayStates[displayId]
        val oldSlots = state?.slots ?: emptyList()
        val now = transport.nextEventTimeMs()
        val downTimeMs = if (oldSlots.isEmpty()) now else state!!.gestureDownTimeMs

        val masked = step.actionMasked
        val index = step.changingIndex
        val pointers = step.pointers
        val isBoundary = masked == TouchPointerSequence.ACTION_DOWN ||
            masked == TouchPointerSequence.ACTION_POINTER_DOWN ||
            masked == TouchPointerSequence.ACTION_UP ||
            masked == TouchPointerSequence.ACTION_POINTER_UP
        val nextSlots = when (masked) {
            TouchPointerSequence.ACTION_UP -> emptyList()
            TouchPointerSequence.ACTION_POINTER_UP -> without(pointers, index)
            else -> pointers
        }

        // DOWN/POINTER_DOWN/UP/POINTER_UP 均使用 WAIT_FOR_FINISH 严守多指保序，MOVE 保持 ASYNC
        val first = transport.injectMotion(
            displayId = displayId,
            downTimeMs = downTimeMs,
            eventTimeMs = now,
            actionMasked = masked,
            changingIndex = index,
            pointers = pointers,
            flags = 0,
            waitForFinish = isBoundary,
        )
        if (first.ok) {
            setSlots(displayId, nextSlots, downTimeMs)
            if (masked == TouchPointerSequence.ACTION_UP) {
                transport.onStreamEnded(displayId)
            }
            return InputControlUtils.TouchResult.DELIVERED
        }

        val failureReason = first.failureReason
        recordFailure(displayId, failureReason)

        if (!first.dispatcherDropped || !verifierRecoveryEnabled()) {
            if (!first.dispatcherDropped && !failureReason.isNullOrBlank()) {
                logWarnRateLimited(
                    displayId,
                    "FAIL_NON_DISPATCH",
                    "display=$displayId action=${actionName(masked)} failed reason=$failureReason",
                )
            }
            return first.result
        }

        return when (masked) {
            TouchPointerSequence.ACTION_DOWN ->
                recoverAndRetryDown(displayId, pointers, nextSlots, first)

            TouchPointerSequence.ACTION_POINTER_DOWN ->
                recoverFailedPointerDown(displayId, pointers, oldSlots, downTimeMs, first.result)

            TouchPointerSequence.ACTION_UP, TouchPointerSequence.ACTION_POINTER_UP -> {
                val cancelRes = sendCancel(
                    displayId = displayId,
                    pointers = pointers,
                    downTimeMs = downTimeMs,
                    waitForFinish = false,
                    isInternalRecovery = true,
                )
                displayStates.remove(displayId)
                if (cancelRes.ok) {
                    transport.onStreamEnded(displayId)
                }
                logWarnRateLimited(
                    displayId,
                    "UP_DESYNC",
                    "display=$displayId action=${actionName(masked)} dispatcher_dropped (verifier desync), " +
                        "cleanupCancelOk=${cancelRes.ok}",
                )
                first.result
            }

            else -> {
                logWarnRateLimited(
                    displayId,
                    "MOVE_REJECT",
                    "display=$displayId action=${actionName(masked)} dispatcher_dropped (verifier desync)",
                )
                first.result
            }
        }
    }

    private fun recoverAndRetryDown(
        displayId: Int,
        pointers: List<TouchPointerSequence.Pointer>,
        nextSlots: List<TouchPointerSequence.Pointer>,
        first: InjectResult,
    ): InputControlUtils.TouchResult {
        val now = transport.nextEventTimeMs()
        val fastCancel = sendCancel(displayId, pointers, now, waitForFinish = false, isInternalRecovery = true)
        if (fastCancel.ok) {
            if (first.elapsedMs >= RETRY_MAX_ELAPSED_MS) {
                logWarnRateLimited(
                    displayId,
                    "DOWN_TIMEOUT_CLEAN",
                    "display=$displayId action=DOWN timedOutOrSlow(${first.elapsedMs}ms), cleaned verifier via cancel",
                )
                return first.result
            }
            return retryDownAfterCancel(displayId, pointers, nextSlots, recoveryKind = "cancel_single")
        }

        if (!fastCancel.dispatcherDropped) {
            logWarnRateLimited(
                displayId,
                "DOWN_CANCEL_ERR",
                "display=$displayId action=DOWN dispatcher_dropped, cancel failed reason=${fastCancel.failureReason}",
            )
            return first.result
        }

        val stuckIds = queryStuckPointersRateLimited(displayId)
        // InputVerifier 记的是发给系统的 Android pointerId，不是调用方的 contact
        val requestedPointerId = pointers.first().pointerId
        if (stuckIds.isEmpty() || (stuckIds.size == 1 && stuckIds[0] == requestedPointerId)) {
            logWarnRateLimited(
                displayId,
                "DOWN_NO_STUCK",
                "display=$displayId action=DOWN dispatcher_dropped, fastCancel=false, stuckPointers=${stuckIds.size}",
            )
            return first.result
        }

        val stuckPointers = stuckIds.map { TouchPointerSequence.Pointer(contact = it, x = 0f, y = 0f, pointerId = it) }
        val dumpsysCancel = sendCancel(
            displayId = displayId,
            pointers = stuckPointers,
            downTimeMs = transport.nextEventTimeMs(),
            waitForFinish = false,
            isInternalRecovery = true,
        )
        if (!dumpsysCancel.ok) {
            logWarnRateLimited(
                displayId,
                "DOWN_DUMPSYS_CANCEL_FAIL",
                "display=$displayId action=DOWN dumpsys stuck=$stuckIds cancel failed reason=${dumpsysCancel.failureReason}",
            )
            return first.result
        }

        if (first.elapsedMs >= RETRY_MAX_ELAPSED_MS) {
            logWarnRateLimited(
                displayId,
                "DOWN_DUMPSYS_CLEAN_ONLY",
                "display=$displayId action=DOWN slow(${first.elapsedMs}ms), cleared stuck=$stuckIds without retry",
            )
            return first.result
        }

        return retryDownAfterCancel(
            displayId = displayId,
            pointers = pointers,
            nextSlots = nextSlots,
            recoveryKind = "cancel_dumpsys",
            stuckDetail = "stuck=$stuckIds",
        )
    }

    private fun retryDownAfterCancel(
        displayId: Int,
        pointers: List<TouchPointerSequence.Pointer>,
        nextSlots: List<TouchPointerSequence.Pointer>,
        recoveryKind: String,
        stuckDetail: String? = null,
    ): InputControlUtils.TouchResult {
        val retryTime = transport.nextEventTimeMs()
        val retry = transport.injectMotion(
            displayId = displayId,
            downTimeMs = retryTime,
            eventTimeMs = retryTime,
            actionMasked = TouchPointerSequence.ACTION_DOWN,
            changingIndex = 0,
            pointers = pointers,
            flags = 0,
            waitForFinish = true,
        )
        if (retry.ok) {
            setSlots(displayId, nextSlots, retryTime)
            recordRecovery(displayId, recoveryKind)
            val extra = if (stuckDetail != null) " ($stuckDetail)" else ""
            logInfoRateLimited(
                displayId,
                "RECOVERED_$recoveryKind",
                "display=$displayId action=DOWN recovered via $recoveryKind$extra",
            )
            return InputControlUtils.TouchResult.DELIVERED
        }

        recordFailure(displayId, retry.failureReason)
        // 重试仍失败时补发 CANCEL，避免 verifier 残留卡死指针
        val cleanupOk = if (retry.dispatcherDropped) {
            sendCancel(displayId, pointers, retryTime, waitForFinish = false, isInternalRecovery = true).ok
        } else {
            false
        }
        val extra = if (stuckDetail != null) " $stuckDetail" else ""
        logWarnRateLimited(
            displayId,
            "DOWN_RETRY_FAIL",
            "display=$displayId action=DOWN retry failed after $recoveryKind$extra " +
                "reason=${retry.failureReason ?: "unknown"} cleanupCancelOk=$cleanupOk",
        )
        return retry.result
    }

    private fun recoverFailedPointerDown(
        displayId: Int,
        pointers: List<TouchPointerSequence.Pointer>,
        oldSlots: List<TouchPointerSequence.Pointer>,
        downTimeMs: Long,
        result: InputControlUtils.TouchResult,
    ): InputControlUtils.TouchResult {
        val cancelNew = sendCancel(displayId, pointers, downTimeMs, waitForFinish = false, isInternalRecovery = true)
        var cancelOldOk = false
        var cancelDumpsysOk = false
        if (!cancelNew.ok && cancelNew.dispatcherDropped) {
            if (oldSlots.isNotEmpty()) {
                cancelOldOk = sendCancel(displayId, oldSlots, downTimeMs, waitForFinish = false, isInternalRecovery = true).ok
            }
            if (!cancelOldOk) {
                val stuckIds = queryStuckPointersRateLimited(displayId)
                if (stuckIds.isNotEmpty()) {
                    val stuckPointers = stuckIds.map {
                        TouchPointerSequence.Pointer(contact = it, x = 0f, y = 0f, pointerId = it)
                    }
                    cancelDumpsysOk = sendCancel(
                        displayId = displayId,
                        pointers = stuckPointers,
                        downTimeMs = downTimeMs,
                        waitForFinish = false,
                        isInternalRecovery = true,
                    ).ok
                }
            }
        }
        displayStates.remove(displayId)
        if (cancelNew.ok || cancelOldOk || cancelDumpsysOk) {
            transport.onStreamEnded(displayId)
        }
        logWarnRateLimited(
            displayId,
            "POINTER_DOWN_FAIL",
            "display=$displayId action=POINTER_DOWN dispatcher_dropped, reconciled " +
                "cancelNewOk=${cancelNew.ok} cancelOldOk=$cancelOldOk cancelDumpsysOk=$cancelDumpsysOk",
        )
        return result
    }

    private fun sendCancel(
        displayId: Int,
        pointers: List<TouchPointerSequence.Pointer>,
        downTimeMs: Long,
        waitForFinish: Boolean,
        isInternalRecovery: Boolean = false,
    ): InjectResult {
        val now = transport.nextEventTimeMs()
        val effectiveDownTime = if (downTimeMs > 0L) downTimeMs else now
        return transport.injectMotion(
            displayId = displayId,
            downTimeMs = effectiveDownTime,
            eventTimeMs = now,
            actionMasked = TouchPointerSequence.ACTION_CANCEL,
            changingIndex = 0,
            pointers = pointers,
            flags = FLAG_CANCELED,
            waitForFinish = waitForFinish,
            isInternalRecovery = isInternalRecovery,
        )
    }

    private fun queryStuckPointersRateLimited(displayId: Int): List<Int> {
        val now = transport.uptimeMillis()
        val last = lastDumpsysMsByDisplay[displayId]
        if (last != null && now - last < DUMPSYS_COOLDOWN_MS) {
            return emptyList()
        }
        lastDumpsysMsByDisplay[displayId] = now
        return transport.queryStuckPointers(displayId)
    }

    private fun setSlots(
        displayId: Int,
        nextSlots: List<TouchPointerSequence.Pointer>,
        downTimeMs: Long,
    ) {
        if (nextSlots.isEmpty()) {
            displayStates.remove(displayId)
            return
        }
        val state = displayStates.getOrPut(displayId) { DisplayState() }
        state.slots = nextSlots
        state.gestureDownTimeMs = downTimeMs
    }

    private fun recordFailure(displayId: Int, reason: String?) {
        if (reason.isNullOrBlank()) return
        diagnosticsByDisplay.getOrPut(displayId) { MutableDiagnostics() }.lastFailureReason = reason
    }

    private fun recordRecovery(displayId: Int, kind: String) {
        val diag = diagnosticsByDisplay.getOrPut(displayId) { MutableDiagnostics() }
        diag.recovered = true
        diag.recoveryKind = kind
    }

    private fun logWarnRateLimited(displayId: Int, category: String, message: String) {
        if (shouldLog(displayId, "W:$category")) {
            transport.logWarn(message)
        }
    }

    private fun logInfoRateLimited(displayId: Int, category: String, message: String) {
        if (shouldLog(displayId, "I:$category")) {
            transport.logInfo(message)
        }
    }

    private fun shouldLog(displayId: Int, category: String): Boolean {
        val now = transport.uptimeMillis()
        val key = "$displayId:$category"
        val last = lastLogMsByKey[key]
        if (last != null && now - last < LOG_COOLDOWN_MS) {
            return false
        }
        lastLogMsByKey[key] = now
        return true
    }

    private fun without(
        pointers: List<TouchPointerSequence.Pointer>,
        index: Int,
    ): List<TouchPointerSequence.Pointer> =
        ArrayList<TouchPointerSequence.Pointer>(pointers.size - 1).apply {
            for (i in pointers.indices) {
                if (i != index) add(pointers[i])
            }
        }

    private fun actionName(masked: Int): String = when (masked) {
        TouchPointerSequence.ACTION_DOWN -> "DOWN"
        TouchPointerSequence.ACTION_UP -> "UP"
        TouchPointerSequence.ACTION_MOVE -> "MOVE"
        TouchPointerSequence.ACTION_CANCEL -> "CANCEL"
        TouchPointerSequence.ACTION_POINTER_DOWN -> "POINTER_DOWN"
        TouchPointerSequence.ACTION_POINTER_UP -> "POINTER_UP"
        else -> "ACTION_$masked"
    }

    companion object {
        const val FLAG_CANCELED = 0x20 // MotionEvent.FLAG_CANCELED (API 33+)
        const val RETRY_MAX_ELAPSED_MS = 2_000L
        const val DUMPSYS_COOLDOWN_MS = 2_000L
        const val LOG_COOLDOWN_MS = 3_000L // 节流防多步失败刷日志泄露解锁步数
    }
}
