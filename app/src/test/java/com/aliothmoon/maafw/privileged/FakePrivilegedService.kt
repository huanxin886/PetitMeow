package com.aliothmoon.maafw.privileged

import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.view.Surface
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.constant.WakeUnlockResult
import com.aliothmoon.maafw.domain.RemoteBackend
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * AIDL 接口的测试替身
 *
 * 直接实现 `RemoteService` 而不是在它外面再包一层「设备动作」接口：那层是纯转发，
 * 而 [PrivilegedServicePort] 已经是特权进程的缝了，再加一道只是把同一条边界描两遍
 *
 * `asBinder()` 返回 null 是安全的——JVM 单测里没人会拿它去 transact
 */
open class FakePrivilegedService : RemoteService {

    var unlockResult: Int = WakeUnlockResult.OK
    var lockAndSleepResult: Int = WakeUnlockResult.OK
    var screenOn: Boolean = true
    var currentGameFps: Float = -1f

    var unlockCalls: MutableList<String> = mutableListOf()
        private set
    var lockAndSleepCount: Int = 0
        private set
    var stopTargetAppCount: Int = 0
        private set

    var saveDisplayFrameResult: Boolean = true
    var savedFramePaths: MutableList<String> = mutableListOf()
        private set

    var runnerCallback: IMaaRunnerCallback? = null
        private set
    var running: Boolean = false
    var setupResult: Boolean = true
    var startRunResult: Boolean = true
    var lastRunPlanJson: String? = null
        private set
    var stopRunCount: Int = 0
        private set

    override fun asBinder(): IBinder? = null

    // ── 本测试关心的 ──

    override fun unlock(credential: String?): Int {
        unlockCalls += credential.orEmpty()
        return unlockResult
    }

    override fun lockAndSleep(): Int {
        lockAndSleepCount++
        return lockAndSleepResult
    }

    override fun stopTargetApp(): Boolean {
        stopTargetAppCount++
        return true
    }

    override fun isScreenOn(): Boolean = screenOn

    override fun getGameFps(): Float = currentGameFps

    var smartResolution: Boolean = false

    override fun isSmartResolutionEnabled(): Boolean = smartResolution

    /** 记下每次断 / 复网的请求，按顺序 */
    val networkingCalls = mutableListOf<Pair<String, Boolean>>()

    override fun setPackageNetworkingEnabled(packageName: String?, enabled: Boolean): Boolean {
        networkingCalls += packageName.orEmpty() to enabled
        return true
    }

    // ── 其余：本测试用不到，保持无副作用的零值 ──

    override fun destroy() = Unit
    override fun exit() = Unit
    override fun version(): String = "fake"
    override fun pid(): Int = 0
    override fun heartbeat(appPid: Int) = Unit
    var setupCalls: MutableList<Triple<String?, String?, Boolean>> = mutableListOf()
        private set
    var setupHandler: ((piRoot: String?, logDir: String?, isDebug: Boolean) -> Boolean)? = null
    override fun setup(piRoot: String?, logDir: String?, isDebug: Boolean): Boolean {
        setupCalls += Triple(piRoot, logDir, isDebug)
        return setupHandler?.invoke(piRoot, logDir, isDebug) ?: setupResult
    }

    var saveOnError: Boolean = true
        private set

    var textInputSink: ITextInputSink? = null
        private set

    override fun setTextInputSink(sink: ITextInputSink?) {
        textInputSink = sink
    }

    override fun setSaveOnError(enabled: Boolean): Boolean {
        saveOnError = enabled
        return true
    }
    override fun setVirtualDisplayMode(mode: Int): Boolean = true
    var setVirtualDisplayBackendHandler: ((Int) -> Boolean)? = null
    val setVirtualDisplayBackendCalls = mutableListOf<Int>()
    override fun setVirtualDisplayBackend(mode: Int): Boolean {
        setVirtualDisplayBackendCalls += mode
        return setVirtualDisplayBackendHandler?.invoke(mode) ?: true
    }
    /** 最近一次建屏参数 (width, height, dpi) */
    var lastVirtualDisplayResolution: Triple<Int, Int, Int>? = null

