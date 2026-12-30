package com.aliothmoon.maafw.remote

import android.graphics.Bitmap
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.os.Process
import android.provider.Settings
import android.view.Display
import android.view.Surface
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.bridge.DisplayInputDiagRing
import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.bridge.TextInputDispatcher
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.constant.ShellDirs
import com.aliothmoon.maafw.log.toWireJson
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.remote.internal.ActivityUtils
import com.aliothmoon.maafw.remote.internal.AppWatchdog
import com.aliothmoon.maafw.remote.internal.BackgroundDisplay
import com.aliothmoon.maafw.remote.internal.DisplayLifecycle
import com.aliothmoon.maafw.remote.internal.DisplayPinEnforcer
import com.aliothmoon.maafw.remote.internal.GameFpsMonitor
import com.aliothmoon.maafw.remote.internal.GestureRecorder
import com.aliothmoon.maafw.remote.internal.InputLeaseOwner
import com.aliothmoon.maafw.remote.internal.PathDiagnosis
import com.aliothmoon.maafw.remote.internal.PermissionGrantHelper
import com.aliothmoon.maafw.remote.internal.PowerController
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager
import com.aliothmoon.maafw.remote.internal.PrivilegedCoroutineGuard
import com.aliothmoon.maafw.remote.internal.ProcessExitQuery
import com.aliothmoon.maafw.remote.internal.RemoteDisplayControlHelper
import com.aliothmoon.maafw.remote.internal.RemotePreviewSessionCoordinator
import com.aliothmoon.maafw.remote.internal.RunSessionTracker
import com.aliothmoon.maafw.remote.internal.ScreenManager
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard
import com.aliothmoon.maafw.remote.internal.SystemLogDump
import com.aliothmoon.maafw.remote.internal.ThreadDump
import com.aliothmoon.maafw.remote.internal.TouchDisableModeGuard
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import com.aliothmoon.maafw.remote.internal.WakeUnlockController
import com.aliothmoon.maafw.remote.internal.XmsfFirewall
import com.aliothmoon.maafw.remote.internal.buildInputRecoveryDiagnosticsJson
import com.aliothmoon.maafw.remote.internal.executeRelaunchTargetAppForRecovery
import com.aliothmoon.maafw.remote.recovery.RecoveryCoordinator
import com.aliothmoon.maafw.root.ProcessExit
import com.aliothmoon.maafw.root.RootUserService
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.Workarounds
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * 特权进程的 AIDL Binder 入口与薄委托门面：由 Shizuku 或 root starter 反射实例化，构造函数禁止抛出。
 *
 * 具体生命周期、预览会话/触控/保活、抓帧/手势/权限/诊断构建已模块化拆至 `remote/internal/`。
 */
class RemoteServiceImpl : RemoteService.Stub() {

    private val virtualDisplayMode = AtomicInteger(DisplayMode.BACKGROUND)
    private val appPid = AtomicInteger(0)
    private val destroyed = AtomicBoolean(false)
    private val automationStopRequested = AtomicBoolean(false)
    private val l4RecoveryInProgress = AtomicBoolean(false)
    private val setupAttemptSeq = AtomicInteger(0)
    private val runSessionTracker = RunSessionTracker()

    @Volatile private var piRoot: String? = null
    @Volatile private var logDir: String? = null
    @Volatile private var lastSetupDiagnosisJson: String = ""

    private val clientDeathLink = ClientDeathLink(onClientDied = { reason ->
        Ln.w("$TAG: client death trigger ($reason), destroying remote service")
        destroy()
    })

    private val runnerDelegate = lazy {
        MaaRunner(
            agentHost = agentHost,
            // 直接透传 ::releaseAutomationTouches，仅清理自动化槽位且由 MaaRunner.releaseTouchesSafely 传播 false/异常到 cleanupErrors
            onReleaseTouches = ::releaseAutomationTouches,
            currentDisplayGeneration = { BackgroundDisplay.displayGeneration() },
            onRunFinishedForSession = ::onRunnerFinished,
            isAppStrictlyOnVirtualDisplay = ::isAppStrictlyOnVirtualDisplay,
            getInputRecoveryDiagnosticsJson = ::getInputRecoveryDiagnosticsJson,
            relaunchTargetAppForRecovery = ::relaunchTargetAppForRecovery,
        )
    }
    private val runner: MaaRunner by runnerDelegate
    private val agentHost: ExecAgentHost by lazy {
        ExecAgentHost(
            onOutput = { line, fromStderr -> runner.onAgentLine(line, fromStderr) },
            onExit = { runner.onAgentExited(it) },
            crashDir = { logDir?.let { File(it, AppFiles.CRASH_DIR) } },
        )
    }

    private val previewSession = RemotePreviewSessionCoordinator(
        virtualDisplayMode = virtualDisplayMode,
        destroyed = destroyed,
        isTaskRunning = ::isTaskKeepAlive,
        stopRunnerForFailure = { errorCode, reason -> runner.stopForFailure(errorCode = errorCode, reason = reason) },
        releaseAutomationTouches = ::releaseAutomationTouches,
        onAutomationStopRequested = { automationStopRequested.set(true) },
    )

