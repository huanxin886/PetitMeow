package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.remote.internal.FrameHealthVerdict
import com.aliothmoon.maafw.remote.internal.InputLeaseManager
import com.aliothmoon.maafw.remote.internal.InputLeaseOwner
import com.aliothmoon.maafw.remote.internal.VirtualDisplayInputRecoveryResult
import com.aliothmoon.maafw.third.Ln
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

internal typealias ClientDeathLink = com.aliothmoon.maafw.remote.internal.ClientDeathLink
internal typealias ResolvedLogDir = com.aliothmoon.maafw.remote.internal.ResolvedLogDir
internal typealias ControlledRecoveryOutcome = com.aliothmoon.maafw.remote.internal.ControlledRecoveryOutcome
internal typealias CompatManualKeepAliveLease = com.aliothmoon.maafw.remote.internal.CompatManualKeepAliveLease
internal typealias PreviewDetachDebouncer = com.aliothmoon.maafw.remote.internal.PreviewDetachDebouncer
internal typealias CompletedPreviewShellGesture = com.aliothmoon.maafw.remote.internal.CompletedPreviewShellGesture
internal typealias PreviewShellGestureTracker = com.aliothmoon.maafw.remote.internal.PreviewShellGestureTracker

/**
 * 08-D 后台预览坐标源与 displayGeneration 原子守卫（纯 JVM 可测）：
 * 保留于 `com.aliothmoon.maafw.remote` 以维持嵌套类 `PreviewCoordinateGuard.Snapshot` 对外可见性。
 */
internal class PreviewCoordinateGuard {
    internal data class Snapshot(
        val width: Int = 0,
        val height: Int = 0,
        val displayGeneration: Long = -1L,
    )

    private val lock = Any()
    private var snapshot = Snapshot()
    private val contactGenerations = HashMap<Int, Long>()

    fun currentSnapshot(): Snapshot = synchronized(lock) { snapshot }

    /** 原子重同步 `(width, height, displayGeneration)`；若发生跨代次切换则清空旧触点映射并返回 true。 */
    fun resync(width: Int, height: Int, displayGeneration: Long): Boolean = synchronized(lock) {
        val prevGen = snapshot.displayGeneration
        val generationChanged = prevGen > 0L && displayGeneration > 0L && prevGen != displayGeneration
        snapshot = Snapshot(width = width, height = height, displayGeneration = displayGeneration)
        if (generationChanged) {
            contactGenerations.clear()
        }
        generationChanged
    }

    fun clamp(x: Int, y: Int): Pair<Int, Int> = synchronized(lock) {
        val maxX = snapshot.width - 1
        val maxY = snapshot.height - 1
        val cx = if (maxX >= 0) x.coerceIn(0, maxX) else x
        val cy = if (maxY >= 0) y.coerceIn(0, maxY) else y
        cx to cy
    }

    fun onDownAccepted(contact: Int, displayGeneration: Long) = synchronized(lock) {
        contactGenerations[contact] = displayGeneration
    }

    fun isContactGenerationValid(contact: Int, currentGeneration: Long): Boolean = synchronized(lock) {
        val startedGen = contactGenerations[contact] ?: return@synchronized false
        startedGen == currentGeneration && currentGeneration > 0L
    }

    fun onUp(contact: Int, currentGeneration: Long): Boolean = synchronized(lock) {
        val startedGen = contactGenerations.remove(contact) ?: return@synchronized false
        startedGen == currentGeneration && currentGeneration > 0L
    }

    fun clear() = synchronized(lock) {
        contactGenerations.clear()
    }
}

