package com.aliothmoon.maafw.remote.internal

import android.os.SystemClock
import android.view.Display
import android.view.MotionEvent
import android.view.Surface
import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.remote.PreviewCoordinateGuard
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/** L4 受控目标应用重启的进程内只读遥测快照，供 AIDL #132 与 `display.json` 共用。 */
internal data class L4RecoveryTelemetrySnapshot(
    val triggerCount: Long = 0L,
    val lastReason: String = "",
    val recreatedVd: Boolean = false,
    val prevDisplayGeneration: Long = 0L,
    val newDisplayGeneration: Long = 0L,
    val lastTriggerElapsedMs: Long = -1L,
)

/**
 * 特权进程预览 Surface、保活租约、手动预览触控与虚拟屏输入/僵死帧恢复协调器。
 *
 * 从 [RemoteServiceImpl] 拆出以使 Binder 门面保持薄委托（<= 800 行），同时保持
 * `keepAliveLock` 锁序、预览防抖、InputLease 租约隔离与原地同代恢复语义 100% 不变。
 */
internal class RemotePreviewSessionCoordinator(
    private val virtualDisplayMode: AtomicInteger,
    private val destroyed: AtomicBoolean,
    private val isTaskRunning: () -> Boolean,
    private val stopRunnerForFailure: (errorCode: String, reason: String) -> Unit,
    private val releaseAutomationTouches: (runId: String?, displayId: Int) -> Boolean,
    private val onAutomationStopRequested: () -> Unit,
    private val setPreviewSurfaceNative: (Surface?) -> Unit = NativeBridgeLib::setPreviewSurface,
) {
    private val tag = RemoteServiceImpl.TAG
    private val keepAliveLock = Any()
    private var previewKeepAlive = false
    private var previewHeld = false
    private var previewSurfaceAttached = false
    private var ownGroupDetachGraceUntilMs = 0L
    private var compatDetachGraceUntilMs = 0L
    private var previewDetachSeq = 0L
    private var pendingDetachFuture: ScheduledFuture<*>? = null
    private val compatManualKeepAliveLease = CompatManualKeepAliveLease()

    private val previewDetachExecutor: ScheduledExecutorService = Executors.newSingleThreadScheduledExecutor { runnable ->
        Thread(runnable, "preview-detach-debounce").apply { isDaemon = true }
    }
    private val previewShellExecutor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "preview-shell-touch").apply { isDaemon = true }
    }
    private val inputRecoveryExecutor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "vd-input-recovery").apply { isDaemon = true }
    }

    val staleFrameGuardActive = AtomicBoolean(false)
    val pendingVirtualDisplayRecreate = AtomicBoolean(false)
    val inputLease = InputLeaseManager(isAutomationRunning = isTaskRunning)
    val previewShellTracker = PreviewShellGestureTracker()

    private val staleRecoveryInProgress = AtomicBoolean(false)
    private val lastControlledRecoveryOutcome = AtomicReference<ControlledRecoveryOutcome?>(null)
    private val previewCoordGuard = PreviewCoordinateGuard()
    private val inputRecoveryScheduled = AtomicBoolean(false)
    private val l4TelemetryLock = Any()
    private var l4TriggerCount: Long = 0L
    private var l4LastReason: String = ""
    private var l4RecreatedVd: Boolean = false
    private var l4PrevDisplayGeneration: Long = 0L
    private var l4NewDisplayGeneration: Long = 0L
    private var l4LastTriggerElapsedMs: Long = -1L

    @Volatile private var previewThermalThrottle = false
    @Volatile private var previewThermalCritical = false
    @Volatile private var previewPipOrHidden = false
    @Volatile private var previewAppStaleBlocked = false

    private val vdInputRecoverer = VirtualDisplayInputRecoverer(
        abortPendingAutomationAttempts = DriverClass::abortPendingAutomationAttempts,
        cancelVirtualDisplayTouches = InputControlUtils::cancelWithResult,
        clearStuckVerifierPointers = InputControlUtils::clearStuckVerifierPointers,
        releaseAutomationLease = { inputLease.releaseByOwner(InputLeaseOwner.AUTOMATION) },
        sendUserActivity = { vdId ->
            runCatching {
                ServiceManager.getPowerManager().userActivity(vdId)
                true
            }.getOrDefault(false)
        },
        focusTargetTaskOrRepin = { vdId ->
            if (destroyed.get() || vdId <= Display.DEFAULT_DISPLAY || vdId != activeVirtualDisplayId()) {
                false
            } else {
                val pkg = resolveActiveVirtualDisplayPackage(vdId)
                ActivityUtils.focusTargetTaskOnDisplay(pkg, vdId)
            }
        },
        setWindowFocusedDisplay = { id ->
            runCatching { ServiceManager.getWindowManager().setFocusedDisplay(id) }.getOrDefault(false)
        },
        setInputFocusedDisplay = { id ->
            runCatching { ServiceManager.getInputManager().setFocusedDisplay(id) }.getOrDefault(false)
        },
        syncInputTransactions = {
            runCatching { ServiceManager.getWindowManager().syncInputTransactions() }.getOrDefault(false)
        },
        shouldProtectPrimaryFocus = {
            !VirtualDisplayManager.isFocusBoostEnabled() &&
                runCatching { ServiceManager.getPowerManager().isScreenOn(Display.DEFAULT_DISPLAY) }.getOrDefault(true)
        },
        isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
        clearStickyDisplayIfMatches = ShellTouchFallback::clearStickyDisplayIfMatches,
        dispatchNonStickyProbe = { vdId ->
            RemoteDisplayControlHelper.dispatchNonStickyInputProbe(vdId, activeVirtualDisplayId(), destroyed.get())
        },
        markVirtualDisplayNeedsRecreate = { pendingVirtualDisplayRecreate.set(true) },
        isUntrustedOrSharedGroupDisplay = BackgroundDisplay::isUntrustedOrSharedGroupActive,
    )

    fun activeVirtualDisplayId(): Int {
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return DefaultDisplayConfig.DISPLAY_NONE
        val id = BackgroundDisplay.displayId()
        return if (id > 0) id else DefaultDisplayConfig.DISPLAY_NONE
    }

    fun backgroundDisplayId(): Int? = BackgroundDisplay.displayId().takeIf {
        virtualDisplayMode.get() == DisplayMode.BACKGROUND && it > Display.DEFAULT_DISPLAY
    }

    fun resolveActiveVirtualDisplayPackage(virtualDisplayId: Int): String? {
        val tracked = AppWatchdog.targetPackage?.trim()?.takeIf(String::isNotEmpty)
        if (tracked != null) return tracked
        val occupied = ActivityUtils.probeDisplay(virtualDisplayId) as? ActivityUtils.DisplayOccupancy.Occupied
        return occupied?.topPackage?.trim()?.takeIf(String::isNotEmpty)
    }

    fun isPreviewSurfaceAttached(): Boolean = synchronized(keepAliveLock) { previewSurfaceAttached }

    fun snapshotInputRecovery(): InputRecoverySnapshot = vdInputRecoverer.snapshotDiagnostics()

    fun snapshotL4Recovery(): L4RecoveryTelemetrySnapshot = synchronized(l4TelemetryLock) {
        L4RecoveryTelemetrySnapshot(
            triggerCount = l4TriggerCount,
            lastReason = l4LastReason,
            recreatedVd = l4RecreatedVd,
            prevDisplayGeneration = l4PrevDisplayGeneration,
            newDisplayGeneration = l4NewDisplayGeneration,
            lastTriggerElapsedMs = l4LastTriggerElapsedMs,
        )
    }

    fun recordL4Recovery(
        reason: String,
        recreatedVd: Boolean,
        prevDisplayGeneration: Long,
        newDisplayGeneration: Long,
        nowElapsedMs: Long = SystemClock.elapsedRealtime(),
    ) {
        synchronized(l4TelemetryLock) {
            l4TriggerCount += 1L
            l4LastReason = reason.trim().take(96)
            l4RecreatedVd = recreatedVd
            l4PrevDisplayGeneration = prevDisplayGeneration
            l4NewDisplayGeneration = newDisplayGeneration
            l4LastTriggerElapsedMs = nowElapsedMs
        }
    }

    fun resetInputRecoveryWindowForL4() {
        vdInputRecoverer.resetWindowForDisplayChange()
    }

    fun resetBeforeRunStart() {
        lastControlledRecoveryOutcome.set(null)
    }

    fun onBackgroundDisplayStopped() {
        pendingVirtualDisplayRecreate.set(false)
        staleFrameGuardActive.set(false)
        previewShellTracker.clear()
        vdInputRecoverer.resetWindowForDisplayChange()
        DriverClass.abortPendingAutomationAttempts()
        inputLease.releaseAll()
        synchronized(keepAliveLock) {
            previewDetachSeq++
            pendingDetachFuture?.cancel(false)
            pendingDetachFuture = null
            previewSurfaceAttached = false
            previewKeepAlive = false
            ownGroupDetachGraceUntilMs = 0L
            compatDetachGraceUntilMs = 0L
            compatManualKeepAliveLease.clear()
            syncUserActivityKeepAliveLocked()
        }
        VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        NativeBridgeLib.setBgrConsumerActive(false)
    }

    fun syncBgrConsumerActive() {
        val active = synchronized(keepAliveLock) {
            computeBgrConsumerActive(
                isTaskRunning = isTaskRunning(),
                isStaleGuardActive = staleFrameGuardActive.get(),
                isPreviewAttached = previewKeepAlive,
                isBackgroundMode = virtualDisplayMode.get() == DisplayMode.BACKGROUND,
            )
        }
        NativeBridgeLib.setBgrConsumerActive(active)
    }

    fun syncUserActivityKeepAlive() = synchronized(keepAliveLock) { syncUserActivityKeepAliveLocked() }

    private fun syncUserActivityKeepAliveLocked(nowElapsedMs: Long = SystemClock.elapsedRealtime()) {
        val leaseActive = previewKeepAlive && compatManualKeepAliveLease.isActive(nowElapsedMs)
        val leaseExpiry = if (leaseActive) compatManualKeepAliveLease.expiresAtMs else PowerController.NO_EXPIRY
        val decision = PowerController.resolveKeepAliveDecision(
            displayId = backgroundDisplayId(),
            taskKeepAlive = isTaskRunning(),
            previewKeepAlive = previewKeepAlive || previewHeld,
            manualControlActive = leaseActive,
            manualLeaseExpiresAtMs = leaseExpiry,
            detachGraceExpiresAtMs = ownGroupDetachGraceUntilMs,
            compatDetachGraceExpiresAtMs = compatDetachGraceUntilMs,
        )
        if (decision != null) {
            PowerController.startUserActivityKeepAlive(decision.displayId, decision.mode, decision.expiresAtElapsedMs)
        } else {
            PowerController.stopUserActivityKeepAlive()
        }
    }

    /** App 前台持有空闲虚拟屏续命开关（停投离页期间避免 Android 14/15 独立显示组休眠后叫不醒） */
    fun setPreviewHeld(held: Boolean) = synchronized(keepAliveLock) {
        previewHeld = held
        syncUserActivityKeepAliveLocked()
    }

    private fun noteManualTouchInteraction() {
        val now = SystemClock.elapsedRealtime()
        synchronized(keepAliveLock) {
            if (!previewKeepAlive) return
            if (compatManualKeepAliveLease.renewOnTouch(now)) syncUserActivityKeepAliveLocked(now)
        }
    }

    fun pushPreviewGuardStateToNative() {
        NativeBridgeLib.setPreviewGuardState(
            previewThermalThrottle,
            previewThermalCritical,
            previewPipOrHidden,
            previewAppStaleBlocked || staleFrameGuardActive.get(),
        )
    }

    fun setPreviewGuardState(
        thermalThrottle: Boolean,
        thermalCritical: Boolean,
        pipOrHidden: Boolean,
        staleGuardBlocked: Boolean,
    ) {
        previewThermalThrottle = thermalThrottle
        previewThermalCritical = thermalCritical
        previewPipOrHidden = pipOrHidden
        previewAppStaleBlocked = staleGuardBlocked
        pushPreviewGuardStateToNative()
    }

    fun setMonitorSurface(surface: Surface?) {
        val attached = surface != null
        if (surface != null && destroyed.get()) {
            // 销毁态拒绝挂载新预览 Surface，避免在 shutdownPreview() 后重启原生渲染线程
            runCatching { surface.release() }
                .onFailure { Ln.w("$tag: release ignored preview surface proxy failed: ${it.message}") }
            return
        }
        Ln.i("$tag: setMonitorSurface($attached)")
        try {
            setPreviewSurfaceNative(surface)
        } finally {
            // Binder 反序列化会新建 Surface 代理，native 已由 ANativeWindow_fromSurface 增持引用
            runCatching { surface?.release() }
                .onFailure { Ln.w("$tag: release preview surface proxy failed: ${it.message}") }
        }
        if (attached) {
            val activeVdId: Int?
            synchronized(keepAliveLock) {
                previewSurfaceAttached = true
                previewDetachSeq++
                pendingDetachFuture?.cancel(false)
                pendingDetachFuture = null
                ownGroupDetachGraceUntilMs = 0L
                compatDetachGraceUntilMs = 0L
                previewKeepAlive = true
                compatManualKeepAliveLease.grant(SystemClock.elapsedRealtime())
                activeVdId = backgroundDisplayId()
                activeVdId?.let { PowerController.ensureDisplayAwake(it) }
                syncUserActivityKeepAliveLocked()
            }
            activeVdId?.let { VirtualDisplayManager.applyFocusBoostIfEnabled(it) }
            syncBgrConsumerActive()
            syncPreviewFpsMonitor(
                previewAttached = true,
                isTaskRunning = isTaskRunning(),
                activeBackgroundDisplayId = activeVdId,
                resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
                ensureFpsStarted = GameFpsMonitor::ensureStarted,
                stopFps = GameFpsMonitor::stop,
            )
            return
        }

        releaseStrandedPreviewTouches()
        if (!isTaskRunning()) VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        var scheduled = false
        val detachToken = synchronized(keepAliveLock) {
            previewSurfaceAttached = false
            pendingDetachFuture?.cancel(false)
            pendingDetachFuture = null
            val nextSeq = ++previewDetachSeq
            if (!destroyed.get()) {
                val future = runCatching {
                    previewDetachExecutor.schedule(
                        { commitDebouncedPreviewDetach(nextSeq) },
                        RemoteServiceImpl.PREVIEW_DETACH_DEBOUNCE_MS,
                        TimeUnit.MILLISECONDS,
                    )
                }.getOrNull()
                pendingDetachFuture = future
                scheduled = future != null
            }
            nextSeq
        }
        if (!scheduled) commitDebouncedPreviewDetach(detachToken)
    }

    private fun commitDebouncedPreviewDetach(expectedSeq: Long) {
        val vdId = backgroundDisplayId()
        val hasLiveGame = vdId != null && !isTaskRunning() && resolveActiveVirtualDisplayPackage(vdId) != null
        val groupId = if (hasLiveGame) PowerController.queryDisplayGroupId(vdId) else -1
        val graceDurationMs = if (hasLiveGame && !destroyed.get()) {
            VirtualDisplayManager.resolveDetachGraceDurationMs(groupId)
        } else {
            0L
        }
        val committed = synchronized(keepAliveLock) {
            if (previewDetachSeq != expectedSeq || previewSurfaceAttached) return@synchronized false
            pendingDetachFuture = null
            previewKeepAlive = false
            compatManualKeepAliveLease.clear()
            val now = SystemClock.elapsedRealtime()
            ownGroupDetachGraceUntilMs = if (groupId > 0 && graceDurationMs > 0L) now + graceDurationMs else 0L
            compatDetachGraceUntilMs = if (groupId == 0 && graceDurationMs > 0L) now + graceDurationMs else 0L
            syncUserActivityKeepAliveLocked(now)
            true
        }
        if (!committed) return
        VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        syncBgrConsumerActive()
        syncPreviewFpsMonitor(
            previewAttached = false,
            isTaskRunning = isTaskRunning(),
            activeBackgroundDisplayId = backgroundDisplayId(),
            resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
            ensureFpsStarted = GameFpsMonitor::ensureStarted,
            stopFps = GameFpsMonitor::stop,
        )
    }

    fun touchDown(x: Int, y: Int, contact: Int) = withVirtualDisplay { displayId ->
        if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
        val displayGeneration = BackgroundDisplay.displayGeneration()
        val (maxW, maxH) = RemoteDisplayControlHelper.resolveTouchClampBounds()
        if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) previewShellTracker.invalidateAll()
        val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
        val startedDuringAutomation = isTaskRunning()
        executePreviewTouchDown(
            leaseManager = inputLease,
            contact = contact,
            onRejected = { owner ->
                Ln.w(
                    "$tag: preview touchDown rejected by InputLease contact=$contact owner=$owner" +
                        " reason=${inputLease.previewTouchLastRejectionReason()}" +
                        " count=${inputLease.previewTouchRejectedByLeaseCount()}",
                )
            },
            onAccepted = {
                noteManualTouchInteraction()
                val accepted = previewShellTracker.onDown(
                    displayId = displayId,
                    contact = contact,
                    x = clampedX,
                    y = clampedY,
                    nowUptimeMs = SystemClock.uptimeMillis(),
                    activePreviewContactCount = inputLease.activeContactCount(InputLeaseOwner.PREVIEW),
                    isStickyDisplay = ShellTouchFallback::isStickyForDisplay,
                    isDisplayPresent = InputControlUtils::isDisplayPresentForFallback,
                    directDown = { dx, dy, c, did -> InputControlUtils.down(dx, dy, c, did) },
                    shouldFallback = { did, secEx, previewDrops ->
                        ShellTouchFallback.shouldFallbackOnDirectFailure(
                            did,
                            secEx,
                            previewDrops,
                            ShellTouchFallback.PREVIEW_CONSECUTIVE_DROP_FALLBACK_THRESHOLD,
                        )
                    },
                    logFallbackSwitch = { did, secEx, previewDrops ->
                        val diag = InputControlUtils.getDiagnostics()
                        Ln.w(
                            "$tag: preview touchDown switched to shell fallback" +
                                " contact=$contact display=$did reason=${diag.lastRejectionReason}" +
                                " secEx=$secEx previewDrops=$previewDrops stickyEligible=$secEx",
                        )
                    },
                    isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                    displayGeneration = displayGeneration,
                    startedDuringAutomation = startedDuringAutomation,
                )
                if (accepted) previewCoordGuard.onDownAccepted(contact, displayGeneration)
                accepted
            },
        )
    }

    fun touchMove(x: Int, y: Int, contact: Int) = withVirtualDisplay { displayId ->
        if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
        val displayGeneration = BackgroundDisplay.displayGeneration()
        val (maxW, maxH) = RemoteDisplayControlHelper.resolveTouchClampBounds()
        if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) previewShellTracker.invalidateAll()
        if (!previewCoordGuard.isContactGenerationValid(contact, displayGeneration)) {
            Ln.w("$tag: discarded stale preview touchMove contact=$contact display=$displayId gen=$displayGeneration")
            return@withVirtualDisplay
        }
        val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
        executePreviewTouchMove(inputLease, contact) {
            noteManualTouchInteraction()
            if (!previewShellTracker.onMove(contact, clampedX, clampedY)) {
                InputControlUtils.move(clampedX, clampedY, contact, displayId)
            }
        }
    }

    fun touchUp(x: Int, y: Int, contact: Int) = withVirtualDisplay { displayId ->
        if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
        val displayGeneration = BackgroundDisplay.displayGeneration()
        val (maxW, maxH) = RemoteDisplayControlHelper.resolveTouchClampBounds()
        if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) previewShellTracker.invalidateAll()
        val sameGeneration = previewCoordGuard.onUp(contact, displayGeneration)
        val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
        executePreviewTouchUp(inputLease, contact) {
            if (!sameGeneration) {
                previewShellTracker.onUp(contact, clampedX, clampedY, SystemClock.uptimeMillis())
                Ln.w("$tag: discarded stale preview touchUp contact=$contact display=$displayId gen=$displayGeneration")
                return@executePreviewTouchUp
            }
            noteManualTouchInteraction()
            val shellGesture = previewShellTracker.onUp(contact, clampedX, clampedY, SystemClock.uptimeMillis())
            if (shellGesture != null) {
                dispatchPreviewShellGestureAsync(shellGesture, maxW, maxH)
            } else {
                InputControlUtils.up(clampedX, clampedY, contact, displayId)
            }
        }
    }

    private fun dispatchPreviewShellGestureAsync(gesture: CompletedPreviewShellGesture, maxW: Int, maxH: Int) {
        if (destroyed.get()) return
        runCatching {
            previewShellExecutor.execute {
                if (!previewShellTracker.isGestureValidForDispatch(
                        gesture = gesture,
                        destroyed = destroyed.get(),
                        isBackgroundMode = virtualDisplayMode.get() == DisplayMode.BACKGROUND,
                        activeDisplayId = activeVirtualDisplayId(),
                        activeDisplayGeneration = BackgroundDisplay.displayGeneration(),
                        isAutomationRunning = isTaskRunning(),
                        activeAutomationContacts = inputLease.activeContactCount(InputLeaseOwner.AUTOMATION),
                    )
                ) {
                    Ln.i("$tag: discarded stale preview shell gesture display=${gesture.displayId} gen=${gesture.displayGeneration} token=${gesture.previewToken}")
                    return@execute
                }
                val delivered = ShellTouchFallback.dispatchGesture(
                    gesture.displayId, gesture.startX, gesture.startY,
                    gesture.endX, gesture.endY, gesture.durationMs, maxW, maxH, gesture.allowSticky,
                )
                if (delivered) {
                    val cx = ShellTouchFallback.clampCoord(gesture.endX, maxW)
                    val cy = ShellTouchFallback.clampCoord(gesture.endY, maxH)
                    InputControlUtils.notifyDeliveredTouch(cx, cy, MotionEvent.ACTION_DOWN, 0)
                    InputControlUtils.notifyDeliveredTouch(cx, cy, MotionEvent.ACTION_UP, 0)
                }
            }
        }.onFailure { err -> Ln.w("$tag: schedule preview shell gesture failed: ${err.message}") }
    }

    private fun releaseStrandedPreviewTouches() {
        previewShellTracker.clear()
        previewCoordGuard.clear()
        val displayId = activeVirtualDisplayId()
        executeReleaseStrandedPreviewTouches(inputLease) { contact ->
            if (displayId > 0) runCatching { InputControlUtils.up(0, 0, contact, displayId) }
        }
    }

    private inline fun withVirtualDisplay(action: (Int) -> Unit) {
        if (virtualDisplayMode.get() == DisplayMode.PRIMARY) return
        val displayId = BackgroundDisplay.displayId()
        if (displayId > 0 && BackgroundDisplay.displayGeneration() > 0L) action(displayId)
    }

    fun recoverVirtualDisplayInputInPlace(displayId: Int, reason: String?): String {
        val cleanReason = reason?.takeIf(String::isNotBlank) ?: "aidl_manual"
        if (destroyed.get()) {
            return VirtualDisplayInputRecoveryResult(
                displayId = displayId,
                reason = cleanReason,
                executed = false,
                recovered = false,
                rejectedReason = "service_destroyed",
            ).toJson()
        }
        if (displayId > Display.DEFAULT_DISPLAY) {
            val activeVd = activeVirtualDisplayId()
            if (activeVd <= Display.DEFAULT_DISPLAY || displayId != activeVd) {
                return VirtualDisplayInputRecoveryResult(
                    displayId = displayId,
                    reason = cleanReason,
                    executed = false,
                    recovered = false,
                    rejectedReason = "display_id_mismatch",
                ).toJson()
            }
        }
        return vdInputRecoverer.recoverVirtualDisplayInputInPlace(displayId, cleanReason, runProbeIfNeeded = true).toJson()
    }

    fun scheduleAsyncInputRecovery(displayId: Int, reason: String) {
        if (destroyed.get() || displayId <= Display.DEFAULT_DISPLAY) return
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return
        if (displayId != activeVirtualDisplayId()) return
        if (!inputRecoveryScheduled.compareAndSet(false, true)) return
        runCatching {
            inputRecoveryExecutor.execute {
                try {
                    if (destroyed.get() || virtualDisplayMode.get() != DisplayMode.BACKGROUND) return@execute
                    if (displayId != activeVirtualDisplayId()) return@execute
                    vdInputRecoverer.recoverVirtualDisplayInputInPlace(displayId, reason, runProbeIfNeeded = true)
                } finally {
                    inputRecoveryScheduled.set(false)
                }
            }
        }.onFailure { err ->
            inputRecoveryScheduled.set(false)
            Ln.w("$tag: failed to schedule async VD input recovery: ${err.message}")
        }
    }

    fun handleStaleFrameVerdict(verdict: FrameHealthVerdict) {
        val outcome = executeStaleFrameVerdict(
            verdict = verdict,
            releaseAutomationTouches = {
                runCatching { releaseAutomationTouches(null, activeVirtualDisplayId()) }
            },
            recoveryInProgress = staleRecoveryInProgress,
            isDestroyed = { destroyed.get() },
            isBackgroundMode = { virtualDisplayMode.get() == DisplayMode.BACKGROUND },
            isRunnerRunning = isTaskRunning,
            activeVirtualDisplayId = ::activeVirtualDisplayId,
            currentDisplayGeneration = BackgroundDisplay::displayGeneration,
            resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
            isTargetOnDisplay = { pkg, vdId ->
                ActivityUtils.verifyTargetWindow(pkg, vdId, includeDumpsysFallback = true).matched ||
                    ActivityUtils.isAppOnDisplay(pkg, vdId)
            },
            ensureDisplayAwake = PowerController::ensureDisplayAwake,
            refreshDisplayReadback = { BackgroundDisplay.refreshReadback(strictMatch = false)?.ok == true },
            repinAppToDisplay = ActivityUtils::repinAppToDisplay,
            recoverInputInPlace = { vdId ->
                vdInputRecoverer.recoverVirtualDisplayInputInPlace(vdId, "stale_frame_controlled_recover", runProbeIfNeeded = true)
            },
            markVirtualDisplayNeedsRecreate = { pendingVirtualDisplayRecreate.set(true) },
            reapplyFocusBoost = { vdId -> VirtualDisplayManager.applyFocusBoostIfEnabled(vdId) },
            syncKeepAlive = ::syncUserActivityKeepAlive,
            onStopForFailure = { errorCode, reason ->
                onAutomationStopRequested()
                DriverClass.abortPendingAutomationAttempts()
                stopRunnerForFailure(errorCode, reason)
            },
        )
        if (outcome != null) lastControlledRecoveryOutcome.set(outcome)
    }

    fun shutdownPreview() {
        previewShellTracker.clear()
        synchronized(keepAliveLock) {
            previewDetachSeq++
            pendingDetachFuture?.cancel(false)
            pendingDetachFuture = null
            ownGroupDetachGraceUntilMs = 0L
            compatDetachGraceUntilMs = 0L
        }
        runCatching { previewDetachExecutor.shutdownNow() }
        runCatching { previewShellExecutor.shutdownNow() }
        DriverClass.setInputAnomalyListener(null)
        runCatching { inputRecoveryExecutor.shutdownNow() }
        if (!NativeBridgeLib.LOADED) return
        val worker = Thread { NativeBridgeLib.shutdownPreview() }.apply {
            name = "preview-shutdown"
            isDaemon = true
            start()
        }
        worker.join(RemoteServiceImpl.PREVIEW_SHUTDOWN_TIMEOUT_MS)
        if (worker.isAlive) {
            Ln.w("$tag: preview shutdown still running after ${RemoteServiceImpl.PREVIEW_SHUTDOWN_TIMEOUT_MS}ms, leaving it")
        }
    }

    private companion object {
        const val MAX_TOUCH_CONTACT = 15
    }
}