    override fun setVirtualDisplayResolution(width: Int, height: Int, dpi: Int) {
        lastVirtualDisplayResolution = Triple(width, height, dpi)
    }
    var startVirtualDisplayResult: Int = 1
    override fun startVirtualDisplay(): Int = startVirtualDisplayResult
    var stopVirtualDisplayCount: Int = 0
    override fun stopVirtualDisplay() {
        stopVirtualDisplayCount++
    }
    override fun isAppOnVirtualDisplay(packageName: String?): Boolean = true
    override fun moveAppToVirtualDisplay(packageName: String?): Boolean = true
    override fun setForceFullscreenOnVirtualDisplay(enabled: Boolean) = Unit
    override fun setDisplayPower(on: Boolean) = Unit
    override fun setForcedDisplaySize(width: Int, height: Int): Boolean = true
    override fun clearForcedDisplaySize(): Boolean = true
    override fun setMonitorSurface(surface: Surface?) = Unit
    val previewMinIntervals = mutableListOf<Int>()
    override fun setPreviewMinIntervalMs(intervalMs: Int) {
        previewMinIntervals += intervalMs
    }
    val previewHeldCalls = mutableListOf<Boolean>()
    override fun setPreviewHeld(held: Boolean) {
        previewHeldCalls += held
    }
    var shutdownCalls: Int = 0
    var shutdownResult: Boolean = true
    override fun shutdown(): Boolean {
        shutdownCalls++
        return shutdownResult
    }
    var displayInputDiagEventsJsonlResult: String = ""
    override fun getDisplayInputDiagEventsJsonl(): String = displayInputDiagEventsJsonlResult

    var inputRecoveryDiagnosticsJsonResult: String = "{}"
    override fun getInputRecoveryDiagnosticsJson(): String = inputRecoveryDiagnosticsJsonResult

    var appStrictlyOnVirtualDisplayResult: Boolean = true
    val isAppStrictlyOnVirtualDisplayCalls: MutableList<String?> = mutableListOf()
    override fun isAppStrictlyOnVirtualDisplay(packageName: String?): Boolean {
        isAppStrictlyOnVirtualDisplayCalls += packageName
        return appStrictlyOnVirtualDisplayResult
    }

    var relaunchTargetAppForRecoveryHandler: ((String, Boolean, String) -> String)? = null
    val relaunchTargetAppForRecoveryCalls: MutableList<Triple<String, Boolean, String>> = mutableListOf()
    override fun relaunchTargetAppForRecovery(
        packageName: String?,
        recreateVd: Boolean,
        reason: String?,
    ): String {
        val pkg = packageName.orEmpty()
        val cleanReason = reason.orEmpty()
        relaunchTargetAppForRecoveryCalls += Triple(pkg, recreateVd, cleanReason)
        return relaunchTargetAppForRecoveryHandler?.invoke(pkg, recreateVd, cleanReason)
            ?: """{"ok":true,"recreatedVd":$recreateVd,"displayId":1,"prevDisplayGeneration":1,"newDisplayGeneration":${if (recreateVd) 2 else 1},"firstFrameMs":120,"errorCode":"","detail":""}"""
    }
    override fun setTouchCallback(callback: ITouchEventCallback?) = Unit
    override fun touchDown(x: Int, y: Int, contact: Int) = Unit
    override fun touchMove(x: Int, y: Int, contact: Int) = Unit
    override fun touchUp(x: Int, y: Int, contact: Int) = Unit
    var grantPermissionsCalls: MutableList<Triple<String, Int, Int>> = mutableListOf()
        private set
    var grantPermissionsError: Throwable? = null

    override fun grantPermissions(packageName: String?, uid: Int, permissions: Int): Int {
        grantPermissionsCalls += Triple(packageName.orEmpty(), uid, permissions)
        grantPermissionsError?.let { throw it }
        return permissions
    }
    override fun isPackageInstalled(packageName: String?): Boolean = true
    override fun setRunnerCallback(callback: IMaaRunnerCallback?) {
        runnerCallback = callback
    }
    override fun startRun(runPlanJson: String?): Boolean {
        if (!startRunResult) return false
        lastRunPlanJson = runPlanJson
        running = true
        return true
    }
    var stopRunWithFailureCount: Int = 0
    var lastStopFailureCode: String? = null
    var lastStopFailureReason: String? = null

