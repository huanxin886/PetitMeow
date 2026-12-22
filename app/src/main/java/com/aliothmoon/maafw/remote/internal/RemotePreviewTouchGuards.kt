package com.aliothmoon.maafw.remote.internal

import android.view.Display
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.third.Ln
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.roundToInt

/**
 * 蓄力按住并截帧手势状态机（纯 JVM 可测）：
 * 存在目标位移时严格在 `DOWN` 后先静止等待 [holdBeforeDragMs]（默认 260ms，越过 250ms 长按蓄力门槛），
 * 再分 4 步平滑 `MOVE` 到目标位置并等待 [holdMs] 截帧，避免 15ms 过早拖动触发滑屏转镜。
 */
internal fun executeHoldAndSaveDisplayFrame(
    startX: Int,
    startY: Int,
    moveToX: Int,
    moveToY: Int,
    holdBeforeDragMs: Int,
    holdMs: Int,
    releaseAfter: Boolean,
    clampCoord: (Int, Int) -> Pair<Int, Int>,
    touchDown: (x: Int, y: Int) -> Boolean,
    touchMove: (x: Int, y: Int) -> Unit,
    touchUp: (x: Int, y: Int) -> Unit,
    sleepMs: (Long) -> Unit,
    captureFrame: () -> Boolean,
): Boolean {
    val (sx, sy) = clampCoord(startX, startY)
    if (!touchDown(sx, sy)) {
        return false
    }
    var curX = sx
    var curY = sy
    var released = false
    var shouldRelease = releaseAfter
    return try {
        if (moveToX >= 0 && moveToY >= 0) {
            val (mx, my) = clampCoord(moveToX, moveToY)
            if (mx != sx || my != sy) {
                val safePreDragMs = holdBeforeDragMs
                    .coerceIn(0, RemoteServiceImpl.MAX_HOLD_BEFORE_DRAG_MS)
                    .toLong()
                if (safePreDragMs > 0L) {
                    sleepMs(safePreDragMs)
                }
                val dragSteps = 4
                for (i in 1..dragSteps) {
                    val t = i.toDouble() / dragSteps
                    curX = (sx + (mx - sx) * t).roundToInt()
                    curY = (sy + (my - sy) * t).roundToInt()
                    sleepMs(15L)
                    touchMove(curX, curY)
                }
            }
        }
        val safeHold = holdMs.coerceIn(0, RemoteServiceImpl.MAX_TOUCH_DURATION_MS).toLong()
        if (safeHold > 0L) {
            sleepMs(safeHold)
        }
        val saved = captureFrame()
        if (!saved) {
            shouldRelease = true
            return false
        }
        if (releaseAfter) {
            touchUp(curX, curY)
            released = true
        }
        true
    } catch (t: Throwable) {
        shouldRelease = true
        if (t is InterruptedException) Thread.currentThread().interrupt()
        false
    } finally {
        if (shouldRelease && !released) {
            touchUp(curX, curY)
        }
    }
}

/** 08-F 预览 DOWN 入口纯调度函数：申请 PREVIEW 租约并在底层注入失败时立即归还，避免幽灵占位。 */
internal inline fun executePreviewTouchDown(
    leaseManager: InputLeaseManager,
    contact: Int,
    onRejected: (InputLeaseOwner?) -> Unit = {},
    onAccepted: () -> Boolean,
): Boolean {
    val lease = leaseManager.tryAcquirePreviewContact(contact)
    if (lease == null) {
        onRejected(leaseManager.activeOwnerOf(contact))
        return false
    }
    val delivered = try {
        onAccepted()
    } catch (t: Throwable) {
        leaseManager.release(lease)
        throw t
    }
    if (!delivered) {
        leaseManager.release(lease)
    }
    return delivered
}

/** 08-F 预览 MOVE 入口纯调度函数：仅当该槽位归属 PREVIEW 时放行。 */
internal inline fun executePreviewTouchMove(
    leaseManager: InputLeaseManager,
    contact: Int,
    onMove: () -> Unit,
): Boolean {
    if (!leaseManager.canPreviewMove(contact)) return false
    onMove()
    return true
}

/** 08-F 预览 UP 入口纯调度函数：仅当该槽位归属 PREVIEW 时释放并抬指，绝不误抬工具/自动任务触点。 */
internal inline fun executePreviewTouchUp(
    leaseManager: InputLeaseManager,
    contact: Int,
    onUp: () -> Unit,
): Boolean {
    if (!leaseManager.releasePreviewContact(contact)) return false
    onUp()
    return true
}

/** 精准释放残留 PREVIEW 触点：只对 PREVIEW 占用的槽位逐个补发 touchUp，严禁发影响自动任务的全量 ACTION_CANCEL。 */
internal inline fun executeReleaseStrandedPreviewTouches(
    leaseManager: InputLeaseManager,
    onUp: (contact: Int) -> Unit,
): Set<Int> {
    val stranded = leaseManager.releaseByOwner(InputLeaseOwner.PREVIEW)
    for (contact in stranded) {
        onUp(contact)
    }
    return stranded
}