internal fun executeRemoteDestroyCleanup(
    unlinkClientDeath: () -> Unit,
    stopWatchdog: () -> Unit,
    stopStaleFrameGuard: () -> Unit,
    stopRunner: () -> Unit,
    cancelTouches: () -> Unit,
    clearTouchCallback: () -> Unit,
    clearTextSink: () -> Unit,
    stopGameFps: () -> Unit,
    destroyScreenSize: () -> Unit,
    destroyPower: () -> Unit,
    restoreXmsf: () -> Unit,
    stopPrimaryDisplay: () -> Unit,
    stopVirtualDisplay: () -> Unit,
    shutdownPreview: () -> Unit,
    destroyRunner: () -> Unit,
    runUnderRecoveryLease: (() -> Unit) -> Unit = { it() },
    onStepError: (step: String, error: Throwable) -> Unit = { name, err ->
        Ln.e("${RemoteServiceImpl.TAG}: cleanup $name failed: ${err.message}")
    },
) = com.aliothmoon.maafw.remote.internal.executeRemoteDestroyCleanup(
    unlinkClientDeath = unlinkClientDeath,
    stopWatchdog = stopWatchdog,
    stopStaleFrameGuard = stopStaleFrameGuard,
    stopRunner = stopRunner,
    cancelTouches = cancelTouches,
    clearTouchCallback = clearTouchCallback,
    clearTextSink = clearTextSink,
    stopGameFps = stopGameFps,
    destroyScreenSize = destroyScreenSize,
    destroyPower = destroyPower,
    restoreXmsf = restoreXmsf,
    stopPrimaryDisplay = stopPrimaryDisplay,
    stopVirtualDisplay = stopVirtualDisplay,
    shutdownPreview = shutdownPreview,
    destroyRunner = destroyRunner,
    runUnderRecoveryLease = runUnderRecoveryLease,
    onStepError = onStepError,
)

internal fun resolveAndApplyLogDir(
    requestedLogDir: String?,
    requestedLogDirWritable: Boolean,
    fallbackLogDir: File,
    isDebug: Boolean,
    ensureWritable: (File) -> Boolean = { dir -> (dir.isDirectory || dir.mkdirs()) && dir.canWrite() },
    applyGlobalOptions: (logDir: String, isDebug: Boolean) -> Unit,
    degradedReason: String? = null,
    logWarn: (String) -> Unit = Ln::w,
    logInfo: (String) -> Unit = Ln::i,
): ResolvedLogDir = com.aliothmoon.maafw.remote.internal.resolveAndApplyLogDir(
    requestedLogDir = requestedLogDir,
    requestedLogDirWritable = requestedLogDirWritable,
    fallbackLogDir = fallbackLogDir,
    isDebug = isDebug,
    ensureWritable = ensureWritable,
    applyGlobalOptions = applyGlobalOptions,
    degradedReason = degradedReason,
    logWarn = logWarn,
    logInfo = logInfo,
)

internal fun computeBgrConsumerActive(
    isTaskRunning: Boolean,
    isStaleGuardActive: Boolean,
    isPreviewAttached: Boolean,
    isBackgroundMode: Boolean,
): Boolean = com.aliothmoon.maafw.remote.internal.computeBgrConsumerActive(
    isTaskRunning = isTaskRunning,
    isStaleGuardActive = isStaleGuardActive,
    isPreviewAttached = isPreviewAttached,
    isBackgroundMode = isBackgroundMode,
)

internal fun syncPreviewFpsMonitor(
    previewAttached: Boolean,
    isTaskRunning: Boolean,
    activeBackgroundDisplayId: Int?,
    resolveTargetPackage: (Int) -> String?,
    ensureFpsStarted: (String) -> Unit,
    stopFps: () -> Unit,
) = com.aliothmoon.maafw.remote.internal.syncPreviewFpsMonitor(
    previewAttached = previewAttached,
    isTaskRunning = isTaskRunning,
    activeBackgroundDisplayId = activeBackgroundDisplayId,
    resolveTargetPackage = resolveTargetPackage,
    ensureFpsStarted = ensureFpsStarted,
    stopFps = stopFps,
)