    override fun stopRun(): Boolean {
        stopRunCount++
        return true
    }
    override fun stopRunWithFailure(errorCode: String?, reason: String?): Boolean {
        stopRunWithFailureCount++
        lastStopFailureCode = errorCode
        lastStopFailureReason = reason
        return true
    }
    override fun isRunning(): Boolean = running
    override fun maaVersion(): String = "fake"
    override fun testUnlock(credential: String?): Int = unlockResult

    /** 手势解锁也记进 [unlockCalls]，加前缀区分走的是哪条 */
    override fun unlockWithGesture(gestureJson: String?): Int {
        unlockCalls += "gesture:" + gestureJson.orEmpty()
        return unlockResult
    }
    override fun testUnlockGesture(gestureJson: String?): Int = unlockResult
    override fun startGestureRecord(timeoutMs: Int) = Unit
    override fun pollGestureRecord(): String = ""
    override fun cancelGestureRecord() = Unit
    override fun watchdogState(): Int = 0
    override fun watchdogTargetPackage(): String = ""

    /** 缓存帧要真 controller 才有；测试里没有可落盘的东西 */
    override fun saveCachedImage(path: String?): Boolean = false

    override fun getProcessExitRecords(packageName: String?, sinceMs: Long, maxNum: Int): String = "[]"

    override fun dumpSystemLog(sinceMs: Long, untilMs: Long, pid: Int, processPrefix: String?): String = ""

    var flagTier: Int = -1
    var virtualDisplayStatus: VirtualDisplayStatus? = null
    override fun getVirtualDisplayFlagTier(): Int = flagTier
    override fun getVirtualDisplayStatusJson(): String = (virtualDisplayStatus
        ?: VirtualDisplayStatus(displayId = if (flagTier >= 0) 1 else -1, flagTier = flagTier)).toWireJson()
    override fun dumpThreads(): String = ""

    var displayPowerSyncResult: Boolean = true
    var displayPowerSyncCalls: MutableList<Boolean> = mutableListOf()
        private set

    var lastWakeTrace: String = ""

    override fun getLastWakeTrace(sinceElapsedMs: Long): String = lastWakeTrace

    /** null = 判不出 */
    var visiblePackages: List<String>? = null

    override fun getVisiblePackages(displayId: Int): List<String>? = visiblePackages

    var frameJpeg: ByteArray? = null

    override fun captureFrameJpeg(quality: Int): ByteArray? = frameJpeg

    override fun setDisplayPowerSync(on: Boolean): Boolean {
        displayPowerSyncCalls += on
        return displayPowerSyncResult
    }

    override fun saveDisplayFrame(path: String?): Boolean {
        savedFramePaths += path.orEmpty()
        return saveDisplayFrameResult
    }

    var fakeVirtualDisplayId: Int = -1

    override fun getVirtualDisplayId(): Int = fakeVirtualDisplayId

    var virtualDisplayInfoJson: String = """{"displayId":-1,"width":0,"height":0,"dpi":0,"flagTier":-1,"mode":0}"""

    override fun getVirtualDisplayInfo(): String = virtualDisplayInfoJson

    override fun launchAppOnVirtualDisplay(packageName: String?, forceStop: Boolean): Boolean = false

    override fun stopPackage(packageName: String?): Boolean = false

    override fun tapVirtualDisplay(x: Int, y: Int, durationMs: Int, contact: Int): Boolean = false

    override fun cancelTouches(): Boolean = true

    override fun inputTextOnVirtualDisplay(text: String?): Boolean = false

    override fun saveDisplayFrameJpeg(path: String?, quality: Int): Boolean {
        savedFramePaths += path.orEmpty()
        return saveDisplayFrameResult
    }

    override fun swipeVirtualDisplay(
        x1: Int,
        y1: Int,
        x2: Int,
        y2: Int,
        durationMs: Int,
        steps: Int,
        contact: Int,
    ): Boolean = false

    data class HoldAndSaveCall(
        val x: Int,
        val y: Int,
        val moveToX: Int,
        val moveToY: Int,
        val holdBeforeDragMs: Int,
        val holdMs: Int,
        val framePath: String?,
        val releaseAfter: Boolean,
        val contact: Int,
        val usedPreDragApi: Boolean,
    )

    val holdAndSaveCalls: MutableList<HoldAndSaveCall> = mutableListOf()
    var holdAndSaveResult: Boolean = false
    var throwOnPreDragApi: Throwable? = null