    init {
        RemoteBootTrace.mark("CTOR_START")
        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir },
            isMainThread = PrivilegedCoroutineGuard::isAndroidMainLooperThread,
        )
        Workarounds.apply()
        DriverClass.setInputLeaseManager(previewSession.inputLease)
        DriverClass.setAutomationRunningChecker {
            !destroyed.get() && isTaskKeepAlive() && !automationStopRequested.get()
        }
        DriverClass.setInputAnomalyListener(previewSession::scheduleAsyncInputRecovery)
        Runtime.getRuntime().addShutdownHook(
            Thread { runCatching(::cleanup) }.apply { name = "remote-shutdown-hook" },
        )
        startHeartbeatWatchdog()
        // 后台先完成恢复日志领养并兜底恢复上一实例残留的 xmsf 断网规则；构造函数不能阻塞
        Thread {
            runCatching { ensureRecoveryReady() }
                .onFailure { Ln.w("$TAG: recovery session boot init failed: ${it.message}") }
            runCatching(XmsfFirewall::ensureRestored)
        }.apply { name = "xmsf-boot-restore" }.start()
        RemoteBootTrace.mark("CTOR_DONE")
    }

    private fun ensureRecoveryReady(): Boolean =
        RecoveryCoordinator.ensureSessionReady(userId = RootUserService.callerUserId())

    // ── 进程生命周期、看门狗与基础状态 ──

    override fun destroy() {
        destroyed.set(true)
        ProcessExit.exit("destroy requested") {
            executeRemoteDestroyCleanup(
                unlinkClientDeath = clientDeathLink::unlink,
                stopWatchdog = {
                    DisplayPinEnforcer.stop()
                    AppWatchdog.stopWatching()
                },
                stopStaleFrameGuard = StaleFrameGuard::stop,
                stopRunner = { if (runnerDelegate.isInitialized()) runner.stop() },
                cancelTouches = { cancelTouches() },
                clearTouchCallback = { InputControlUtils.setTouchCallback(null) },
                clearTextSink = { TextInputDispatcher.sink = null },
                stopGameFps = GameFpsMonitor::stop,
                destroyScreenSize = ScreenManager::destroy,
                destroyPower = PowerController::destroy,
                restoreXmsf = { XmsfFirewall.restoreIfNeeded() },
                stopPrimaryDisplay = PrimaryDisplayManager::stop,
                stopVirtualDisplay = BackgroundDisplay::stop,
                shutdownPreview = previewSession::shutdownPreview,
                destroyRunner = { if (runnerDelegate.isInitialized()) runner.destroy() },
                runUnderRecoveryLease = RecoveryCoordinator::runEmergencyCleanupUnderLease,
            )
        }
    }

    override fun exit() = destroy()

    override fun version(): String = buildString {
        append("bridge=").append(if (NativeBridgeLib.LOADED) NativeBridgeLib.ping() else "not loaded")
        append(" uid=").append(Process.myUid())
        append(" pid=").append(Process.myPid())
        append(" pi=").append(piRoot ?: "unset")
    }

    override fun pid(): Int = Process.myPid()

    override fun watchdogState(): Int {
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return AppWatchdog.STATE_IDLE
        val state = AppWatchdog.state.value
        if (state != AppWatchdog.STATE_IDLE) return state
        val displayId = BackgroundDisplay.displayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return state
        val target = AppWatchdog.targetPackage
        val onDisplay = if (target != null) {
            ActivityUtils.isAppOnDisplay(target, displayId)
        } else {
            ActivityUtils.probeDisplay(displayId) is ActivityUtils.DisplayOccupancy.Occupied
        }
        return if (onDisplay) AppWatchdog.STATE_READY else state
    }

    override fun watchdogTargetPackage(): String = AppWatchdog.targetPackage.orEmpty()

    // ── 亮屏、解锁与手势录制 ──

    override fun unlock(credential: String?): Int {
        TouchDisableModeGuard.restoreIfNeeded()
        return WakeUnlockController.unlock(credential.orEmpty())
    }

    override fun testUnlock(credential: String?): Int {
        TouchDisableModeGuard.restoreIfNeeded()
        return WakeUnlockController.testUnlock(credential.orEmpty())
    }

    override fun lockAndSleep(): Int = WakeUnlockController.lockAndSleep()

    override fun startGestureRecord(timeoutMs: Int) {
        TouchDisableModeGuard.restoreIfNeeded()
        GestureRecorder.start(timeoutMs)
    }

    override fun pollGestureRecord(): String = GestureRecorder.poll()
    override fun cancelGestureRecord() = GestureRecorder.cancel()

    override fun unlockWithGesture(gestureJson: String?): Int {
        TouchDisableModeGuard.restoreIfNeeded()
        return WakeUnlockController.unlockWithGesture(gestureJson.orEmpty())
    }

    override fun testUnlockGesture(gestureJson: String?): Int {
        TouchDisableModeGuard.restoreIfNeeded()
        return WakeUnlockController.testUnlockGesture(gestureJson.orEmpty())
    }

    /** App 侧软件屏保主屏常亮态同步入口（HyperOS 防变暗保活，AIDL = 124）。 */
    override fun setPrimaryScreenKeepOn(enabled: Boolean) {
        PowerController.setPrimaryScreenKeepOn(enabled)
    }

    override fun isScreenOn(): Boolean =
        !PowerController.isPoweredOff() &&
            runCatching { ServiceManager.getPowerManager().isScreenOn(0) }.getOrDefault(true)

    override fun isSmartResolutionEnabled(): Boolean = try {
        Settings.Global.getInt(FakeContext.get().contentResolver, "low_resolution_switch", 0) == 1
    } catch (e: Exception) {
        Ln.w("$TAG: read low_resolution_switch failed", e)
        false
    }

    override fun setPackageNetworkingEnabled(packageName: String?, enabled: Boolean): Boolean {
        if (packageName.isNullOrBlank()) return false
        val ready = ensureRecoveryReady()
        if (!enabled && !ready) return false
        return XmsfFirewall.setNetworkingEnabled(packageName, enabled)
    }

    override fun stopTargetApp(): Boolean {
        val target = AppWatchdog.targetPackage ?: run {
            Ln.i("$TAG: stopTargetApp skipped, watchdog never acquired a target")
            return false
        }
        return ActivityUtils.forceStop(target, BackgroundDisplay.displayId()).also { stopped ->
            if (stopped) Ln.i("$TAG: force-stopped $target")
        }
    }

    /** 查询距本进程上次主动强停该包经过了多少毫秒（未停过或停完又拉起来了返回 -1，AIDL = 125）。 */
    override fun millisSinceForceStop(packageName: String?): Long =
        packageName?.let(ActivityUtils::millisSinceForceStop) ?: -1L

    override fun heartbeat(pid: Int) { appPid.set(pid) }

    // ── 初始化与系统诊断 ──

    override fun setup(piRoot: String?, logDir: String?, isDebug: Boolean): Boolean {
        ensureRecoveryReady()
        lastSetupDiagnosisJson = ""
        val piDebugDir = piRoot?.takeIf { it.isNotBlank() }?.let { File(it, AppFiles.DEBUG_DIR).absolutePath }
        val report = runCatching {
            PathDiagnosis.diagnoseSetup(piRoot = piRoot, logDir = logDir, piDebugDir = piDebugDir, side = "remote")
        }.getOrElse { err ->
            Ln.e("$TAG: setup diagnosis exception: ${err.message}")
            PathDiagnosis.SetupDiagnosisReport(
                setupAttemptSeq = setupAttemptSeq.incrementAndGet().toLong(),
                side = "remote",
                outcome = "FAILED",
                errorCode = PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE,
                piReady = false,
                unknownReason = "DIAGNOSIS_EXCEPTION:${err.javaClass.simpleName}",
            )
        }
        lastSetupDiagnosisJson = runCatching { report.toJson() }.getOrDefault("")
        if (!report.piReady || piRoot.isNullOrBlank()) {
            Ln.e("$TAG: setup failed (${report.errorCode}): piRoot category=${report.piRootProbe.pathCategory}, errno=${report.piRootProbe.errnoName}")
            return false
        }
        this.piRoot = piRoot
        runner.setProjectRoot(piRoot)
        Thread({
            runCatching {
                val resolved = com.aliothmoon.maafw.remote.internal.GameCachePathResolver.resolve(
                    watchdogPackage = com.aliothmoon.maafw.remote.internal.AppWatchdog.targetPackage,
                )
                if (resolved.cacheRoots.isNotEmpty()) {
                    com.aliothmoon.maafw.remote.internal.GameCachePathResolver.syncLatestUblkSnapshot(
                        resolved.cacheRoots,
                        piRoot,
                    )
                }
            }
        }, "ublk-snapshot-sync").apply {
            isDaemon = true
            start()
        }
        // Android 12 起子进程会被 phantom process killer 收割，在后台线程关闭；
        // 同步跑会拖住不限时的 setup binder 直调，命令卡住整轮就起不来
        if (!PermissionGrantHelper.isPhantomKillerDisabled) {
            Thread({ PermissionGrantHelper.disablePhantomProcessKiller() }, "phantom-killer-setup").apply {
                isDaemon = true
                start()
            }
        }
        runCatching(StaleAgentReaper::reapOnce).onFailure { Ln.w("$TAG: reap stale agents failed: ${it.message}") }
        val resolvedLogDir = resolveAndApplyLogDir(
            requestedLogDir = logDir,
            requestedLogDirWritable = report.logDirWritable,
            fallbackLogDir = ShellDirs.LOG_FALLBACK_DIR,
            isDebug = isDebug,
            ensureWritable = { dir -> RemoteDisplayControlHelper.ensureWritableDir(dir.absolutePath) },
            applyGlobalOptions = runner::applyGlobalOptions,
            degradedReason = report.degradedReason,
        )
        this.logDir = resolvedLogDir.effectiveLogDir
        PrivilegedCoroutineGuard.setLogDirProvider { this.logDir }
        if (!report.piDebugDirWritable) Ln.w("$TAG: PI debug dir not writable, agent file logs degraded")
        RemoteDisplayControlHelper.pruneMaafwBackupsAsync(this.logDir, this.piRoot)
        if (!resolvedLogDir.usedFallback) {
            this.logDir?.let { RemoteDisplayControlHelper.pruneLogcatCapturesAsync(File(it).parentFile) }
        }
        Ln.i("$TAG: setup ok (logDirDegraded=${report.logDirDegraded}, logDirFallback=${resolvedLogDir.usedFallback})")
        return true
    }

    override fun getProcessExitRecords(packageName: String?, sinceMs: Long, maxNum: Int): String =
        ProcessExitQuery.query(packageName, sinceMs, maxNum).toWireJson()

    override fun getVirtualDisplayFlagTier(): Int = BackgroundDisplay.flagTier()

    override fun getVirtualDisplayStatusJson(): String = BackgroundDisplay.status().toWireJson()

    override fun setVirtualDisplayBackend(mode: Int): Boolean = synchronized(DisplayLifecycle.lock) {
        if (destroyed.get()) return@synchronized false
        BackgroundDisplay.setBackendMode(mode)
    }

    override fun dumpSystemLog(sinceMs: Long, untilMs: Long, pid: Int, processPrefix: String?): String =
        SystemLogDump.dump(sinceMs, untilMs, pid, processPrefix.orEmpty())

    override fun dumpThreads(): String = ThreadDump.capture()

    override fun setSaveOnError(enabled: Boolean): Boolean {
        runner.setSaveOnError(enabled)
        return true
    }

    // ── 显示管理 ──

    override fun setVirtualDisplayMode(mode: Int): Boolean = synchronized(DisplayLifecycle.lock) {
        if (destroyed.get()) return@synchronized false
        when (mode) {
            DisplayMode.PRIMARY -> {
                virtualDisplayMode.set(mode)
                stopBackgroundDisplay()
                true
            }
            DisplayMode.BACKGROUND -> {
                PrimaryDisplayManager.stop()
                virtualDisplayMode.set(mode)
                previewSession.syncBgrConsumerActive()
                true
            }
            else -> false
        }
    }

    override fun setVirtualDisplayResolution(width: Int, height: Int, dpi: Int) = synchronized(DisplayLifecycle.lock) {
        if (destroyed.get()) return@synchronized
        BackgroundDisplay.setResolution(width, height, dpi)
        previewSession.syncUserActivityKeepAlive()
    }

    override fun startVirtualDisplay(): Int = synchronized(DisplayLifecycle.lock) {
        if (destroyed.get()) return@synchronized DefaultDisplayConfig.DISPLAY_NONE
        when (virtualDisplayMode.get()) {
            DisplayMode.PRIMARY -> PrimaryDisplayManager.start()
            DisplayMode.BACKGROUND -> startBackgroundDisplay()
            else -> DefaultDisplayConfig.DISPLAY_NONE
        }
    }

    private fun startBackgroundDisplay(): Int {
        val reused = BackgroundDisplay.displayId()
        val recreateRequested = previewSession.pendingVirtualDisplayRecreate.getAndSet(false)
        var composingVerified = false
        if (reused != DefaultDisplayConfig.DISPLAY_NONE) {
            val problem = when {
                recreateRequested -> "recreate requested"
                !PowerController.ensureDisplayAwake(reused) -> "asleep"
                !BackgroundDisplay.stillComposes() -> "no longer composing"
                else -> null
            }
            if (problem != null) {
                Ln.w("$TAG: display $reused $problem, recreating")
                stopBackgroundDisplay()
            } else {
                composingVerified = true
            }
        }
        val cfg = BackgroundDisplay.config()
        var confirm = BackgroundDisplay.ensureConfiguredDisplay(
            cfg.width,
            cfg.height,
            cfg.dpi,
            strictMatch = true,
            verifyComposing = !composingVerified,
        )
        if (!confirm.ok && confirm.failureCode == DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH) {
            Ln.w(
                "$TAG: strict VD geometry verification failed (${confirm.geometryMismatchReason ?: confirm.failureDetail}), " +
                    "retrying non-strict start so actual display size/rotation remain observable",
            )
            confirm = BackgroundDisplay.ensureConfiguredDisplay(
                cfg.width,
                cfg.height,
                cfg.dpi,
                strictMatch = false,
                verifyComposing = false,
            )
        }
        if (confirm.geometryMismatchReason != null) {
            Ln.w(
                "$TAG: VD started with geometry mismatch=${confirm.geometryMismatchReason} " +
                    "req=${confirm.requestedWidth}x${confirm.requestedHeight} " +
                    "actual=${confirm.actualWidth}x${confirm.actualHeight} rot=${confirm.rotation}",
            )
        }
        previewSession.syncUserActivityKeepAlive()
        return confirm.displayId
    }

    private fun stopBackgroundDisplay() {
        GameFpsMonitor.stop()
        StaleFrameGuard.stop()
        BackgroundDisplay.stop()
        previewSession.onBackgroundDisplayStopped()
    }

    override fun stopVirtualDisplay() {
        stopDisplayWatchersUnconditional()
        GameFpsMonitor.stop()
        synchronized(DisplayLifecycle.lock) {
            when (virtualDisplayMode.get()) {
                DisplayMode.PRIMARY -> {
                    PrimaryDisplayManager.stop()
                    NativeBridgeLib.setBgrConsumerActive(false)
                }
                DisplayMode.BACKGROUND -> stopBackgroundDisplay()
            }
        }
    }

    override fun isAppOnVirtualDisplay(packageName: String): Boolean {
        val displayId = BackgroundDisplay.displayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return true
        return ActivityUtils.isAppOnDisplay(packageName, displayId).also { onDisplay ->
            if (onDisplay && virtualDisplayMode.get() == DisplayMode.BACKGROUND) {
                GameFpsMonitor.ensureStarted(packageName)
            }
        }
    }

    override fun moveAppToVirtualDisplay(packageName: String): Boolean {
        val displayId = BackgroundDisplay.displayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) {
            Ln.w("$TAG: moveAppToVirtualDisplay: no active virtual display")
            return false
        }
        return ActivityUtils.repinAppToDisplay(packageName, displayId)
    }

    override fun migrateAppToPrimaryDisplay(packageName: String?): Boolean = synchronized(DisplayLifecycle.lock) {
        if (destroyed.get()) return@synchronized false
        executeMigrateAppToPrimaryDisplay(
            requestedPackage = packageName,
            watchdogTargetPackage = AppWatchdog.targetPackage,
            isAllowedPackage = ::isAllowedControlPackage,
            extractPackageName = ActivityUtils::packageNameOf,
            activeVirtualDisplayId = BackgroundDisplay::displayId,
            isAppAliveOnVirtualDisplay = ActivityUtils::isAppAliveOnVirtualDisplay,
            stopWatchdog = {
                DisplayPinEnforcer.stop()
                AppWatchdog.stopWatching()
            },
            moveTaskToPrimaryAndVerify = ActivityUtils::moveAppTaskToPrimaryDisplayAndVerify,
            isAppOnPrimary = { pkg -> ActivityUtils.isAppOnDisplay(pkg, Display.DEFAULT_DISPLAY) },
            setModePrimary = { virtualDisplayMode.set(DisplayMode.PRIMARY) },
            stopBackgroundDisplay = ::stopBackgroundDisplay,
            startAppOnPrimary = { spec, forceStop ->
                ActivityUtils.startApp(
                    packageName = spec,
                    displayId = Display.DEFAULT_DISPLAY,
                    forceStop = forceStop,
                    excludeFromRecents = false,
                )
            },
            logInfo = Ln::i,
            logWarn = Ln::w,
        )
    }

    override fun setForceFullscreenOnVirtualDisplay(enabled: Boolean) { ActivityUtils.forceFullscreenOnVirtualDisplay = enabled }

    override fun setDisplayPower(on: Boolean) {
        val ready = ensureRecoveryReady()
        if (!on && !ready) return
        PowerController.setDisplayPower(on)
    }

    override fun setDisplayPowerSync(on: Boolean): Boolean {
        val ready = ensureRecoveryReady()
        if (!on && !ready) return false
        return PowerController.setDisplayPower(on)
    }

    override fun getLastWakeTrace(sinceElapsedMs: Long): String = WakeUnlockController.lastTrace(sinceElapsedMs)
    override fun getVisiblePackages(displayId: Int): List<String>? = ActivityUtils.visiblePackages(displayId)

    override fun setForcedDisplaySize(width: Int, height: Int): Boolean {
        if (!ensureRecoveryReady()) return false
        Ln.i("$TAG: setForcedDisplaySize(${width}x$height)")
        return runCatching { ScreenManager.setForcedDisplaySize(width, height) }
            .onFailure { Ln.e("$TAG: setForcedDisplaySize failed: ${it.message}") }
            .getOrDefault(false)
    }

    override fun clearForcedDisplaySize(): Boolean {
        ensureRecoveryReady()
        Ln.i("$TAG: clearForcedDisplaySize")
        return runCatching { ScreenManager.clearForcedDisplaySize() }
            .onFailure { Ln.e("$TAG: clearForcedDisplaySize failed: ${it.message}") }
            .getOrDefault(false)
    }

    // ── 预览与手动触控 ──

    override fun setMonitorSurface(surface: Surface?) = previewSession.setMonitorSurface(surface)
    override fun setPreviewMinIntervalMs(intervalMs: Int) {
        if (NativeBridgeLib.LOADED) {
            NativeBridgeLib.setPreviewMinIntervalMs(intervalMs)
        }
    }
    override fun setPreviewHeld(held: Boolean) = previewSession.setPreviewHeld(held)

    override fun shutdown(): Boolean {
        Ln.i("$TAG: shutdown requested")
        return runCatching { ServiceManager.getPowerManager().shutdown() }
            .onFailure { Ln.e("$TAG: shutdown failed: ${it.message}") }
            .getOrDefault(false)
    }
    override fun setTouchCallback(callback: ITouchEventCallback?) { InputControlUtils.setTouchCallback(callback) }
    override fun setPreviewSmoothnessMode(mode: Int) { NativeBridgeLib.setPreviewSmoothnessMode(mode) }
    override fun setPreviewDisplayRefreshRateHz(refreshHz: Float) { NativeBridgeLib.setPreviewDisplayRefreshRateHz(refreshHz) }
    override fun notifyPreviewTouchActive(active: Boolean) { NativeBridgeLib.notifyPreviewTouchActive(active) }
    override fun setPreviewGuardState(
        thermalThrottle: Boolean,
        thermalCritical: Boolean,
        pipOrHidden: Boolean,
        staleGuardBlocked: Boolean,
    ) = previewSession.setPreviewGuardState(thermalThrottle, thermalCritical, pipOrHidden, staleGuardBlocked)
    override fun setPreviewTelemetryDebugEnabled(enabled: Boolean) { NativeBridgeLib.setPreviewTelemetryDebugEnabled(enabled) }
    override fun exportPreviewTelemetrySummaryJson(): String = NativeBridgeLib.exportPreviewTelemetrySummaryJson()
    override fun resetPreviewTelemetry() { NativeBridgeLib.resetPreviewTelemetry() }
    override fun getPreviewStatusJson(): String = NativeBridgeLib.getPreviewStatusJson()
    override fun setTextInputSink(sink: ITextInputSink?) { TextInputDispatcher.sink = sink }
    override fun touchDown(x: Int, y: Int, contact: Int) = previewSession.touchDown(x, y, contact)
    override fun touchMove(x: Int, y: Int, contact: Int) = previewSession.touchMove(x, y, contact)
    override fun touchUp(x: Int, y: Int, contact: Int) = previewSession.touchUp(x, y, contact)

    // ── 任务执行 ──

    override fun setRunnerCallback(callback: IMaaRunnerCallback?) { runner.setCallback(callback) }

    override fun startRun(runPlanJson: String?): Boolean {
        if (runPlanJson.isNullOrBlank()) return false
        val sessionSeq = runSessionTracker.beginStart()
        val started = try {
            executeStartRun(
                displayMode = virtualDisplayMode.get(),
                setBgrConsumerActive = NativeBridgeLib::setBgrConsumerActive,
                ensureDisplayAwake = {
                    previewSession.backgroundDisplayId()?.let { vdId ->
                        if (!PowerController.ensureDisplayAwake(vdId)) {
                            Ln.w("$TAG: startRun found sleeping VD $vdId that could not be woken in-place")
                        }
                    }
                },
                onRunStartedBackground = {
                    previewSession.backgroundDisplayId()?.let { VirtualDisplayManager.applyFocusBoostIfEnabled(it) }
                },
                blankIfVacant = StaleFrameGuard::blankIfVacant,
                startRunner = {
                    automationStopRequested.set(false)
                    ShellTouchFallback.resetRunCounters()
                    StaleFrameGuard.clearStaleVerdictForNewRun()
                    previewSession.previewShellTracker.invalidateAll()
                    if (previewSession.inputLease.hasActiveNonAutomationLeases()) runCatching { cancelTouches() }
                    runner.start(runPlanJson, runSessionSeq = sessionSeq)
                },
                startWatchdog = {
                    if (!runSessionTracker.isSessionActive(sessionSeq)) return@executeStartRun
                    val isSessionStillActive = { runner.isRunning() && runSessionTracker.isSessionActive(sessionSeq) }
                    AppWatchdog.startWatching(isSessionStillActive)
                    previewSession.backgroundDisplayId()?.let { vdId ->
                        startDisplayPinEnforcerForSession(vdId, sessionSeq)
                    }
                },
                startStaleFrameGuard = {
                    startStaleFrameGuardForSession(sessionSeq)
                },
                syncKeepAlive = previewSession::syncUserActivityKeepAlive,
                syncBgrConsumerOnReject = {
                    runSessionTracker.rollbackStart(sessionSeq)
                    previewSession.syncBgrConsumerActive()
                },
            )
        } catch (t: Throwable) {
            runSessionTracker.rollbackStart(sessionSeq)
            throw t
        }
        if (!started) {
            runSessionTracker.rollbackStart(sessionSeq)
        }
        return started
    }

    override fun stopRun(): Boolean {
        val seq = runSessionTracker.currentSeq()
        return executeStopRun(
            onBeforeRunnerStop = {
                if (seq == 0L || runSessionTracker.matchesCurrent(seq)) {
                    automationStopRequested.set(true)
                    DriverClass.abortPendingAutomationAttempts()
                    previewSession.previewShellTracker.invalidateAll()
                }
            },
            stopRunner = { runner.stop(expectedSessionSeq = seq.takeIf { it != 0L }) },
            stopWatchers = {
                if (seq != 0L) stopDisplayWatchers(expectedSeq = seq)
            },
        )
    }

    override fun stopRunWithFailure(errorCode: String?, reason: String?): Boolean {
        val seq = runSessionTracker.currentSeq()
        return executeStopRun(
            onBeforeRunnerStop = {
                if (seq == 0L || runSessionTracker.matchesCurrent(seq)) {
                    automationStopRequested.set(true)
                    DriverClass.abortPendingAutomationAttempts()
                    previewSession.previewShellTracker.invalidateAll()
                }
            },
            stopRunner = {
                runner.stopForFailure(
                    errorCode = errorCode?.takeIf(String::isNotBlank) ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                    reason = reason.orEmpty(),
                    expectedSessionSeq = seq.takeIf { it != 0L },
                )
            },
            stopWatchers = {
                if (seq != 0L) stopDisplayWatchers(expectedSeq = seq)
            },
        )
    }

    override fun isRunning(): Boolean = runner.isRunning()

    override fun trimMemory(level: Int) {
        if (destroyed.get() || !runnerDelegate.isInitialized()) return
        runner.trimMemory(level)
    }
    override fun saveCachedImage(path: String?): Boolean = !path.isNullOrBlank() && runner.saveCachedImage(path)
    override fun saveDisplayFrame(path: String?): Boolean = RemoteDisplayControlHelper.saveDisplayFrame(path)
    override fun captureFrameJpeg(quality: Int): ByteArray? = RemoteDisplayControlHelper.captureFrameJpeg(quality)
    override fun getGameFps(): Float = GameFpsMonitor.currentFps()

    // ── MCP 虚拟屏控制与诊断 ──

    override fun getVirtualDisplayId(): Int = previewSession.activeVirtualDisplayId()

    override fun getVirtualDisplayInfo(): String =
        RemoteDisplayControlHelper.buildVirtualDisplayInfoJson(
            previewSession.activeVirtualDisplayId(),
            virtualDisplayMode.get(),
            previewSession.inputLease,
        )

    override fun launchAppOnVirtualDisplay(packageName: String?, forceStop: Boolean): Boolean {
        val displayId = previewSession.activeVirtualDisplayId()
        if (displayId <= 0 || !isAllowedControlPackage(packageName)) return false
        return ActivityUtils.startApp(packageName!!.trim(), displayId, forceStop = forceStop)
    }

    override fun stopPackage(packageName: String?): Boolean {
        if (!isAllowedControlPackage(packageName)) {
            Ln.w("$TAG: stopPackage rejected disallowed package")
            return false
        }
        val pkg = ActivityUtils.packageNameOf(packageName!!.trim())
        return ActivityUtils.forceStop(pkg, previewSession.activeVirtualDisplayId())
    }

    override fun tapVirtualDisplay(x: Int, y: Int, durationMs: Int, contact: Int): Boolean =
        RemoteDisplayControlHelper.tapVirtualDisplay(
            previewSession.activeVirtualDisplayId(), previewSession.inputLease, x, y, durationMs, contact,
        )

    override fun cancelTouches(): Boolean {
        previewSession.previewShellTracker.clear()
        DriverClass.abortPendingAutomationAttempts()
        previewSession.inputLease.releaseAll()
        val displayId = previewSession.activeVirtualDisplayId()
        if (displayId <= 0) return false
        InputControlUtils.cancel(displayId)
        return true
    }

    internal fun releaseAutomationTouches(runId: String?, displayId: Int): Boolean =
        executeReleaseAutomationTouches(
            runId = runId,
            displayId = displayId,
            leaseManager = previewSession.inputLease,
            abortPendingAutomationAttempts = DriverClass::abortPendingAutomationAttempts,
            hasActiveContacts = {
                if (displayId >= Display.DEFAULT_DISPLAY) {
                    InputControlUtils.hasActiveContacts(displayId)
                } else {
                    InputControlUtils.hasAnyActiveContacts()
                }
            },
            releaseContact = { contact, targetDisplayId -> InputControlUtils.releaseContact(contact, targetDisplayId) },
            cancelDisplay = { targetDisplayId -> InputControlUtils.cancelWithResult(targetDisplayId) },
        )

    override fun inputTextOnVirtualDisplay(text: String?): Boolean =
        RemoteDisplayControlHelper.inputTextOnVirtualDisplay(
            previewSession.activeVirtualDisplayId(), previewSession.inputLease, text,
        )

    override fun saveDisplayFrameJpeg(path: String?, quality: Int): Boolean {
        val target = RemoteDisplayControlHelper.resolveAllowedCaptureFile(path, piRoot, logDir) ?: return false
        return RemoteDisplayControlHelper.writeDisplayFrame(target, Bitmap.CompressFormat.JPEG, quality.coerceIn(1, 100))
    }

    override fun swipeVirtualDisplay(
        x1: Int,
        y1: Int,
        x2: Int,
        y2: Int,
        durationMs: Int,
        steps: Int,
        contact: Int,
    ): Boolean = RemoteDisplayControlHelper.swipeVirtualDisplay(
        previewSession.activeVirtualDisplayId(), previewSession.inputLease, x1, y1, x2, y2, durationMs, steps, contact,
    )

    override fun holdAndSaveDisplayFrame(
        x: Int,
        y: Int,
        moveToX: Int,
        moveToY: Int,
        holdMs: Int,
        framePath: String?,
        releaseAfter: Boolean,
        contact: Int,
    ): Boolean = RemoteDisplayControlHelper.holdAndSaveDisplayFrame(
        previewSession.activeVirtualDisplayId(), previewSession.inputLease, piRoot, logDir,
        x, y, moveToX, moveToY, DEFAULT_HOLD_BEFORE_DRAG_MS, holdMs, framePath, releaseAfter, contact,
    )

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
    ): Boolean = RemoteDisplayControlHelper.holdAndSaveDisplayFrame(
        previewSession.activeVirtualDisplayId(), previewSession.inputLease, piRoot, logDir,
        x, y, moveToX, moveToY, holdBeforeDragMs, holdMs, framePath, releaseAfter, contact,
    )

    override fun pinchVirtualDisplay(
        cx: Int,
        cy: Int,
        startRadius: Int,
        endRadius: Int,
        durationMs: Int,
        steps: Int,
    ): Boolean = RemoteDisplayControlHelper.pinchVirtualDisplay(
        previewSession.activeVirtualDisplayId(), previewSession.inputLease, cx, cy, startRadius, endRadius, durationMs, steps,
    )

    override fun getLastSetupDiagnosis(): String = lastSetupDiagnosisJson

    override fun recoverVirtualDisplayInputInPlace(displayId: Int, reason: String?): String =
        previewSession.recoverVirtualDisplayInputInPlace(displayId, reason)

    override fun getDisplayDiagnosticsJson(executionId: String?, targetPackage: String?): String {
        val modeName = if (virtualDisplayMode.get() == DisplayMode.PRIMARY) "foreground" else "background"
        val resolvedPkg = targetPackage?.takeIf { it.isNotBlank() } ?: AppWatchdog.targetPackage
        val inputRecovery = previewSession.snapshotInputRecovery()
        val l4Telemetry = previewSession.snapshotL4Recovery()
        val snapshot = BackgroundDisplay.buildDiagnosticsSnapshot(
            executionId = executionId?.takeIf { it.isNotBlank() },
            targetPackage = resolvedPkg,
            mode = modeName,
            previewTouchRejectedByLeaseCount = previewSession.inputLease.previewTouchRejectedByLeaseCount(),
            previewTouchLastRejectionReason = previewSession.inputLease.previewTouchLastRejectionReason(),
            l1ToL3LastResult = inputRecovery.lastResult,
            l1ToL3CircuitBroken = inputRecovery.circuitBroken,
            l4TriggerCount = l4Telemetry.triggerCount,
            l4LastReason = l4Telemetry.lastReason.takeIf { it.isNotBlank() },
            l4RecreatedVd = if (l4Telemetry.triggerCount > 0L) l4Telemetry.recreatedVd else null,
            l4PrevDisplayGeneration = l4Telemetry.prevDisplayGeneration.takeIf { l4Telemetry.triggerCount > 0L && it > 0L },
            l4NewDisplayGeneration = l4Telemetry.newDisplayGeneration.takeIf { l4Telemetry.triggerCount > 0L && it > 0L },
            lastAppStartFirstFrameMs = DriverClass.getLastAppStartFirstFrameMs().takeIf { it >= 0L },
            lastAppStartOutcome = DriverClass.getLastAppStartOutcome().takeIf { it.isNotBlank() },
        )
        return DisplayDiagnosticsBuilder.encodeToJson(snapshot)
    }

    override fun getDisplayInputDiagEventsJsonl(): String = DisplayInputDiagRing.exportJsonl()

    override fun getInputRecoveryDiagnosticsJson(): String = runCatching {
        val coldStart = StaleFrameGuard.isWithinColdStartAppLaunchWindow() ||
            (runnerDelegate.isInitialized() && runner.isColdStartTaskActive())
        buildInputRecoveryDiagnosticsJson(
            inputRecovery = previewSession.snapshotInputRecovery(),
            touchDiagnostics = InputControlUtils.getDiagnostics(),
            lastDirectFailureSecurityException = InputControlUtils.wasLastDirectFailureSecurityException(),
            l4Telemetry = previewSession.snapshotL4Recovery(),
            lastAppStartFirstFrameMs = DriverClass.getLastAppStartFirstFrameMs(),
            lastAppStartOutcome = DriverClass.getLastAppStartOutcome(),
            needsVirtualDisplayRecreate = previewSession.pendingVirtualDisplayRecreate.get(),
            inColdStartWindow = coldStart,
        )
    }.onFailure { err ->
        Ln.w("$TAG: getInputRecoveryDiagnosticsJson failed: ${err.message}")
    }.getOrDefault("{}")

    override fun isAppStrictlyOnVirtualDisplay(packageName: String?): Boolean {
        if (packageName.isNullOrBlank()) return false
        val displayId = previewSession.activeVirtualDisplayId()
        if (displayId <= Display.DEFAULT_DISPLAY) return false
        return ActivityUtils.isAppStrictlyOnVirtualDisplay(packageName, displayId)
    }

    override fun relaunchTargetAppForRecovery(
        packageName: String?,
        recreateVd: Boolean,
        reason: String?,
    ): String = executeRelaunchTargetAppForRecovery(
        requestedPackage = packageName,
        watchdogTargetPackage = AppWatchdog.targetPackage,
        recreateVd = recreateVd,
        reason = reason,
        isDestroyed = destroyed::get,
        displayMode = virtualDisplayMode::get,
        inProgressGuard = l4RecoveryInProgress,
        isAllowedPackage = ::isAllowedControlPackage,
        extractPackageName = ActivityUtils::packageNameOf,
        resolveLaunchTarget = GameServerPackageResolver::resolveLaunchTarget,
        activeVirtualDisplayId = previewSession::activeVirtualDisplayId,
        currentDisplayGeneration = BackgroundDisplay::displayGeneration,
        isVirtualDisplayHealthy = { vdId ->
            PowerController.ensureDisplayAwake(vdId) && BackgroundDisplay.stillComposes()
        },
        hasPendingVirtualDisplayRecreate = previewSession.pendingVirtualDisplayRecreate::get,
        recreateVirtualDisplay = {
            synchronized(DisplayLifecycle.lock) {
                if (destroyed.get() || virtualDisplayMode.get() != DisplayMode.BACKGROUND) {
                    return@synchronized DefaultDisplayConfig.DISPLAY_NONE
                }
                previewSession.pendingVirtualDisplayRecreate.set(true)
                startBackgroundDisplay()
            }
        },
        abortPendingAutomationAttempts = DriverClass::abortPendingAutomationAttempts,
        releaseAutomationLease = { previewSession.inputLease.releaseByOwner(InputLeaseOwner.AUTOMATION) },
        cancelVirtualDisplayTouches = InputControlUtils::cancelWithResult,
        forceStopWithoutBlank = ActivityUtils::forceStopWithoutBlank,
        blankAfterKill = StaleFrameGuard::blankAfterKill,
        markAppLaunchStarted = StaleFrameGuard::markAppLaunchStarted,
        resetInputRecoveryState = {
            InputControlUtils.resetConsecutiveDirectFailures()
            previewSession.resetInputRecoveryWindowForL4()
        },
        startAppStrict = { target, vdId -> DriverClass.startApp(target, vdId, false) },
        lastAppStartFirstFrameMs = DriverClass::getLastAppStartFirstFrameMs,
        lastAppStartOutcome = DriverClass::getLastAppStartOutcome,
        verifyBackgroundDisplayLocked = { expectedVdId, expectedGen ->
            synchronized(DisplayLifecycle.lock) {
                !destroyed.get() &&
                    virtualDisplayMode.get() == DisplayMode.BACKGROUND &&
                    expectedVdId > Display.DEFAULT_DISPLAY &&
                    previewSession.activeVirtualDisplayId() == expectedVdId &&
                    BackgroundDisplay.displayGeneration() == expectedGen
            }
        },
        isAppOnVirtualDisplayForPreKill = { pkg, vdId ->
            vdId > Display.DEFAULT_DISPLAY && ActivityUtils.isAppAliveOnVirtualDisplay(pkg, vdId)
        },
        onRelaunchSucceeded = { vdId, recreatedVd ->
            previewSession.syncUserActivityKeepAlive()
            VirtualDisplayManager.applyFocusBoostIfEnabled(vdId)
            val currentSeq = runSessionTracker.currentSeq()
            if (!destroyed.get() &&
                virtualDisplayMode.get() == DisplayMode.BACKGROUND &&
                runnerDelegate.isInitialized() &&
                runner.isRunning() &&
                runSessionTracker.isSessionActive(currentSeq)
            ) {
                startDisplayPinEnforcerForSession(vdId, currentSeq)
                if (recreatedVd || !previewSession.staleFrameGuardActive.get()) {
                    startStaleFrameGuardForSession(currentSeq)
                }
                previewSession.syncBgrConsumerActive()
            }
        },
        recordL4Telemetry = { telemetryReason, didRecreate, prevGen, newGen ->
            previewSession.recordL4Recovery(telemetryReason, didRecreate, prevGen, newGen)
        },
    ).toJson()

    override fun getLastRunResultJson(executionId: String?): String =
        if (runnerDelegate.isInitialized()) runner.getLastRunResultJson(executionId.orEmpty()) else ""

    override fun registerClientDeathToken(token: IBinder?) {
        if (!destroyed.get()) clientDeathLink.register(token)
    }

    override fun getStagedPiRootIfMatches(fingerprint: String?): String =
        RemoteDisplayControlHelper.getStagedPiRootIfMatches(fingerprint, destroyed.get())

    override fun stagePiFromPipe(readFd: ParcelFileDescriptor?, fingerprint: String?): String =
        RemoteDisplayControlHelper.stagePiFromPipe(readFd, fingerprint, destroyed.get())

    override fun maaVersion(): String? = MaaFrameworkLoader.library?.MaaVersion()

    override fun grantPermissions(packageName: String?, uid: Int, permissions: Int): Int =
        RemoteDisplayControlHelper.grantPermissions(packageName, uid, permissions)

    override fun isPackageInstalled(packageName: String): Boolean = try {
        FakeContext.get().packageManager.getPackageInfo(packageName, 0)
        true
    } catch (e: Exception) {
        Ln.w("$TAG: isPackageInstalled: $packageName not found", e)
        false
    }

    // ── 内部收尾与心跳监控 ──

    private fun onRunnerFinished(sessionSeq: Long) {
        if (!runSessionTracker.tryClaimFinish(sessionSeq)) {
            Ln.i("$TAG: ignoring stale onRunnerFinished(seq=$sessionSeq, current=${runSessionTracker.currentSeq()})")
            return
        }
        automationStopRequested.set(false)
        DriverClass.abortPendingAutomationAttempts()
        stopDisplayWatchers(expectedSeq = sessionSeq)
        if (!previewSession.isPreviewSurfaceAttached()) {
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        }
        previewSession.syncUserActivityKeepAlive()
        previewSession.syncBgrConsumerActive()
    }

    private fun isAllowedControlPackage(packageName: String?): Boolean =
        isAllowedControlPackageName(
            packageName = packageName,
            watchdogTargetPackage = AppWatchdog.targetPackage,
            selfPackage = BuildConfig.APPLICATION_ID,
        )

    private fun isTaskKeepAlive(): Boolean =
        runnerDelegate.isInitialized() && runner.isRunning() && runSessionTracker.isSessionActive()

    private fun startDisplayPinEnforcerForSession(vdId: Int, sessionSeq: Long) {
        if (!runSessionTracker.isSessionActive(sessionSeq) || vdId <= Display.DEFAULT_DISPLAY) return
        val isSessionStillActive = { runner.isRunning() && runSessionTracker.isSessionActive(sessionSeq) }
        DisplayPinEnforcer.start(
            displayId = vdId,
            isRunActive = isSessionStillActive,
            targetPackageProvider = { AppWatchdog.targetPackage },
        )
    }

    private fun startStaleFrameGuardForSession(sessionSeq: Long) {
        if (!runSessionTracker.isSessionActive(sessionSeq)) return
        val isSessionStillActive = { runner.isRunning() && runSessionTracker.isSessionActive(sessionSeq) }
        previewSession.resetBeforeRunStart()
        previewSession.staleFrameGuardActive.set(true)
        previewSession.pushPreviewGuardStateToNative()
        // 动态读取最新虚拟屏代次，避免 L4 受控重建虚拟屏后继续比对过期旧代次导致误停或漏守
        StaleFrameGuard.start(
            isRunActive = isSessionStillActive,
            expectedDisplayGeneration = BackgroundDisplay::displayGeneration,
            targetPackageProvider = { AppWatchdog.targetPackage },
            isColdStartActive = { runner.isColdStartTaskActive() },
            onVerdict = previewSession::handleStaleFrameVerdict,
            onSilentTouchUnresponsive = previewSession::scheduleAsyncInputRecovery,
        )
    }

    private fun stopDisplayWatchers(expectedSeq: Long) {
        if (!runSessionTracker.matchesCurrent(expectedSeq)) {
            Ln.i("$TAG: ignoring stale stopDisplayWatchers(seq=$expectedSeq, current=${runSessionTracker.currentSeq()})")
            return
        }
        stopDisplayWatchersUnconditional()
    }

    private fun stopDisplayWatchersUnconditional() {
        previewSession.staleFrameGuardActive.set(false)
        previewSession.pushPreviewGuardStateToNative()
        DisplayPinEnforcer.stop()
        AppWatchdog.stopWatching()
        StaleFrameGuard.stop()
    }

    private fun cleanup() {
        destroyed.set(true)
        step("display pin") { DisplayPinEnforcer.stop() }
        step("watchdog") { AppWatchdog.stopWatching() }
        step("stale frame") {
            previewSession.staleFrameGuardActive.set(false)
            previewSession.pushPreviewGuardStateToNative()
            StaleFrameGuard.stop()
        }
        step("cancel touches") { cancelTouches() }
        step("game fps") { GameFpsMonitor.stop() }
        RecoveryCoordinator.runEmergencyCleanupUnderLease {
            step("screen size") { ScreenManager.destroy() }
            step("power") { PowerController.destroy() }
            step("xmsf") { XmsfFirewall.restoreIfNeeded() }
        }
        step("touch disable mode") { TouchDisableModeGuard.restoreIfNeeded() }
        // 在 DisplayLifecycle.lock 下串行停止采集与重置 BGR 消费标志，防止关闭钩子与迟到 Binder 线程交错触发 NativeCapturer UAF
        synchronized(DisplayLifecycle.lock) {
            step("bgr consumer") { NativeBridgeLib.setBgrConsumerActive(false) }
            step("primary display") { PrimaryDisplayManager.stop() }
            step("virtual display") { BackgroundDisplay.stop() }
        }
        step("preview") { previewSession.shutdownPreview() }
    }

    private inline fun step(name: String, action: () -> Unit) {
        runCatching(action).onFailure { Ln.e("$TAG: cleanup $name failed: ${it.message}") }
    }

    private fun startHeartbeatWatchdog() {
        Thread {
            while (!destroyed.get()) {
                try {
                    Thread.sleep(HEARTBEAT_INTERVAL_MS)
                } catch (_: InterruptedException) {
                    return@Thread
                }
                var shouldExit = false
                PrivilegedCoroutineGuard.runGuardedStep("RemoteService.heartbeatWatchdog") {
                    val pid = appPid.get()
                    if (pid <= 0) return@runGuardedStep
                    if (!File("/proc/$pid").exists()) {
                        Ln.w("$TAG: app process (pid=$pid) gone, destroying remote service")
                        destroy()
                        shouldExit = true
                    }
                }
                if (shouldExit) return@Thread
            }
        }.apply {
            name = "remote-heartbeat-watchdog"
            isDaemon = true
            uncaughtExceptionHandler =
                PrivilegedCoroutineGuard.workerThreadExceptionHandler("RemoteService.heartbeatWatchdog")
        }.start()
    }

    internal companion object {
        internal const val MAX_TOUCH_DURATION_MS = 10_000
        internal const val PREVIEW_DETACH_DEBOUNCE_MS = 3_000L
        internal const val DEFAULT_HOLD_BEFORE_DRAG_MS = 260
        internal const val MAX_HOLD_BEFORE_DRAG_MS = 2_000
        internal val ALLOWED_CONTROL_PACKAGES: Set<String> = RemoteDisplayControlHelper.ALLOWED_CONTROL_PACKAGES
        internal val BLOCKED_SYSTEM_PACKAGES: Set<String> = RemoteDisplayControlHelper.BLOCKED_SYSTEM_PACKAGES

        internal fun isAllowedControlPackageName(
            packageName: String?,
            watchdogTargetPackage: String? = null,
            selfPackage: String = BuildConfig.APPLICATION_ID,
        ): Boolean = RemoteDisplayControlHelper.isAllowedControlPackageName(
            packageName = packageName,
            watchdogTargetPackage = watchdogTargetPackage,
            selfPackage = selfPackage,
        )

        const val TAG = "RemoteService"
        const val HEARTBEAT_INTERVAL_MS = 1_000L
        const val PREVIEW_SHUTDOWN_TIMEOUT_MS = 1_000L
    }
}