/**
 * 自动化触控清理纯调度函数（纯 JVM 可测）：
 * 仅释放 `AUTOMATION` 租约，活跃 `PREVIEW` 手操期间绝不发全量 ACTION_CANCEL。
 */
internal fun executeReleaseAutomationTouches(
    runId: String?,
    displayId: Int,
    leaseManager: InputLeaseManager,
    abortPendingAutomationAttempts: () -> Unit,
    hasActiveContacts: () -> Boolean,
    releaseContact: (contact: Int, displayId: Int) -> Boolean,
    cancelDisplay: (displayId: Int) -> Boolean,
    logWarn: (String) -> Unit = Ln::w,
): Boolean {
    abortPendingAutomationAttempts()
    val automationContacts = leaseManager.releaseByOwner(InputLeaseOwner.AUTOMATION)
    val hasActivePreview = leaseManager.activeContactCount(InputLeaseOwner.PREVIEW) > 0
    val hasActiveNonAutomation = leaseManager.hasActiveNonAutomationLeases()

    if (displayId < Display.DEFAULT_DISPLAY) {
        val strandedWithoutDisplay = automationContacts.isNotEmpty() || (!hasActiveNonAutomation && hasActiveContacts())
        if (strandedWithoutDisplay) {
            logWarn(
                "${RemoteServiceImpl.TAG}: releaseAutomationTouches skipped on invalid displayId=$displayId" +
                    " runId=$runId automationContacts=$automationContacts",
            )
            return false
        }
        return true
    }

    var allReleased = true
    for (contact in automationContacts) {
        if (!releaseContact(contact, displayId)) {
            allReleased = false
            logWarn(
                "${RemoteServiceImpl.TAG}: releaseAutomationTouches failed to lift contact=$contact" +
                    " on displayId=$displayId runId=$runId",
            )
        }
    }

    // 活跃预览手操期间绝不发全量 ACTION_CANCEL，避免强杀用户正在按住的手指
    if (hasActivePreview) {
        return allReleased
    }

    // 无非自动化活跃租约且进程槽位仍有残留（如主屏无租约直注或单槽抬指未送达），用全量 CANCEL 收口
    if (!hasActiveNonAutomation && (!allReleased || hasActiveContacts())) {
        val cancelled = cancelDisplay(displayId)
        if (!cancelled) {
            logWarn(
                "${RemoteServiceImpl.TAG}: releaseAutomationTouches fallback cancel failed" +
                    " on displayId=$displayId runId=$runId",
            )
        }
        return cancelled
    }
    return allReleased
}

internal data class CompletedPreviewShellGesture(
    val displayId: Int,
    val displayGeneration: Long = 0L,
    val previewToken: Long = 0L,
    val startedDuringAutomation: Boolean = false,
    val startX: Int,
    val startY: Int,
    val endX: Int,
    val endY: Int,
    val durationMs: Long,
    val moveCount: Int,
    val allowSticky: Boolean = false,
)

/**
 * 预览手动触控单指 shell 兜底状态跟踪器（纯 JVM 可测）。
 */
internal class PreviewShellGestureTracker {
    private data class Pending(
        val displayId: Int,
        val displayGeneration: Long,
        val previewToken: Long,
        val startedDuringAutomation: Boolean,
        val allowSticky: Boolean,
        val startX: Int,
        val startY: Int,
        var lastX: Int,
        var lastY: Int,
        val downUptimeMs: Long,
        var moveCount: Int = 0,
    )

    private val pending = ConcurrentHashMap<Int, Pending>()
    private val epoch = AtomicLong(1L)
    private val dropCounterLock = Any()
    private var dropCounterDisplayId: Int = -1
    private var dropCounterDisplayGeneration: Long = -1L
    private var consecutivePreviewDrops: Int = 0

    fun currentToken(): Long = epoch.get()

    fun consecutiveDropCount(): Int = synchronized(dropCounterLock) { consecutivePreviewDrops }

    private fun resetPreviewDrops() {
        synchronized(dropCounterLock) {
            dropCounterDisplayId = -1
            dropCounterDisplayGeneration = -1L
            consecutivePreviewDrops = 0
        }
    }

    private fun recordPreviewDrop(displayId: Int, displayGeneration: Long): Int {
        synchronized(dropCounterLock) {
            if (dropCounterDisplayId != displayId || dropCounterDisplayGeneration != displayGeneration) {
                dropCounterDisplayId = displayId
                dropCounterDisplayGeneration = displayGeneration
                consecutivePreviewDrops = 0
            }
            if (consecutivePreviewDrops < Int.MAX_VALUE) {
                consecutivePreviewDrops += 1
            }
            return consecutivePreviewDrops
        }
    }