    override fun holdAndSaveDisplayFrame(
        x: Int,
        y: Int,
        moveToX: Int,
        moveToY: Int,
        holdMs: Int,
        framePath: String?,
        releaseAfter: Boolean,
        contact: Int,
    ): Boolean {
        holdAndSaveCalls += HoldAndSaveCall(
            x = x,
            y = y,
            moveToX = moveToX,
            moveToY = moveToY,
            holdBeforeDragMs = -1,
            holdMs = holdMs,
            framePath = framePath,
            releaseAfter = releaseAfter,
            contact = contact,
            usedPreDragApi = false,
        )
        return holdAndSaveResult
    }

    override fun holdAndSaveDisplayFrameWithPreDrag(
        x: Int,
        y: Int,
        moveToX: Int,
        moveToY: Int,
        holdBeforeDragMs: Int,
        holdMs: Int,
        framePath: String?,
        releaseAfter: Boolean,
        contact: Int,
    ): Boolean {
        throwOnPreDragApi?.let { throw it }
        holdAndSaveCalls += HoldAndSaveCall(
            x = x,
            y = y,
            moveToX = moveToX,
            moveToY = moveToY,
            holdBeforeDragMs = holdBeforeDragMs,
            holdMs = holdMs,
            framePath = framePath,
            releaseAfter = releaseAfter,
            contact = contact,
            usedPreDragApi = true,
        )
        return holdAndSaveResult
    }

    val recoverVirtualDisplayInputCalls: MutableList<Pair<Int, String?>> = mutableListOf()
    var recoverVirtualDisplayInputResult: String = "{\"executed\":true,\"recovered\":true}"

    override fun recoverVirtualDisplayInputInPlace(displayId: Int, reason: String?): String {
        recoverVirtualDisplayInputCalls += displayId to reason
        return recoverVirtualDisplayInputResult
    }

    val previewSmoothnessModes: MutableList<Int> = mutableListOf()
    val previewRefreshRatesHz: MutableList<Float> = mutableListOf()
    val previewTouchActiveEvents: MutableList<Boolean> = mutableListOf()
    val previewGuardStates: MutableList<List<Boolean>> = mutableListOf()
    val previewTelemetryDebugEvents: MutableList<Boolean> = mutableListOf()
    var previewTelemetrySummaryJson: String = ""
    var previewTelemetryResetCount: Int = 0
    var previewStatusResultJson: String = ""

    override fun setPreviewSmoothnessMode(mode: Int) {
        previewSmoothnessModes += mode
    }

    override fun setPreviewDisplayRefreshRateHz(refreshHz: Float) {
        previewRefreshRatesHz += refreshHz
    }

    override fun notifyPreviewTouchActive(active: Boolean) {
        previewTouchActiveEvents += active
    }

    override fun setPreviewGuardState(
        thermalThrottle: Boolean,
        thermalCritical: Boolean,
        pipOrHidden: Boolean,
        staleGuardBlocked: Boolean,
    ) {
        previewGuardStates += listOf(thermalThrottle, thermalCritical, pipOrHidden, staleGuardBlocked)
    }

    override fun setPreviewTelemetryDebugEnabled(enabled: Boolean) {
        previewTelemetryDebugEvents += enabled
    }

    override fun exportPreviewTelemetrySummaryJson(): String = previewTelemetrySummaryJson

    override fun resetPreviewTelemetry() {
        previewTelemetryResetCount++
    }

    override fun getPreviewStatusJson(): String = previewStatusResultJson

    override fun pinchVirtualDisplay(
        cx: Int,
        cy: Int,
        startRadius: Int,
        endRadius: Int,
        durationMs: Int,
        steps: Int,
    ): Boolean = false

    var lastSetupDiagnosisJson: String = ""
    override fun getLastSetupDiagnosis(): String = lastSetupDiagnosisJson

    var displayDiagnosticsJson: String = ""
    override fun getDisplayDiagnosticsJson(executionId: String?, targetPackage: String?): String =
        displayDiagnosticsJson

    var lastRunResultJsonByExecution: MutableMap<String, String> = mutableMapOf()
    override fun getLastRunResultJson(executionId: String?): String =
        executionId?.let { lastRunResultJsonByExecution[it] }.orEmpty()

    var registeredClientDeathToken: IBinder? = null
        private set
    var registerClientDeathTokenCount: Int = 0
        private set