internal fun executeStartRun(
    displayMode: Int,
    setBgrConsumerActive: (Boolean) -> Unit,
    blankIfVacant: () -> Unit,
    startRunner: () -> Boolean,
    startWatchdog: () -> Unit,
    startStaleFrameGuard: () -> Unit,
    syncKeepAlive: () -> Unit,
    syncBgrConsumerOnReject: () -> Unit,
    ensureDisplayAwake: () -> Unit = {},
    onRunStartedBackground: () -> Unit = {},
): Boolean = com.aliothmoon.maafw.remote.internal.executeStartRun(
    displayMode = displayMode,
    setBgrConsumerActive = setBgrConsumerActive,
    blankIfVacant = blankIfVacant,
    startRunner = startRunner,
    startWatchdog = startWatchdog,
    startStaleFrameGuard = startStaleFrameGuard,
    syncKeepAlive = syncKeepAlive,
    syncBgrConsumerOnReject = syncBgrConsumerOnReject,
    ensureDisplayAwake = ensureDisplayAwake,
    onRunStartedBackground = onRunStartedBackground,
)

internal fun executeStopRun(
    onBeforeRunnerStop: () -> Unit = {},
    stopRunner: () -> Boolean,
    stopWatchers: () -> Unit,
): Boolean = com.aliothmoon.maafw.remote.internal.executeStopRun(
    onBeforeRunnerStop = onBeforeRunnerStop,
    stopRunner = stopRunner,
    stopWatchers = stopWatchers,
)

internal fun executeStaleFrameVerdict(
    verdict: FrameHealthVerdict,
    releaseAutomationTouches: () -> Unit,
    recoveryInProgress: AtomicBoolean,
    isDestroyed: () -> Boolean,
    isBackgroundMode: () -> Boolean,
    isRunnerRunning: () -> Boolean,
    activeVirtualDisplayId: () -> Int,
    currentDisplayGeneration: () -> Long,
    resolveTargetPackage: (Int) -> String?,
    isTargetOnDisplay: (packageName: String, displayId: Int) -> Boolean,
    ensureDisplayAwake: (Int) -> Boolean,
    refreshDisplayReadback: () -> Boolean,
    repinAppToDisplay: (packageName: String, displayId: Int) -> Boolean,
    recoverInputInPlace: ((Int) -> VirtualDisplayInputRecoveryResult?)? = null,
    markVirtualDisplayNeedsRecreate: () -> Unit = {},
    reapplyFocusBoost: (Int) -> Unit = {},
    syncKeepAlive: () -> Unit = {},
    onStopForFailure: (errorCode: String, reason: String) -> Unit,
    logInfo: (String) -> Unit = Ln::i,
    logWarn: (String) -> Unit = Ln::w,
): ControlledRecoveryOutcome? = com.aliothmoon.maafw.remote.internal.executeStaleFrameVerdict(
    verdict = verdict,
    releaseAutomationTouches = releaseAutomationTouches,
    recoveryInProgress = recoveryInProgress,
    isDestroyed = isDestroyed,
    isBackgroundMode = isBackgroundMode,
    isRunnerRunning = isRunnerRunning,
    activeVirtualDisplayId = activeVirtualDisplayId,
    currentDisplayGeneration = currentDisplayGeneration,
    resolveTargetPackage = resolveTargetPackage,
    isTargetOnDisplay = isTargetOnDisplay,
    ensureDisplayAwake = ensureDisplayAwake,
    refreshDisplayReadback = refreshDisplayReadback,
    repinAppToDisplay = repinAppToDisplay,
    recoverInputInPlace = recoverInputInPlace,
    markVirtualDisplayNeedsRecreate = markVirtualDisplayNeedsRecreate,
    reapplyFocusBoost = reapplyFocusBoost,
    syncKeepAlive = syncKeepAlive,
    onStopForFailure = onStopForFailure,
    logInfo = logInfo,
    logWarn = logWarn,
)