    /** 清空在途记录与预览连续丢弃计数，并递增预览令牌使已排队但尚未发射的异步 shell 手势立即作废。 */
    fun invalidateAll(): Long {
        pending.clear()
        resetPreviewDrops()
        return epoch.incrementAndGet()
    }

    fun onDown(
        displayId: Int,
        contact: Int,
        x: Int,
        y: Int,
        nowUptimeMs: Long,
        activePreviewContactCount: Int = 1,
        isStickyDisplay: (Int) -> Boolean,
        isDisplayPresent: (Int) -> Boolean,
        directDown: (x: Int, y: Int, contact: Int, displayId: Int) -> InputControlUtils.TouchResult,
        shouldFallback: (displayId: Int, securityException: Boolean, consecutivePreviewDrops: Int) -> Boolean = { did, secEx, drops ->
            ShellTouchFallback.shouldFallbackOnDirectFailure(
                did,
                secEx,
                drops,
                ShellTouchFallback.PREVIEW_CONSECUTIVE_DROP_FALLBACK_THRESHOLD,
            )
        },
        logFallbackSwitch: (displayId: Int, securityException: Boolean, consecutivePreviewDrops: Int) -> Unit = { _, _, _ -> },
        isSecurityException: () -> Boolean = { false },
        displayGeneration: Long = 0L,
        startedDuringAutomation: Boolean = false,
    ): Boolean {
        pending.remove(contact)
        val token = epoch.get()
        val singleFingerPreview = activePreviewContactCount <= 1 && pending.isEmpty()
        // 仅明确因 INJECT_EVENTS 权限拒绝锁定粘性的虚拟屏才跳过 directDown
        if (displayId > 0 && singleFingerPreview && isStickyDisplay(displayId)) {
            if (!isDisplayPresent(displayId)) return false
            pending[contact] = Pending(
                displayId = displayId,
                displayGeneration = displayGeneration,
                previewToken = token,
                startedDuringAutomation = startedDuringAutomation,
                allowSticky = true,
                startX = x,
                startY = y,
                lastX = x,
                lastY = y,
                downUptimeMs = nowUptimeMs,
            )
            return true
        }
        val res = directDown(x, y, contact, displayId)
        if (res == InputControlUtils.TouchResult.DELIVERED) {
            resetPreviewDrops()
            return true
        }
        if (res == InputControlUtils.TouchResult.DROPPED && singleFingerPreview && displayId > 0) {
            val secEx = isSecurityException()
            val consecutiveDrops = if (secEx) 0 else recordPreviewDrop(displayId, displayGeneration)
            if (shouldFallback(displayId, secEx, consecutiveDrops)) {
                val stickyEligible = secEx || isStickyDisplay(displayId)
                pending[contact] = Pending(
                    displayId = displayId,
                    displayGeneration = displayGeneration,
                    previewToken = token,
                    startedDuringAutomation = startedDuringAutomation,
                    allowSticky = stickyEligible,
                    startX = x,
                    startY = y,
                    lastX = x,
                    lastY = y,
                    downUptimeMs = nowUptimeMs,
                )
                logFallbackSwitch(displayId, secEx, consecutiveDrops)
                return true
            }
        }
        return false
    }

    fun onMove(contact: Int, x: Int, y: Int): Boolean {
        val current = pending[contact] ?: return false
        current.lastX = x
        current.lastY = y
        current.moveCount++
        return true
    }

    fun onUp(contact: Int, x: Int, y: Int, nowUptimeMs: Long): CompletedPreviewShellGesture? {
        val current = pending.remove(contact) ?: return null
        return CompletedPreviewShellGesture(
            displayId = current.displayId,
            displayGeneration = current.displayGeneration,
            previewToken = current.previewToken,
            startedDuringAutomation = current.startedDuringAutomation,
            startX = current.startX,
            startY = current.startY,
            endX = x,
            endY = y,
            durationMs = (nowUptimeMs - current.downUptimeMs).coerceAtLeast(1L),
            moveCount = current.moveCount,
            allowSticky = current.allowSticky,
        )
    }

    /** 异步发射前核验冻结的屏号、虚拟屏代次、预览令牌及自动任务并发冲突（T04）。 */
    fun isGestureValidForDispatch(
        gesture: CompletedPreviewShellGesture,
        destroyed: Boolean,
        isBackgroundMode: Boolean,
        activeDisplayId: Int,
        activeDisplayGeneration: Long,
        isAutomationRunning: Boolean,
        activeAutomationContacts: Int = 0,
    ): Boolean {
        if (destroyed || !isBackgroundMode) return false
        if (gesture.displayId <= 0 || activeDisplayId != gesture.displayId) return false
        if (gesture.displayGeneration <= 0L || activeDisplayGeneration != gesture.displayGeneration) return false
        if (gesture.previewToken != epoch.get()) return false
        if (activeAutomationContacts > 0) return false
        if (!gesture.startedDuringAutomation && isAutomationRunning) return false
        return true
    }

    fun clear() {
        invalidateAll()
    }
}