    override fun registerClientDeathToken(token: IBinder?) {
        registerClientDeathTokenCount++
        registeredClientDeathToken = token
    }

    var stagedPiMatchHandler: ((fingerprint: String?) -> String)? = null
    var stagePiFromPipeHandler: ((readFd: ParcelFileDescriptor?, fingerprint: String?) -> String)? = null
    var getStagedPiCalls: MutableList<String?> = mutableListOf()
        private set
    var stagePiFromPipeCalls: MutableList<String?> = mutableListOf()
        private set

    override fun getStagedPiRootIfMatches(fingerprint: String?): String {
        getStagedPiCalls += fingerprint
        return stagedPiMatchHandler?.invoke(fingerprint).orEmpty()
    }

    override fun stagePiFromPipe(readFd: ParcelFileDescriptor?, fingerprint: String?): String {
        stagePiFromPipeCalls += fingerprint
        return stagePiFromPipeHandler?.invoke(readFd, fingerprint).orEmpty()
    }

    var migrateAppToPrimaryDisplayResult: Boolean = true
    var migrateAppToPrimaryDisplayCalls: MutableList<String?> = mutableListOf()
        private set
    var migrateAppToPrimaryDisplayHandler: ((packageName: String?) -> Boolean)? = null

    override fun migrateAppToPrimaryDisplay(packageName: String?): Boolean {
        migrateAppToPrimaryDisplayCalls += packageName
        return migrateAppToPrimaryDisplayHandler?.invoke(packageName) ?: migrateAppToPrimaryDisplayResult
    }

    var trimMemoryCalls: MutableList<Int> = mutableListOf()
        private set

    override fun trimMemory(level: Int) {
        trimMemoryCalls += level
    }

    val primaryScreenKeepOnCalls = mutableListOf<Boolean>()
    override fun setPrimaryScreenKeepOn(enabled: Boolean) {
        primaryScreenKeepOnCalls += enabled
    }

    var millisSinceForceStopHandler: ((String?) -> Long)? = null
    val millisSinceForceStopCalls = mutableListOf<String?>()
    override fun millisSinceForceStop(packageName: String?): Long {
        millisSinceForceStopCalls += packageName
        return millisSinceForceStopHandler?.invoke(packageName) ?: -1L
    }
}

/** [service] 为 null 即「特权进程没连上」，收尾路径要走这条 */
class FakePrivilegedServicePort(
    var service: RemoteService? = FakePrivilegedService(),
) : PrivilegedServicePort {

    private val _state = MutableStateFlow(PrivilegedServiceState.Connected)
    override val serviceState: StateFlow<PrivilegedServiceState> = _state.asStateFlow()

    fun emit(state: PrivilegedServiceState) {
        _state.value = state
    }

    override var currentBackend: RemoteBackend? = RemoteBackend.SHIZUKU

    var unbindCount = 0

    override fun bind(force: Boolean) = Unit
    override fun unbind() {
        unbindCount++
    }

    override fun serviceOrNull(): RemoteService? = service

    /** 非 null 时 [useService] 先挂在这上面，测 Preparing 窗口 */
    var holdUseService: kotlinx.coroutines.CompletableDeferred<Unit>? = null

    override suspend fun <R> useService(action: suspend (RemoteService) -> R): R {
        holdUseService?.await()
        return action(checkNotNull(service) { "fake service unavailable" })
    }

    /** 非 null 时 [callOrRestart] 遇到同名调用就当它卡死，抛 [RemoteCallStuckException] 而不调 */
    var stuckCall: String? = null

    override suspend fun <R> callOrRestart(
        service: RemoteService,
        call: String,
        timeoutMs: Long,
        block: (RemoteService) -> R,
    ): R {
        if (call == stuckCall) throw RemoteCallStuckException(call, threadDump = null)
        return block(service)
    }

    /** 非 null 时 [connect] 直接交回它；null 时按 [service] 在不在给 Connected / Failed */
    var connectResult: ServiceConnectResult? = null
    var connectCount: Int = 0
        private set

    override suspend fun connect(): ServiceConnectResult {
        connectCount++
        connectResult?.let { return it }
        return if (service != null) {
            ServiceConnectResult.Connected
        } else {
            ServiceConnectResult.Failed(RemoteBackend.SHIZUKU, IllegalStateException("fake service unavailable"))
        }
    }
}