internal fun executeMigrateAppToPrimaryDisplay(
    requestedPackage: String?,
    watchdogTargetPackage: String?,
    isAllowedPackage: (String?) -> Boolean,
    extractPackageName: (String) -> String,
    activeVirtualDisplayId: () -> Int,
    isAppAliveOnVirtualDisplay: (packageName: String, virtualDisplayId: Int) -> Boolean,
    stopWatchdog: () -> Unit,
    moveTaskToPrimaryAndVerify: (packageName: String) -> Boolean,
    isAppOnPrimary: (packageName: String) -> Boolean,
    setModePrimary: () -> Unit,
    stopBackgroundDisplay: () -> Unit,
    startAppOnPrimary: (packageSpec: String, forceStop: Boolean) -> Boolean,
    logInfo: (String) -> Unit = Ln::i,
    logWarn: (String) -> Unit = Ln::w,
): Boolean = com.aliothmoon.maafw.remote.internal.executeMigrateAppToPrimaryDisplay(
    requestedPackage = requestedPackage,
    watchdogTargetPackage = watchdogTargetPackage,
    isAllowedPackage = isAllowedPackage,
    extractPackageName = extractPackageName,
    activeVirtualDisplayId = activeVirtualDisplayId,
    isAppAliveOnVirtualDisplay = isAppAliveOnVirtualDisplay,
    stopWatchdog = stopWatchdog,
    moveTaskToPrimaryAndVerify = moveTaskToPrimaryAndVerify,
    isAppOnPrimary = isAppOnPrimary,
    setModePrimary = setModePrimary,
    stopBackgroundDisplay = stopBackgroundDisplay,
    startAppOnPrimary = startAppOnPrimary,
    logInfo = logInfo,
    logWarn = logWarn,
)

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
): Boolean = com.aliothmoon.maafw.remote.internal.executeHoldAndSaveDisplayFrame(
    startX = startX,
    startY = startY,
    moveToX = moveToX,
    moveToY = moveToY,
    holdBeforeDragMs = holdBeforeDragMs,
    holdMs = holdMs,
    releaseAfter = releaseAfter,
    clampCoord = clampCoord,
    touchDown = touchDown,
    touchMove = touchMove,
    touchUp = touchUp,
    sleepMs = sleepMs,
    captureFrame = captureFrame,
)

internal inline fun executePreviewTouchDown(
    leaseManager: InputLeaseManager,
    contact: Int,
    onRejected: (InputLeaseOwner?) -> Unit = {},
    onAccepted: () -> Boolean,
): Boolean = com.aliothmoon.maafw.remote.internal.executePreviewTouchDown(
    leaseManager = leaseManager,
    contact = contact,
    onRejected = onRejected,
    onAccepted = onAccepted,
)

internal inline fun executePreviewTouchMove(
    leaseManager: InputLeaseManager,
    contact: Int,
    onMove: () -> Unit,
): Boolean = com.aliothmoon.maafw.remote.internal.executePreviewTouchMove(
    leaseManager = leaseManager,
    contact = contact,
    onMove = onMove,
)

internal inline fun executePreviewTouchUp(
    leaseManager: InputLeaseManager,
    contact: Int,
    onUp: () -> Unit,
): Boolean = com.aliothmoon.maafw.remote.internal.executePreviewTouchUp(
    leaseManager = leaseManager,
    contact = contact,
    onUp = onUp,
)

internal inline fun executeReleaseStrandedPreviewTouches(
    leaseManager: InputLeaseManager,
    onUp: (contact: Int) -> Unit,
): Set<Int> = com.aliothmoon.maafw.remote.internal.executeReleaseStrandedPreviewTouches(
    leaseManager = leaseManager,
    onUp = onUp,
)

internal fun executeReleaseAutomationTouches(
    runId: String?,
    displayId: Int,
    leaseManager: InputLeaseManager,
    abortPendingAutomationAttempts: () -> Unit,
    hasActiveContacts: () -> Boolean,
    releaseContact: (contact: Int, displayId: Int) -> Boolean,
    cancelDisplay: (displayId: Int) -> Boolean,
    logWarn: (String) -> Unit = Ln::w,
): Boolean = com.aliothmoon.maafw.remote.internal.executeReleaseAutomationTouches(
    runId = runId,
    displayId = displayId,
    leaseManager = leaseManager,
    abortPendingAutomationAttempts = abortPendingAutomationAttempts,
    hasActiveContacts = hasActiveContacts,
    releaseContact = releaseContact,
    cancelDisplay = cancelDisplay,
    logWarn = logWarn,
)
