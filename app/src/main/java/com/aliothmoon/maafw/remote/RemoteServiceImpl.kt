package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.ITouchEventCallback
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.bridge.TextInputDispatcher
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.constant.ShellDirs
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.remote.internal.ActivityUtils
import com.aliothmoon.maafw.remote.internal.DisplayLifecycle
import com.aliothmoon.maafw.remote.internal.AppWatchdog
import com.aliothmoon.maafw.remote.internal.DisplayPinEnforcer
import com.aliothmoon.maafw.remote.internal.FrameHealthStatus
import com.aliothmoon.maafw.remote.internal.FrameHealthVerdict
import com.aliothmoon.maafw.remote.internal.GameFpsMonitor
import com.aliothmoon.maafw.remote.internal.InputLeaseManager
import com.aliothmoon.maafw.remote.internal.InputLeaseOwner
import com.aliothmoon.maafw.remote.internal.GestureRecorder
import com.aliothmoon.maafw.remote.internal.PermissionGrantHelper
import com.aliothmoon.maafw.remote.internal.RecoveryAction
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.remote.internal.PowerController
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager
import com.aliothmoon.maafw.remote.internal.ScreenManager
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.log.LogExportCollector
import com.aliothmoon.maafw.log.toWireJson
import com.aliothmoon.maafw.remote.internal.LogcatRetention
import com.aliothmoon.maafw.remote.internal.MaafwLogRetention
import com.aliothmoon.maafw.remote.internal.PathDiagnosis
import com.aliothmoon.maafw.remote.internal.PiMirror
import com.aliothmoon.maafw.remote.internal.ProcessExitQuery
import com.aliothmoon.maafw.remote.internal.SystemLogDump
import com.aliothmoon.maafw.remote.internal.ThreadDump
import com.aliothmoon.maafw.remote.internal.VirtualDisplayInputRecoverer
import com.aliothmoon.maafw.remote.internal.VirtualDisplayInputRecoveryResult
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import com.aliothmoon.maafw.remote.internal.WakeUnlockController
import com.aliothmoon.maafw.remote.internal.XmsfFirewall
import com.aliothmoon.maafw.root.ProcessExit
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import com.aliothmoon.maafw.third.Workarounds
import android.graphics.Bitmap
import android.os.Environment
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.os.Process
import android.os.RemoteException
import android.os.SystemClock
import android.provider.Settings
import android.view.Display
import android.view.MotionEvent
import android.view.Surface
import kotlin.math.roundToInt
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * 特权进程的入口对象：由 Shizuku 或 root starter 反射实例化，实例化即完成进程内初始化
 * 构造函数不能抛：抛了 binder 回不去，app 侧只看得到连接超时
 */
class RemoteServiceImpl : RemoteService.Stub() {

    private val virtualDisplayMode = AtomicInteger(DisplayMode.BACKGROUND)
    private val appPid = AtomicInteger(0)
    private val destroyed = AtomicBoolean(false)
    private val clientDeathLink = ClientDeathLink(onClientDied = { reason ->
        Ln.w("$TAG: client death trigger ($reason), destroying remote service")
        destroy()
    })
    private var piRoot: String? = null

    // 两者互相引用：host 要把 child 的输出交回 runner 的回调。用 lazy 打破初始化顺序——
    // host 的 lambda 到真正有输出时才读 runner，那会儿它早已建好
    private val runnerDelegate = lazy {
        MaaRunner(
            agentHost = agentHost,
            onRunFinished = ::onRunnerFinished,
            // 直接透传 ::releaseAutomationTouches，仅清理自动化槽位且由 MaaRunner.releaseTouchesSafely 传播 false/异常到 cleanupErrors
            onReleaseTouches = ::releaseAutomationTouches,
            currentDisplayGeneration = { VirtualDisplayManager.getDisplayGeneration() },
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

    // 主屏真实触摸会占满全局 userActivity 节流，预览或任务期间单独给虚拟屏续命
    private val keepAliveLock = Any()
    private var previewKeepAlive = false
    private var previewSurfaceAttached = false
    private var ownGroupDetachGraceUntilMs = 0L
    private var compatDetachGraceUntilMs = 0L
    private var previewDetachSeq = 0L
    private var pendingDetachFuture: ScheduledFuture<*>? = null
    private val compatManualKeepAliveLease = CompatManualKeepAliveLease()
    private val previewDetachExecutor: ScheduledExecutorService = Executors.newSingleThreadScheduledExecutor { runnable ->
        Thread(runnable, "preview-detach-debounce").apply { isDaemon = true }
    }
    private val staleFrameGuardActive = AtomicBoolean(false)
    // 原地受控恢复失败后标记下次启动前重建 VD，严禁在 MaaRunner 运行中途静默换新 vdId/代次
    private val pendingVirtualDisplayRecreate = AtomicBoolean(false)
    private val staleRecoveryInProgress = AtomicBoolean(false)
    private val lastControlledRecoveryOutcome = AtomicReference<ControlledRecoveryOutcome?>(null)
    // 记录已发起停止请求：在 MaaTaskerPostStop 至 Agent 物理退出的窗口期阻断 shellFallback touchUp 补发点击
    private val automationStopRequested = AtomicBoolean(false)
    // 08-F：预览 / 工具 / 自动任务触控槽位租约隔离，禁止跨归属踩踏与运行中静默抢占
    private val inputLease = InputLeaseManager(isAutomationRunning = ::isTaskKeepAlive)
    // 08-D：后台预览坐标源（实测宽高 + displayGeneration）原子同步与跨代次触控守卫
    private val previewCoordGuard = PreviewCoordinateGuard()
    private val previewShellTracker = PreviewShellGestureTracker()
    private val previewShellExecutor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "preview-shell-touch").apply { isDaemon = true }
    }
    private val inputRecoveryExecutor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "vd-input-recovery").apply { isDaemon = true }
    }
    /** 合并在途异步原地恢复调度，防止高频触控丢弃向无界队列堆积任务风暴。 */
    private val inputRecoveryScheduled = AtomicBoolean(false)
    private val vdInputRecoverer = VirtualDisplayInputRecoverer(
        abortPendingAutomationAttempts = DriverClass::abortPendingAutomationAttempts,
        cancelVirtualDisplayTouches = InputControlUtils::cancelWithResult,
        releaseAutomationLease = { inputLease.releaseByOwner(InputLeaseOwner.AUTOMATION) },
        sendUserActivity = { vdId ->
            runCatching {
                ServiceManager.getPowerManager().userActivity(vdId)
                true
            }.getOrDefault(false)
        },
        focusTargetTaskOrRepin = { vdId ->
            // 与 stopBackgroundDisplay() 并发时复检活跃 VD，绝不向已失效 displayId 投递 repin 落回主屏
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
        dispatchNonStickyProbe = ::dispatchNonStickyInputProbe,
        markVirtualDisplayNeedsRecreate = { pendingVirtualDisplayRecreate.set(true) },
    )

    @Volatile
    private var logDir: String? = null

    @Volatile
    private var lastSetupDiagnosisJson: String = ""

    private val setupAttemptSeq = AtomicInteger(0)

    init {
        RemoteBootTrace.mark("CTOR_START")
        Workarounds.apply()
        // 绑定进程级按 contact 租约表，自动任务低位槽登记 AUTOMATION 租约与高位预览手操隔离
        DriverClass.setInputLeaseManager(inputLease)
        DriverClass.setAutomationRunningChecker {
            !destroyed.get() && isTaskKeepAlive() && !automationStopRequested.get()
        }
        DriverClass.setInputAnomalyListener(::scheduleAsyncInputRecovery)
        // 正常退出走 ProcessExit 的 halt 不经这里，只兜直接 System.exit 的路径
        Runtime.getRuntime().addShutdownHook(
            Thread { runCatching(::cleanup) }.apply { name = "remote-shutdown-hook" }
        )
        startHeartbeatWatchdog()
        // 上一实例若曾由本应用断过 xmsf 的网且未及恢复（被杀、崩溃），按持久化归属标记清理，不覆写用户原断网策略
        Thread { runCatching(XmsfFirewall::ensureRestored) }.apply { name = "xmsf-boot-restore" }.start()
        RemoteBootTrace.mark("CTOR_DONE")
    }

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
                restoreXmsf = XmsfFirewall::restoreIfNeeded,
                stopPrimaryDisplay = PrimaryDisplayManager::stop,
                stopVirtualDisplay = VirtualDisplayManager::stop,
                shutdownPreview = ::shutdownPreview,
                destroyRunner = { if (runnerDelegate.isInitialized()) runner.destroy() },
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

    /**
     * 看门狗一轮跑完就回空闲，虚拟屏却不拆：目标应用还在屏上、点全屏也能操作时报「就绪」。
     * 直接问 isAppOnDisplay，不走 isAppOnVirtualDisplay——那个没屏时回 true、命中还拉起帧率监控；
     * 短任务在看门狗首拍前结束时还没有 targetPackage，兜底探一次屏上是否有任务
     */
    override fun watchdogState(): Int {
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return AppWatchdog.STATE_IDLE
        val state = AppWatchdog.state.value
        if (state != AppWatchdog.STATE_IDLE) return state
        val displayId = VirtualDisplayManager.getDisplayId()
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

    // ── 亮屏与解锁 ──

    override fun unlock(credential: String?): Int =
        WakeUnlockController.unlock(credential.orEmpty())

    override fun testUnlock(credential: String?): Int =
        WakeUnlockController.testUnlock(credential.orEmpty())

    override fun lockAndSleep(): Int = WakeUnlockController.lockAndSleep()

    override fun startGestureRecord(timeoutMs: Int) = GestureRecorder.start(timeoutMs)

    override fun pollGestureRecord(): String = GestureRecorder.poll()

    override fun cancelGestureRecord() = GestureRecorder.cancel()

    override fun unlockWithGesture(gestureJson: String?): Int =
        WakeUnlockController.unlockWithGesture(gestureJson.orEmpty())

    override fun testUnlockGesture(gestureJson: String?): Int =
        WakeUnlockController.testUnlockGesture(gestureJson.orEmpty())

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
        return XmsfFirewall.setNetworkingEnabled(packageName, enabled)
    }

    override fun stopTargetApp(): Boolean {
        val target = AppWatchdog.targetPackage ?: run {
            Ln.i("$TAG: stopTargetApp skipped, watchdog never acquired a target")
            return false
        }
        return ActivityUtils.forceStop(target, VirtualDisplayManager.getDisplayId()).also { stopped ->
            if (stopped) Ln.i("$TAG: force-stopped $target")
        }
    }

    override fun heartbeat(pid: Int) {
        appPid.set(pid)
    }

    override fun setup(piRoot: String?, logDir: String?, isDebug: Boolean): Boolean {
        // 每次入口原子清空/覆写缓存，杜绝跨 Binder 读到上一轮陈旧诊断（A-01）
        lastSetupDiagnosisJson = ""
        val piDebugDir = piRoot?.takeIf { it.isNotBlank() }?.let { File(it, AppFiles.DEBUG_DIR).absolutePath }
        val report = runCatching {
            PathDiagnosis.diagnoseSetup(
                piRoot = piRoot,
                logDir = logDir,
                piDebugDir = piDebugDir,
                side = "remote",
            )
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
        // agent child 的 cwd 与上游 MaaPiCli 对齐，取 PI 根
        runner.setProjectRoot(piRoot)
        // Android 12 起子进程会被 phantom process killer 收割，接 native 前先关掉
        // agent child 同样吃这条：它是特权进程 fork 出来的，不关就会被一起收走
        PermissionGrantHelper.disablePhantomProcessKiller()
        runCatching(StaleAgentReaper::reapOnce).onFailure { Ln.w("$TAG: reap stale agents failed: ${it.message}") }
        // 主日志目录不可写时回退到受控可写目录 /data/local/tmp/maafw-log/<pkg>，绝不跳过 applyGlobalOptions
        val resolvedLogDir = resolveAndApplyLogDir(
            requestedLogDir = logDir,
            requestedLogDirWritable = report.logDirWritable,
            fallbackLogDir = ShellDirs.LOG_FALLBACK_DIR,
            isDebug = isDebug,
            ensureWritable = { dir -> ensureWritableDir(dir.absolutePath) },
            applyGlobalOptions = runner::applyGlobalOptions,
            degradedReason = report.degradedReason,
        )
        this.logDir = resolvedLogDir.effectiveLogDir
        if (!report.piDebugDirWritable) {
            Ln.w("$TAG: PI debug dir not writable, agent file logs degraded")
        }
        pruneMaafwBackups()
        if (!resolvedLogDir.usedFallback) {
            this.logDir?.let { pruneLogcatCaptures(File(it).parentFile) }
        }
        Ln.i("$TAG: setup ok (logDirDegraded=${report.logDirDegraded}, logDirFallback=${resolvedLogDir.usedFallback})")
        return true
    }

    /** 外壳每轮开跑前都会先 setup，借这一下每轮收一次：跑一轮就能滚出上百 MB */
    private fun pruneMaafwBackups() {
        val shellLogDir = logDir?.let(::File)
        val piLogs = piRoot?.let { LogExportCollector.PiLogs(File(it), BuildConfig.MAFW_PI_LOG_INCLUDE.toList()) }
        Thread {
            runCatching { MaafwLogRetention.prune(shellLogDir, piLogs) }
                .onSuccess { if (it > 0) Ln.i("$TAG: pruned $it old maafw log backups") }
                .onFailure { Ln.w("$TAG: prune maafw log backups failed: ${it.message}") }
        }.apply { name = "maafw-log-prune"; isDaemon = true }.start()
    }

    /** 放在这里而非 logcat 进程：调试模式关掉后不再起 logcat 进程，旧文件也得有人收 */
    private fun pruneLogcatCaptures(root: File?) {
        root ?: return
        Thread {
            runCatching { LogcatRetention.prune(File(File(root, AppFiles.DEBUG_DIR), AppFiles.LOGCAT_DIR)) }
                .onSuccess { if (it > 0) Ln.i("$TAG: pruned $it old logcat captures") }
                .onFailure { Ln.w("$TAG: prune logcat captures failed: ${it.message}") }
        }.apply { name = "logcat-prune"; isDaemon = true }.start()
    }

    override fun getProcessExitRecords(packageName: String?, sinceMs: Long, maxNum: Int): String =
        ProcessExitQuery.query(packageName, sinceMs, maxNum).toWireJson()

    override fun getVirtualDisplayFlagTier(): Int = VirtualDisplayManager.getFlagTier()

    override fun dumpSystemLog(sinceMs: Long, untilMs: Long, pid: Int, processPrefix: String?): String =
        SystemLogDump.dump(sinceMs, untilMs, pid, processPrefix.orEmpty())

    override fun dumpThreads(): String = ThreadDump.capture()

    override fun setSaveOnError(enabled: Boolean): Boolean {
        runner.setSaveOnError(enabled)
        return true
    }

    private fun ensureWritableDir(path: String): Boolean {
        val dir = File(path)
        if (!dir.isDirectory && !dir.mkdirs()) {
            Ln.e("$TAG: mkdirs failed: $path")
            return false
        }
        return dir.canWrite()
    }

    // ── 显示 ──

    // 读模式与起停在同一把锁里：切模式与起屏交错时，会按旧模式起出一块没人撤的屏
    override fun setVirtualDisplayMode(mode: Int): Boolean = synchronized(DisplayLifecycle.lock) {
        when (mode) {
            DisplayMode.PRIMARY -> {
                virtualDisplayMode.set(mode)
                stopBackgroundDisplay()
                true
            }

            DisplayMode.BACKGROUND -> {
                PrimaryDisplayManager.stop()
                virtualDisplayMode.set(mode)
                syncBgrConsumerActive()
                true
            }

            else -> false
        }
    }

    override fun setVirtualDisplayResolution(width: Int, height: Int, dpi: Int) = synchronized(DisplayLifecycle.lock) {
        VirtualDisplayManager.setResolution(width, height, dpi)
        syncUserActivityKeepAlive()
    }

    override fun startVirtualDisplay(): Int = synchronized(DisplayLifecycle.lock) {
        when (virtualDisplayMode.get()) {
            DisplayMode.PRIMARY -> PrimaryDisplayManager.start()
            DisplayMode.BACKGROUND -> startBackgroundDisplay()
            else -> DefaultDisplayConfig.DISPLAY_NONE
        }
    }

    private fun startBackgroundDisplay(): Int {
        val reused = VirtualDisplayManager.getDisplayId()
        val recreateRequested = pendingVirtualDisplayRecreate.getAndSet(false)
        if (reused != DefaultDisplayConfig.DISPLAY_NONE && (recreateRequested || !PowerController.ensureDisplayAwake(reused))) {
            Ln.w("$TAG: display $reused requires recreate (flagged=$recreateRequested), recreating")
            stopBackgroundDisplay()
        }
        val cfg = VirtualDisplayManager.getConfig()
        var confirm = VirtualDisplayManager.ensureConfiguredDisplay(
            width = cfg.width,
            height = cfg.height,
            dpi = cfg.dpi,
            strictMatch = true,
        )
        if (!confirm.ok && confirm.failureCode == DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH) {
            Ln.w(
                "$TAG: strict VD geometry verification failed (${confirm.geometryMismatchReason ?: confirm.failureDetail}), " +
                    "retrying non-strict start so actual display size/rotation remain observable",
            )
            confirm = VirtualDisplayManager.ensureConfiguredDisplay(
                width = cfg.width,
                height = cfg.height,
                dpi = cfg.dpi,
                strictMatch = false,
            )
        }
        if (confirm.geometryMismatchReason != null) {
            Ln.w(
                "$TAG: VD started with geometry mismatch=${confirm.geometryMismatchReason} " +
                    "req=${confirm.requestedWidth}x${confirm.requestedHeight} " +
                    "actual=${confirm.actualWidth}x${confirm.actualHeight} rot=${confirm.rotation}",
            )
        }
        syncUserActivityKeepAlive()
        syncVirtualDisplayImePolicy()
        return confirm.displayId
    }

    private fun stopBackgroundDisplay() {
        pendingVirtualDisplayRecreate.set(false)
        staleFrameGuardActive.set(false)
        GameFpsMonitor.stop()
        StaleFrameGuard.stop()
        VirtualDisplayManager.stop()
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
        NativeBridgeLib.setBgrConsumerActive(true)
    }

    private fun onRunnerFinished() {
        automationStopRequested.set(false)
        DriverClass.abortPendingAutomationAttempts()
        stopDisplayWatchers()
        val keepPreviewFocus = synchronized(keepAliveLock) { previewSurfaceAttached }
        if (!keepPreviewFocus) {
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        }
        syncUserActivityKeepAlive()
        syncBgrConsumerActive()
        syncVirtualDisplayImePolicy()
    }

    private fun syncVirtualDisplayImePolicy(automationRunningOverride: Boolean? = null) {
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return
        VirtualDisplayManager.syncImePolicy(
            previewAttachedProvider = { synchronized(keepAliveLock) { previewSurfaceAttached } },
            previewPipOrHiddenProvider = { previewPipOrHidden },
            automationRunningProvider = { automationRunningOverride ?: isTaskKeepAlive() },
        )
    }

    private fun syncBgrConsumerActive() {
        val active = synchronized(keepAliveLock) {
            computeBgrConsumerActive(
                isTaskRunning = isTaskKeepAlive(),
                isStaleGuardActive = staleFrameGuardActive.get(),
                isPreviewAttached = previewKeepAlive,
                isBackgroundMode = virtualDisplayMode.get() == DisplayMode.BACKGROUND,
            )
        }
        NativeBridgeLib.setBgrConsumerActive(active)
    }

    private fun resolveActiveVirtualDisplayPackage(virtualDisplayId: Int): String? {
        val tracked = AppWatchdog.targetPackage?.trim()?.takeIf(String::isNotEmpty)
        if (tracked != null) return tracked
        val occupied = ActivityUtils.probeDisplay(virtualDisplayId) as? ActivityUtils.DisplayOccupancy.Occupied
        return occupied?.topPackage?.trim()?.takeIf(String::isNotEmpty)
    }

    private fun backgroundDisplayId(): Int? = VirtualDisplayManager.getDisplayId().takeIf {
        virtualDisplayMode.get() == DisplayMode.BACKGROUND && it > Display.DEFAULT_DISPLAY
    }

    private fun isTaskKeepAlive(): Boolean = runnerDelegate.isInitialized() && runner.isRunning()

    private fun syncUserActivityKeepAlive() = synchronized(keepAliveLock) {
        syncUserActivityKeepAliveLocked()
    }

    private fun syncUserActivityKeepAliveLocked(nowElapsedMs: Long = SystemClock.elapsedRealtime()) {
        val leaseActive = previewKeepAlive && compatManualKeepAliveLease.isActive(nowElapsedMs)
        val leaseExpiry = if (leaseActive) compatManualKeepAliveLease.expiresAtMs else PowerController.NO_EXPIRY
        val decision = PowerController.resolveKeepAliveDecision(
            displayId = backgroundDisplayId(),
            taskKeepAlive = isTaskKeepAlive(),
            previewKeepAlive = previewKeepAlive,
            manualControlActive = leaseActive,
            manualLeaseExpiresAtMs = leaseExpiry,
            detachGraceExpiresAtMs = ownGroupDetachGraceUntilMs,
            compatDetachGraceExpiresAtMs = compatDetachGraceUntilMs,
        )
        if (decision != null) {
            PowerController.startUserActivityKeepAlive(
                displayId = decision.displayId,
                mode = decision.mode,
                expiresAtElapsedMs = decision.expiresAtElapsedMs,
            )
        } else {
            PowerController.stopUserActivityKeepAlive()
        }
    }

    private fun noteManualTouchInteraction() {
        val now = SystemClock.elapsedRealtime()
        synchronized(keepAliveLock) {
            if (!previewKeepAlive) return
            if (compatManualKeepAliveLease.renewOnTouch(now)) {
                syncUserActivityKeepAliveLocked(now)
            }
        }
    }

    override fun stopVirtualDisplay() {
        stopDisplayWatchers()
        GameFpsMonitor.stop()
        synchronized(DisplayLifecycle.lock) {
            when (virtualDisplayMode.get()) {
                DisplayMode.PRIMARY -> {
                    PrimaryDisplayManager.stop()
                    NativeBridgeLib.setBgrConsumerActive(true)
                }
                DisplayMode.BACKGROUND -> stopBackgroundDisplay()
            }
        }
    }

    /** 没有虚拟屏时返回 true：调用方据此判断「是否需要拉回」，无屏可拉即无需处理 */
    override fun isAppOnVirtualDisplay(packageName: String): Boolean {
        val displayId = VirtualDisplayManager.getDisplayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return true
        return ActivityUtils.isAppOnDisplay(packageName, displayId).also { onDisplay ->
            if (onDisplay && virtualDisplayMode.get() == DisplayMode.BACKGROUND) {
                GameFpsMonitor.ensureStarted(packageName)
            }
        }
    }

    override fun moveAppToVirtualDisplay(packageName: String): Boolean {
        val displayId = VirtualDisplayManager.getDisplayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) {
            Ln.w("$TAG: moveAppToVirtualDisplay: no active virtual display")
            return false
        }
        return ActivityUtils.repinAppToDisplay(packageName, displayId)
    }

    override fun migrateAppToPrimaryDisplay(packageName: String?): Boolean = synchronized(DisplayLifecycle.lock) {
        executeMigrateAppToPrimaryDisplay(
            requestedPackage = packageName,
            watchdogTargetPackage = AppWatchdog.targetPackage,
            isAllowedPackage = ::isAllowedControlPackage,
            extractPackageName = ActivityUtils::packageNameOf,
            activeVirtualDisplayId = VirtualDisplayManager::getDisplayId,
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

    override fun setForceFullscreenOnVirtualDisplay(enabled: Boolean) {
        ActivityUtils.forceFullscreenOnVirtualDisplay = enabled
    }

    override fun setDisplayPower(on: Boolean) {
        PowerController.setDisplayPower(on)
    }

    override fun setDisplayPowerSync(on: Boolean): Boolean = PowerController.setDisplayPower(on)

    override fun getLastWakeTrace(sinceElapsedMs: Long): String = WakeUnlockController.lastTrace(sinceElapsedMs)

    override fun getVisiblePackages(displayId: Int): List<String>? = ActivityUtils.visiblePackages(displayId)

    /**
     * 改主屏分辨率会把整个系统的 UI 重排一遍，失败要报出去而不是吞掉——
     * 用户看到「已修改」却什么都没变，只会以为是自己屏幕不支持
     */
    override fun setForcedDisplaySize(width: Int, height: Int): Boolean {
        Ln.i("$TAG: setForcedDisplaySize(${width}x$height)")
        return runCatching { ScreenManager.setForcedDisplaySize(width, height) }
            .onFailure { Ln.e("$TAG: setForcedDisplaySize failed: ${it.message}") }
            .getOrDefault(false)
    }

    override fun clearForcedDisplaySize(): Boolean {
        Ln.i("$TAG: clearForcedDisplaySize")
        return runCatching { ScreenManager.clearForcedDisplaySize() }
            .onFailure { Ln.e("$TAG: clearForcedDisplaySize failed: ${it.message}") }
            .getOrDefault(false)
    }

    // ── 预览 ──

    override fun setMonitorSurface(surface: Surface?) {
        val attached = surface != null
        Ln.i("$TAG: setMonitorSurface($attached)")
        NativeBridgeLib.setPreviewSurface(surface)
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
            // 锁外同步 BGR 转码开关、IME 策略与纯预览 FPS 监控，避免持 keepAliveLock 做 Binder IPC
            syncBgrConsumerActive()
            syncVirtualDisplayImePolicy()
            syncPreviewFpsMonitor(
                previewAttached = true,
                isTaskRunning = isTaskKeepAlive(),
                activeBackgroundDisplayId = activeVdId,
                resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
                ensureFpsStarted = GameFpsMonitor::ensureStarted,
                stopFps = GameFpsMonitor::stop,
            )
            return
        }

        // 预览 detach 时先立刻释放滞留触控；非自动任务期即刻归还主屏 Display #0 焦点消除 3 秒失焦窗，
        // 仅对保活与 FPS 施加短时防抖，消除全屏/小窗 SurfaceView 重建抖动
        releaseStrandedPreviewTouches()
        if (!isTaskKeepAlive()) {
            VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        }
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
                        PREVIEW_DETACH_DEBOUNCE_MS,
                        TimeUnit.MILLISECONDS,
                    )
                }.getOrNull()
                pendingDetachFuture = future
                scheduled = future != null
            }
            nextSeq
        }
        syncVirtualDisplayImePolicy()
        if (!scheduled) {
            commitDebouncedPreviewDetach(detachToken)
        }
    }

    private fun commitDebouncedPreviewDetach(expectedSeq: Long) {
        val vdId = backgroundDisplayId()
        val hasLiveGame = vdId != null &&
            !isTaskKeepAlive() &&
            resolveActiveVirtualDisplayPackage(vdId) != null
        val groupId = if (hasLiveGame && vdId != null) {
            PowerController.queryDisplayGroupId(vdId)
        } else {
            -1
        }
        val graceDurationMs = if (hasLiveGame && !destroyed.get()) {
            VirtualDisplayManager.resolveDetachGraceDurationMs(groupId)
        } else {
            0L
        }
        val committed = synchronized(keepAliveLock) {
            if (previewDetachSeq != expectedSeq || previewSurfaceAttached) {
                return@synchronized false
            }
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
        // 确认离开预览后立即归还物理主屏 Display #0 焦点，绝不造成主屏失焦死锁
        VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        syncBgrConsumerActive()
        syncPreviewFpsMonitor(
            previewAttached = false,
            isTaskRunning = isTaskKeepAlive(),
            activeBackgroundDisplayId = backgroundDisplayId(),
            resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
            ensureFpsStarted = GameFpsMonitor::ensureStarted,
            stopFps = GameFpsMonitor::stop,
        )
    }

    override fun setTouchCallback(callback: ITouchEventCallback?) {
        InputControlUtils.setTouchCallback(callback)
    }

    override fun setPreviewSmoothnessMode(mode: Int) {
        NativeBridgeLib.setPreviewSmoothnessMode(mode)
    }

    override fun setPreviewDisplayRefreshRateHz(refreshHz: Float) {
        NativeBridgeLib.setPreviewDisplayRefreshRateHz(refreshHz)
    }

    override fun notifyPreviewTouchActive(active: Boolean) {
        NativeBridgeLib.notifyPreviewTouchActive(active)
    }

    @Volatile private var previewThermalThrottle = false
    @Volatile private var previewThermalCritical = false
    @Volatile private var previewPipOrHidden = false
    @Volatile private var previewAppStaleBlocked = false

    private fun pushPreviewGuardStateToNative() {
        NativeBridgeLib.setPreviewGuardState(
            previewThermalThrottle,
            previewThermalCritical,
            previewPipOrHidden,
            previewAppStaleBlocked || staleFrameGuardActive.get(),
        )
    }

    override fun setPreviewGuardState(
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
        syncVirtualDisplayImePolicy()
    }

    override fun setPreviewTelemetryDebugEnabled(enabled: Boolean) {
        NativeBridgeLib.setPreviewTelemetryDebugEnabled(enabled)
    }

    override fun exportPreviewTelemetrySummaryJson(): String =
        NativeBridgeLib.exportPreviewTelemetrySummaryJson()

    override fun resetPreviewTelemetry() {
        NativeBridgeLib.resetPreviewTelemetry()
    }

    override fun getPreviewStatusJson(): String =
        NativeBridgeLib.getPreviewStatusJson()

    override fun setTextInputSink(sink: ITextInputSink?) {
        TextInputDispatcher.sink = sink
    }

    // ── 预览上的手动操作；主屏模式下不接管输入，受 InputLease 隔离保护 ──

    override fun touchDown(x: Int, y: Int, contact: Int) =
        withVirtualDisplay { displayId ->
            if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
            val displayGeneration = VirtualDisplayManager.getDisplayGeneration()
            val (maxW, maxH) = resolveTouchClampBounds()
            if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) {
                previewShellTracker.invalidateAll()
            }
            val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
            val startedDuringAutomation = isTaskKeepAlive()
            executePreviewTouchDown(
                leaseManager = inputLease,
                contact = contact,
                onRejected = { owner ->
                    Ln.w(
                        "$TAG: preview touchDown rejected by InputLease contact=$contact owner=$owner" +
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
                                "$TAG: preview touchDown switched to shell fallback" +
                                    " contact=$contact display=$did reason=${diag.lastRejectionReason}" +
                                    " secEx=$secEx previewDrops=$previewDrops stickyEligible=$secEx",
                            )
                        },
                        isSecurityException = InputControlUtils::wasLastDirectFailureSecurityException,
                        displayGeneration = displayGeneration,
                        startedDuringAutomation = startedDuringAutomation,
                    )
                    if (accepted) {
                        previewCoordGuard.onDownAccepted(contact, displayGeneration)
                    }
                    accepted
                },
            )
        }

    override fun touchMove(x: Int, y: Int, contact: Int) =
        withVirtualDisplay { displayId ->
            if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
            val displayGeneration = VirtualDisplayManager.getDisplayGeneration()
            val (maxW, maxH) = resolveTouchClampBounds()
            if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) {
                previewShellTracker.invalidateAll()
            }
            if (!previewCoordGuard.isContactGenerationValid(contact, displayGeneration)) {
                Ln.w(
                    "$TAG: discarded stale preview touchMove contact=$contact display=$displayId gen=$displayGeneration",
                )
                return@withVirtualDisplay
            }
            val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
            executePreviewTouchMove(
                leaseManager = inputLease,
                contact = contact,
                onMove = {
                    noteManualTouchInteraction()
                    if (!previewShellTracker.onMove(contact, clampedX, clampedY)) {
                        InputControlUtils.move(clampedX, clampedY, contact, displayId)
                    }
                },
            )
        }

    override fun touchUp(x: Int, y: Int, contact: Int) =
        withVirtualDisplay { displayId ->
            if (contact !in 0..MAX_TOUCH_CONTACT) return@withVirtualDisplay
            val displayGeneration = VirtualDisplayManager.getDisplayGeneration()
            val (maxW, maxH) = resolveTouchClampBounds()
            if (previewCoordGuard.resync(maxW, maxH, displayGeneration)) {
                previewShellTracker.invalidateAll()
            }
            val sameGeneration = previewCoordGuard.onUp(contact, displayGeneration)
            val (clampedX, clampedY) = previewCoordGuard.clamp(x, y)
            executePreviewTouchUp(
                leaseManager = inputLease,
                contact = contact,
                onUp = {
                    if (!sameGeneration) {
                        // 代次已切换：仅释放租约与丢弃旧手势，绝不向新虚拟屏补发旧坐标 UP
                        previewShellTracker.onUp(contact, clampedX, clampedY, SystemClock.uptimeMillis())
                        Ln.w(
                            "$TAG: discarded stale preview touchUp contact=$contact display=$displayId gen=$displayGeneration",
                        )
                        return@executePreviewTouchUp
                    }
                    noteManualTouchInteraction()
                    val shellGesture = previewShellTracker.onUp(contact, clampedX, clampedY, SystemClock.uptimeMillis())
                    if (shellGesture != null) {
                        dispatchPreviewShellGestureAsync(shellGesture, maxW, maxH)
                    } else {
                        InputControlUtils.up(clampedX, clampedY, contact, displayId)
                    }
                },
            )
        }

    private fun resolveTouchClampBounds(): Pair<Int, Int> {
        val confirm = VirtualDisplayManager.getLastConfirmation()
        val cfg = VirtualDisplayManager.getConfig()
        val maxW = confirm?.actualWidth?.takeIf { it > 0 } ?: cfg.width
        val maxH = confirm?.actualHeight?.takeIf { it > 0 } ?: cfg.height
        return maxW to maxH
    }

    private fun dispatchPreviewShellGestureAsync(
        gesture: CompletedPreviewShellGesture,
        maxW: Int,
        maxH: Int,
    ) {
        if (destroyed.get()) return
        runCatching {
            previewShellExecutor.execute {
                if (!previewShellTracker.isGestureValidForDispatch(
                        gesture = gesture,
                        destroyed = destroyed.get(),
                        isBackgroundMode = virtualDisplayMode.get() == DisplayMode.BACKGROUND,
                        activeDisplayId = activeVirtualDisplayId(),
                        activeDisplayGeneration = VirtualDisplayManager.getDisplayGeneration(),
                        isAutomationRunning = isTaskKeepAlive(),
                        activeAutomationContacts = inputLease.activeContactCount(InputLeaseOwner.AUTOMATION),
                    )
                ) {
                    Ln.i(
                        "$TAG: discarded stale preview shell gesture" +
                            " display=${gesture.displayId} gen=${gesture.displayGeneration}" +
                            " token=${gesture.previewToken}",
                    )
                    return@execute
                }
                val delivered = ShellTouchFallback.dispatchGesture(
                    gesture.displayId,
                    gesture.startX,
                    gesture.startY,
                    gesture.endX,
                    gesture.endY,
                    gesture.durationMs,
                    maxW,
                    maxH,
                    gesture.allowSticky,
                )
                if (delivered) {
                    val cx = ShellTouchFallback.clampCoord(gesture.endX, maxW)
                    val cy = ShellTouchFallback.clampCoord(gesture.endY, maxH)
                    InputControlUtils.notifyDeliveredTouch(cx, cy, MotionEvent.ACTION_DOWN, 0)
                    InputControlUtils.notifyDeliveredTouch(cx, cy, MotionEvent.ACTION_UP, 0)
                }
            }
        }.onFailure { err ->
            Ln.w("$TAG: schedule preview shell gesture failed: ${err.message}")
        }
    }

    private fun releaseStrandedPreviewTouches() {
        previewShellTracker.clear()
        previewCoordGuard.clear()
        val displayId = activeVirtualDisplayId()
        executeReleaseStrandedPreviewTouches(
            leaseManager = inputLease,
            onUp = { contact ->
                if (displayId > 0) {
                    runCatching { InputControlUtils.up(0, 0, contact, displayId) }
                }
            },
        )
    }

    private inline fun withVirtualDisplay(action: (Int) -> Unit) {
        if (virtualDisplayMode.get() == DisplayMode.PRIMARY) return
        val displayId = VirtualDisplayManager.getDisplayId()
        if (displayId > 0 && VirtualDisplayManager.getDisplayGeneration() > 0L) action(displayId)
    }

    // ── 执行 ──

    override fun setRunnerCallback(callback: IMaaRunnerCallback?) {
        runner.setCallback(callback)
    }

    override fun startRun(runPlanJson: String?): Boolean {
        if (runPlanJson.isNullOrBlank()) return false
        val expectedDisplayGen = VirtualDisplayManager.getDisplayGeneration()
        return executeStartRun(
            displayMode = virtualDisplayMode.get(),
            setBgrConsumerActive = NativeBridgeLib::setBgrConsumerActive,
            ensureDisplayAwake = {
                backgroundDisplayId()?.let { vdId ->
                    if (!PowerController.ensureDisplayAwake(vdId)) {
                        Ln.w("$TAG: startRun found sleeping VD $vdId that could not be woken in-place")
                    }
                }
            },
            onBeforeRunnerStartBackground = {
                syncVirtualDisplayImePolicy(automationRunningOverride = true)
            },
            onRunStartedBackground = {
                syncVirtualDisplayImePolicy(automationRunningOverride = true)
                backgroundDisplayId()?.let { vdId ->
                    VirtualDisplayManager.applyFocusBoostIfEnabled(vdId)
                }
            },
            blankIfVacant = StaleFrameGuard::blankIfVacant,
            startRunner = {
                automationStopRequested.set(false)
                // 起跑前作废排队中的预览 shell 手势（T04），并吊销释放残留预览/工具触控租约
                previewShellTracker.invalidateAll()
                if (inputLease.hasActiveNonAutomationLeases()) {
                    runCatching { cancelTouches() }
                }
                runner.start(runPlanJson)
            },
            startWatchdog = {
                AppWatchdog.startWatching(runner::isRunning)
                backgroundDisplayId()?.let { vdId ->
                    DisplayPinEnforcer.start(
                        displayId = vdId,
                        isRunActive = runner::isRunning,
                        targetPackageProvider = { AppWatchdog.targetPackage },
                    )
                }
            },
            startStaleFrameGuard = {
                lastControlledRecoveryOutcome.set(null)
                staleFrameGuardActive.set(true)
                pushPreviewGuardStateToNative()
                StaleFrameGuard.start(
                    isRunActive = runner::isRunning,
                    expectedDisplayGeneration = { expectedDisplayGen },
                    targetPackageProvider = { AppWatchdog.targetPackage },
                    isColdStartActive = { runner.isColdStartTaskActive() },
                    onVerdict = ::handleStaleFrameVerdict,
                    onSilentTouchUnresponsive = ::scheduleAsyncInputRecovery,
                )
            },
            syncKeepAlive = ::syncUserActivityKeepAlive,
            syncBgrConsumerOnReject = {
                syncBgrConsumerActive()
                syncVirtualDisplayImePolicy()
            },
        )
    }

    private fun handleStaleFrameVerdict(verdict: FrameHealthVerdict) {
        val outcome = executeStaleFrameVerdict(
            verdict = verdict,
            releaseAutomationTouches = {
                runCatching { releaseAutomationTouches(runId = null, displayId = activeVirtualDisplayId()) }
            },
            recoveryInProgress = staleRecoveryInProgress,
            isDestroyed = { destroyed.get() },
            isBackgroundMode = { virtualDisplayMode.get() == DisplayMode.BACKGROUND },
            isRunnerRunning = { runner.isRunning() },
            activeVirtualDisplayId = ::activeVirtualDisplayId,
            currentDisplayGeneration = VirtualDisplayManager::getDisplayGeneration,
            resolveTargetPackage = ::resolveActiveVirtualDisplayPackage,
            isTargetOnDisplay = { pkg, vdId ->
                ActivityUtils.verifyTargetWindow(pkg, vdId, includeDumpsysFallback = true).matched ||
                    ActivityUtils.isAppOnDisplay(pkg, vdId)
            },
            ensureDisplayAwake = PowerController::ensureDisplayAwake,
            refreshDisplayReadback = { VirtualDisplayManager.refreshReadback(strictMatch = false)?.ok == true },
            repinAppToDisplay = ActivityUtils::repinAppToDisplay,
            recoverInputInPlace = { vdId ->
                vdInputRecoverer.recoverVirtualDisplayInputInPlace(
                    displayId = vdId,
                    reason = "stale_frame_controlled_recover",
                    runProbeIfNeeded = true,
                )
            },
            markVirtualDisplayNeedsRecreate = { pendingVirtualDisplayRecreate.set(true) },
            reapplyFocusBoost = { vdId -> VirtualDisplayManager.applyFocusBoostIfEnabled(vdId) },
            syncKeepAlive = ::syncUserActivityKeepAlive,
            onStopForFailure = { errorCode, reason ->
                automationStopRequested.set(true)
                DriverClass.abortPendingAutomationAttempts()
                runner.stopForFailure(errorCode = errorCode, reason = reason)
            },
        )
        if (outcome != null) {
            lastControlledRecoveryOutcome.set(outcome)
        }
    }

    override fun stopRun(): Boolean = executeStopRun(
        onBeforeRunnerStop = {
            automationStopRequested.set(true)
            DriverClass.abortPendingAutomationAttempts()
            previewShellTracker.invalidateAll()
        },
        stopRunner = { runner.stop() },
        stopWatchers = ::stopDisplayWatchers,
    )

    override fun stopRunWithFailure(errorCode: String?, reason: String?): Boolean = executeStopRun(
        onBeforeRunnerStop = {
            automationStopRequested.set(true)
            DriverClass.abortPendingAutomationAttempts()
            previewShellTracker.invalidateAll()
        },
        stopRunner = {
            runner.stopForFailure(
                errorCode = errorCode?.takeIf(String::isNotBlank)
                    ?: com.aliothmoon.maafw.runner.RunErrorCode.FRAMEWORK_TASK_FAILED,
                reason = reason.orEmpty(),
            )
        },
        stopWatchers = ::stopDisplayWatchers,
    )

    private fun stopDisplayWatchers() {
        staleFrameGuardActive.set(false)
        pushPreviewGuardStateToNative()
        DisplayPinEnforcer.stop()
        AppWatchdog.stopWatching()
        StaleFrameGuard.stop()
    }

    override fun isRunning(): Boolean = runner.isRunning()

    override fun saveCachedImage(path: String?): Boolean =
        !path.isNullOrBlank() && runner.saveCachedImage(path)

    override fun saveDisplayFrame(path: String?): Boolean {
        if (path.isNullOrBlank()) return false
        var bitmap: Bitmap? = null
        return try {
            bitmap = NativeBridgeLib.getFrameBufferBitmap() ?: return false
            val file = File(path)
            file.parentFile?.mkdirs()
            file.outputStream().use { bitmap.compress(Bitmap.CompressFormat.PNG, 100, it) }
        } catch (e: Throwable) {
            Ln.w("$TAG: saveDisplayFrame failed: ${e.message}")
            false
        } finally {
            bitmap?.recycle()
        }
    }

    override fun captureFrameJpeg(quality: Int): ByteArray? {
        var frame: Bitmap? = null
        var scaled: Bitmap? = null
        return try {
            frame = NativeBridgeLib.getFrameBufferBitmap() ?: return null
            // 前台模式是原生分辨率，缩到长边 1280 免得撑爆 binder 缓冲
            val scale = JPEG_MAX_EDGE.toFloat() / maxOf(frame.width, frame.height)
            scaled = if (scale < 1f) {
                Bitmap.createScaledBitmap(frame, (frame.width * scale).toInt(), (frame.height * scale).toInt(), true)
            } else {
                frame
            }
            ByteArrayOutputStream().use { out ->
                if (scaled.compress(Bitmap.CompressFormat.JPEG, quality.coerceIn(1, 100), out)) out.toByteArray() else null
            }
        } catch (e: Throwable) {
            Ln.w("$TAG: captureFrameJpeg failed: ${e.message}")
            null
        } finally {
            if (scaled !== frame) scaled?.recycle()
            frame?.recycle()
        }
    }

    override fun getGameFps(): Float = GameFpsMonitor.currentFps()

    // ── MCP 虚拟屏与受限调试控制（transaction 94..104） ──

    /** 仅当后台模式且 displayId > 0 时返回有效屏号，绝不回落 Display #0 */
    private fun activeVirtualDisplayId(): Int {
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return DefaultDisplayConfig.DISPLAY_NONE
        val id = VirtualDisplayManager.getDisplayId()
        return if (id > 0) id else DefaultDisplayConfig.DISPLAY_NONE
    }

    private fun isAllowedControlPackage(packageName: String?): Boolean =
        isAllowedControlPackageName(
            packageName = packageName,
            watchdogTargetPackage = AppWatchdog.targetPackage,
            selfPackage = BuildConfig.APPLICATION_ID,
        )

    /** 校验截帧落盘路径 canonical 严格位于 App 外部私有目录 `mcp_captures/` 下，防止目录穿越 */
    @Suppress("DEPRECATION")
    private fun resolveAllowedCaptureFile(path: String?): File? {
        if (path.isNullOrBlank() || '\u0000' in path) return null
        val allowedRoots = buildList {
            piRoot?.let { File(it).parentFile?.let { root -> add(File(root, MCP_CAPTURES_DIR)) } }
            logDir?.let { File(it).parentFile?.let { root -> add(File(root, MCP_CAPTURES_DIR)) } }
            runCatching {
                File(
                    Environment.getExternalStorageDirectory(),
                    "Android/data/${BuildConfig.APPLICATION_ID}/files/$MCP_CAPTURES_DIR",
                )
            }.getOrNull()?.let(::add)
        }
        if (allowedRoots.isEmpty()) return null
        return runCatching {
            val target = File(path).canonicalFile
            if (target.isDirectory) return null
            val ok = allowedRoots.any { base ->
                val baseCanon = base.canonicalFile
                val prefix = baseCanon.path.trimEnd(File.separatorChar) + File.separatorChar
                target.path.startsWith(prefix)
            }
            if (ok) target else null
        }.getOrNull()
    }

    private fun writeDisplayFrame(target: File, format: Bitmap.CompressFormat, quality: Int): Boolean {
        var bitmap: Bitmap? = null
        return try {
            bitmap = NativeBridgeLib.getFrameBufferBitmap() ?: return false
            val parent = target.parentFile ?: return false
            if (!parent.isDirectory && !parent.mkdirs()) return false
            val tmp = File(parent, "${target.name}.tmp")
            val encoded = tmp.outputStream().use { bitmap.compress(format, quality, it) }
            if (!encoded) {
                tmp.delete()
                return false
            }
            if (!tmp.renameTo(target)) {
                val copied = target.outputStream().use { out ->
                    tmp.inputStream().use { it.copyTo(out) }
                    true
                }
                tmp.delete()
                copied
            } else {
                true
            }
        } catch (e: Throwable) {
            Ln.w("$TAG: writeDisplayFrame failed: ${e.message}")
            false
        } finally {
            bitmap?.recycle()
        }
    }

    private fun clampCoord(x: Int, y: Int): Pair<Int, Int> {
        val cfg = VirtualDisplayManager.getConfig()
        val maxX = (cfg.width - 1).coerceAtLeast(0)
        val maxY = (cfg.height - 1).coerceAtLeast(0)
        return x.coerceIn(0, maxX) to y.coerceIn(0, maxY)
    }

    override fun getVirtualDisplayId(): Int = activeVirtualDisplayId()

    override fun getVirtualDisplayInfo(): String {
        val id = activeVirtualDisplayId()
        val cfg = VirtualDisplayManager.getConfig()
        val tier = if (id > 0) VirtualDisplayManager.getFlagTier() else DefaultDisplayConfig.DISPLAY_NONE
        val mode = virtualDisplayMode.get()
        val gen = VirtualDisplayManager.getDisplayGeneration()
        val confirm = VirtualDisplayManager.getLastConfirmation()
        val runtimeDiag = VirtualDisplayManager.getLastRuntimeDiagnostics()
        val fpsSnapshot = GameFpsMonitor.currentSnapshot()
        val metrics = StaleFrameGuard.readNativeHealthMetrics()
        val snapshot = VirtualDisplayManager.buildDiagnosticsSnapshot(
            executionId = null,
            targetPackage = AppWatchdog.targetPackage,
            mode = if (mode == DisplayMode.PRIMARY) "foreground" else "background",
            previewTouchRejectedByLeaseCount = inputLease.previewTouchRejectedByLeaseCount(),
            previewTouchLastRejectionReason = inputLease.previewTouchLastRejectionReason(),
        )
        return buildJsonObject {
            put("displayId", id)
            put("width", cfg.width)
            put("height", cfg.height)
            put("dpi", cfg.dpi)
            put("flagTier", tier)
            if (id > 0 && confirm?.displayId == id) {
                confirm.effectiveFlagsDesc.let { put("effectiveFlags", it) }
            }
            put("mode", mode)
            put("displayGeneration", gen)
            put("actualWidth", confirm?.actualWidth ?: 0)
            put("actualHeight", confirm?.actualHeight ?: 0)
            put("actualDpi", confirm?.actualDpi ?: 0)
            put("rotation", confirm?.rotation ?: 0)
            put("geometryMatched", confirm?.configMatched ?: false)
            confirm?.geometryMismatchReason?.let { put("geometryMismatchReason", it) }
            put("readyForBusinessInput", snapshot.readyForBusinessInput)
            confirm?.failureCode?.let { put("failureReason", it) }
            confirm?.imePolicyWarning?.let { put("imePolicyWarning", it) }
            put("producedFrameSeq", metrics.producedFrameSeq)
            put("frameAgeMs", metrics.frameAgeMs ?: -1L)
            runtimeDiag?.let { diag ->
                put("creationPath", diag.creationPath)
                put("requestedRefreshRate", diag.requestedRefreshRate.toDouble())
                put("displayGroupId", diag.displayGroupId)
                put("renderFrameRate", diag.renderFrameRate.toDouble())
                diag.fallbackReason?.let { put("creationFallbackReason", it) }
            }
            put("fpsSource", snapshot.fpsSource ?: fpsSnapshot.sourceKind.wire)
            put("fpsSourceDetail", fpsSnapshot.sourceDetail)
            fpsSnapshot.fallbackReason?.let { put("fpsFallbackReason", it) }
            put("keepAliveMode", PowerController.activeKeepAliveMode())
            snapshot.displayAwakeState?.let { put("displayAwakeState", it) }
            snapshot.touchBackend?.let { put("touchBackend", it) }
            snapshot.touchInjectDropCount?.let { put("touchInjectDropCount", it) }
            snapshot.touchSecurityExceptionCount?.let { put("touchSecurityExceptionCount", it) }
            snapshot.touchLastRejectionReason?.let { put("touchLastRejectionReason", it) }
            snapshot.touchShellFallbackCount?.let { put("touchShellFallbackCount", it) }
            snapshot.touchShellFallbackSuccessCount?.let { put("touchShellFallbackSuccessCount", it) }
            snapshot.previewTouchRejectedByLeaseCount?.let { put("previewTouchRejectedByLeaseCount", it) }
            snapshot.previewTouchLastRejectionReason?.let { put("previewTouchLastRejectionReason", it) }
            snapshot.remoteUid?.let { put("remoteUid", it) }
            snapshot.remoteRole?.let { put("remoteRole", it) }
            put("focusBoostEnabled", VirtualDisplayManager.isFocusBoostEnabled())
            put("focusBoostState", VirtualDisplayManager.getFocusBoostState())
        }.toString()
    }

    override fun launchAppOnVirtualDisplay(packageName: String?, forceStop: Boolean): Boolean {
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || !isAllowedControlPackage(packageName)) return false
        return ActivityUtils.startApp(packageName!!.trim(), displayId, forceStop = forceStop)
    }

    override fun stopPackage(packageName: String?): Boolean {
        if (!isAllowedControlPackage(packageName)) {
            Ln.w("$TAG: stopPackage rejected disallowed package")
            return false
        }
        val pkg = ActivityUtils.packageNameOf(packageName!!.trim())
        return ActivityUtils.forceStop(pkg, activeVirtualDisplayId())
    }

    override fun tapVirtualDisplay(x: Int, y: Int, durationMs: Int, contact: Int): Boolean {
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: tapVirtualDisplay rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val (cx, cy) = clampCoord(x, y)
        val (maxW, maxH) = resolveTouchClampBounds()
        val holdMs = durationMs.coerceIn(1, MAX_TOUCH_DURATION_MS).toLong()
        return try {
            if (contact == 0 &&
                ShellTouchFallback.isStickyForDisplay(displayId) &&
                InputControlUtils.isDisplayPresentForFallback(displayId)
            ) {
                return if (inputLease.isActive(lease)) {
                    ShellTouchFallback.dispatchTap(displayId, cx, cy, holdMs, maxW, maxH, true)
                } else {
                    false
                }
            }
            val downResult = InputControlUtils.down(cx, cy, contact, displayId)
            if (downResult != InputControlUtils.TouchResult.DELIVERED) {
                val allowSticky = InputControlUtils.wasLastDirectFailureSecurityException()
                // injectInputEvent 被 InputDispatcher 丢弃或触发 SecurityException("INJECT_EVENTS") 时，
                // 仅在虚拟屏存活且租约仍有效时降级为无 shell 拼接的 `input -d <displayId>` 兜底；
                // 仅 SecurityException 允许锁定粘性，普通 DROPPED 只做单次非粘性兜底，绝不污染预览手操。
                return if (
                    downResult == InputControlUtils.TouchResult.DROPPED &&
                    contact == 0 &&
                    inputLease.isActive(lease)
                ) {
                    ShellTouchFallback.dispatchTap(displayId, cx, cy, holdMs, maxW, maxH, allowSticky)
                } else {
                    false
                }
            }
            try {
                Thread.sleep(holdMs)
                inputLease.isActive(lease)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                false
            } finally {
                if (inputLease.isActive(lease)) {
                    InputControlUtils.up(cx, cy, contact, displayId)
                }
            }
        } finally {
            inputLease.release(lease)
        }
    }

    override fun cancelTouches(): Boolean {
        previewShellTracker.clear()
        DriverClass.abortPendingAutomationAttempts()
        inputLease.releaseAll()
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0) return false
        InputControlUtils.cancel(displayId)
        return true
    }

    /**
     * 仅供 `MaaRunner.onReleaseTouches` 与自动任务故障收尾调用的内部自动化触控清理：
     * - 副屏（`displayId > 0`）：仅释放/抬起 `AUTOMATION` 租约持有的触点槽，活跃 `PREVIEW` 租约与手操轨迹不受破坏；
     *   仅在无非自动化活跃租约且槽位仍有残留时执行全量 `cancelWithResult(displayId)`；
     * - 主屏（`displayId == 0`，MIC-01）：清理进程共享 `InputControlUtils` 中本次自动化的触点槽，避免跳过导致触点悬挂；
     * - 对外公开/MCP 暴露的 [cancelTouches] 保持 `displayId > 0` 安全边界绝不放宽。
     */
    internal fun releaseAutomationTouches(runId: String?, displayId: Int): Boolean =
        executeReleaseAutomationTouches(
            runId = runId,
            displayId = displayId,
            leaseManager = inputLease,
            abortPendingAutomationAttempts = DriverClass::abortPendingAutomationAttempts,
            hasActiveContacts = InputControlUtils::hasActiveContacts,
            releaseContact = { contact, targetDisplayId ->
                InputControlUtils.releaseContact(contact, targetDisplayId)
            },
            cancelDisplay = { targetDisplayId ->
                InputControlUtils.cancelWithResult(targetDisplayId)
            },
        )

    override fun inputTextOnVirtualDisplay(text: String?): Boolean {
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || text == null) return false
        val lease = inputLease.tryAcquireTool(emptySet()) ?: run {
            Ln.w("$TAG: inputTextOnVirtualDisplay rejected while automation is running")
            return false
        }
        // 严禁记录文本明文（可能含礼包码或敏感输入）
        return try {
            val target = AppWatchdog.targetPackage?.takeIf(String::isNotBlank) ?: DEFAULT_CONTROL_PACKAGE
            TextInputDispatcher.input(text, displayId, target)
        } finally {
            inputLease.release(lease)
        }
    }

    override fun saveDisplayFrameJpeg(path: String?, quality: Int): Boolean {
        val target = resolveAllowedCaptureFile(path) ?: return false
        return writeDisplayFrame(target, Bitmap.CompressFormat.JPEG, quality.coerceIn(1, 100))
    }

    override fun swipeVirtualDisplay(
        x1: Int,
        y1: Int,
        x2: Int,
        y2: Int,
        durationMs: Int,
        steps: Int,
        contact: Int,
    ): Boolean {
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: swipeVirtualDisplay rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val (sx, sy) = clampCoord(x1, y1)
        val (ex, ey) = clampCoord(x2, y2)
        val (maxW, maxH) = resolveTouchClampBounds()
        val safeSteps = steps.coerceIn(1, MAX_GESTURE_STEPS)
        val totalMs = durationMs.coerceIn(1, MAX_TOUCH_DURATION_MS).toLong()
        return try {
            if (contact == 0 &&
                ShellTouchFallback.isStickyForDisplay(displayId) &&
                InputControlUtils.isDisplayPresentForFallback(displayId)
            ) {
                return if (inputLease.isActive(lease)) {
                    ShellTouchFallback.dispatchSwipe(displayId, sx, sy, ex, ey, totalMs, maxW, maxH, true)
                } else {
                    false
                }
            }
            val downResult = InputControlUtils.down(sx, sy, contact, displayId)
            if (downResult != InputControlUtils.TouchResult.DELIVERED) {
                val allowSticky = InputControlUtils.wasLastDirectFailureSecurityException()
                return if (
                    downResult == InputControlUtils.TouchResult.DROPPED &&
                    contact == 0 &&
                    inputLease.isActive(lease)
                ) {
                    ShellTouchFallback.dispatchSwipe(displayId, sx, sy, ex, ey, totalMs, maxW, maxH, allowSticky)
                } else {
                    false
                }
            }
            var lastX = sx
            var lastY = sy
            try {
                val stepDelay = (totalMs / safeSteps).coerceAtLeast(1L)
                for (i in 1..safeSteps) {
                    val t = i.toDouble() / safeSteps
                    lastX = (sx + (ex - sx) * t).roundToInt()
                    lastY = (sy + (ey - sy) * t).roundToInt()
                    Thread.sleep(stepDelay)
                    if (!inputLease.isActive(lease)) return false
                    if (!InputControlUtils.move(lastX, lastY, contact, displayId)) {
                        return false
                    }
                }
                inputLease.isActive(lease)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                false
            } finally {
                if (inputLease.isActive(lease)) {
                    InputControlUtils.up(lastX, lastY, contact, displayId)
                }
            }
        } finally {
            inputLease.release(lease)
        }
    }

    override fun holdAndSaveDisplayFrame(
        x: Int,
        y: Int,
        moveToX: Int,
        moveToY: Int,
        holdMs: Int,
        framePath: String?,
        releaseAfter: Boolean,
        contact: Int,
    ): Boolean = holdAndSaveDisplayFrameInternal(
        x = x,
        y = y,
        moveToX = moveToX,
        moveToY = moveToY,
        holdBeforeDragMs = DEFAULT_HOLD_BEFORE_DRAG_MS,
        holdMs = holdMs,
        framePath = framePath,
        releaseAfter = releaseAfter,
        contact = contact,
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
    ): Boolean = holdAndSaveDisplayFrameInternal(
        x = x,
        y = y,
        moveToX = moveToX,
        moveToY = moveToY,
        holdBeforeDragMs = holdBeforeDragMs,
        holdMs = holdMs,
        framePath = framePath,
        releaseAfter = releaseAfter,
        contact = contact,
    )

    private fun holdAndSaveDisplayFrameInternal(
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
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val target = resolveAllowedCaptureFile(framePath) ?: return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: holdAndSaveDisplayFrame rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val ext = target.extension.lowercase()
        var keepHeldOnExit = false
        return try {
            val ok = executeHoldAndSaveDisplayFrame(
                startX = x,
                startY = y,
                moveToX = moveToX,
                moveToY = moveToY,
                holdBeforeDragMs = holdBeforeDragMs,
                holdMs = holdMs,
                releaseAfter = releaseAfter,
                clampCoord = ::clampCoord,
                touchDown = { sx, sy ->
                    inputLease.isActive(lease) &&
                        InputControlUtils.down(sx, sy, contact, displayId) == InputControlUtils.TouchResult.DELIVERED
                },
                touchMove = { mx, my ->
                    inputLease.isActive(lease) && InputControlUtils.move(mx, my, contact, displayId)
                },
                touchUp = { ux, uy ->
                    if (inputLease.isActive(lease)) {
                        InputControlUtils.up(ux, uy, contact, displayId)
                    }
                },
                sleepMs = { ms -> Thread.sleep(ms) },
                captureFrame = {
                    if (!inputLease.isActive(lease)) return@executeHoldAndSaveDisplayFrame false
                    if (ext == "jpg" || ext == "jpeg") {
                        writeDisplayFrame(target, Bitmap.CompressFormat.JPEG, 92)
                    } else {
                        writeDisplayFrame(target, Bitmap.CompressFormat.PNG, 100)
                    }
                },
            )
            // releaseAfter=false 且成功保持按住时保留 TOOL 租约，直至 cancelTouches 清理，防预览/其他工具踩踏
            keepHeldOnExit = ok && !releaseAfter && inputLease.isActive(lease)
            ok
        } finally {
            if (!keepHeldOnExit) {
                inputLease.release(lease)
            }
        }
    }

    override fun pinchVirtualDisplay(
        cx: Int,
        cy: Int,
        startRadius: Int,
        endRadius: Int,
        durationMs: Int,
        steps: Int,
    ): Boolean {
        val displayId = activeVirtualDisplayId()
        if (displayId <= 0 || durationMs !in 1..MAX_PINCH_DURATION_MS || startRadius < 0 || endRadius < 0) {
            return false
        }
        val lease = inputLease.tryAcquireTool(setOf(0, 1)) ?: run {
            Ln.w("$TAG: pinchVirtualDisplay rejected by InputLease contacts=[0,1]")
            return false
        }
        val safeSteps = steps.coerceIn(2, MAX_GESTURE_STEPS)
        val (s0x, sy) = clampCoord(cx - startRadius, cy)
        val (s1x, _) = clampCoord(cx + startRadius, cy)
        var down0 = false
        var down1 = false
        var last0x = s0x
        var last1x = s1x
        return try {
            if (InputControlUtils.down(s0x, sy, 0, displayId) != InputControlUtils.TouchResult.DELIVERED) {
                return false
            }
            down0 = true
            if (InputControlUtils.down(s1x, sy, 1, displayId) != InputControlUtils.TouchResult.DELIVERED) {
                return false
            }
            down1 = true
            val stepDelay = (durationMs.toLong() / safeSteps).coerceAtLeast(1L)
            for (i in 1..safeSteps) {
                val t = i.toDouble() / safeSteps
                val r = (startRadius + (endRadius - startRadius) * t).roundToInt()
                last0x = clampCoord(cx - r, cy).first
                last1x = clampCoord(cx + r, cy).first
                Thread.sleep(stepDelay)
                if (!inputLease.isActive(lease)) return false
                if (!InputControlUtils.move(last0x, sy, 0, displayId) ||
                    !InputControlUtils.move(last1x, sy, 1, displayId)
                ) {
                    return false
                }
            }
            inputLease.isActive(lease)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            false
        } finally {
            if (inputLease.isActive(lease)) {
                if (down1) InputControlUtils.up(last1x, sy, 1, displayId)
                if (down0) InputControlUtils.up(last0x, sy, 0, displayId)
            }
            inputLease.release(lease)
        }
    }

    override fun getLastSetupDiagnosis(): String = lastSetupDiagnosisJson

    override fun recoverVirtualDisplayInputInPlace(displayId: Int, reason: String?): String {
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
        if (displayId <= Display.DEFAULT_DISPLAY) {
            return vdInputRecoverer.recoverVirtualDisplayInputInPlace(
                displayId = displayId,
                reason = cleanReason,
                runProbeIfNeeded = true,
            ).toJson()
        }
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
        return vdInputRecoverer.recoverVirtualDisplayInputInPlace(
            displayId = displayId,
            reason = cleanReason,
            runProbeIfNeeded = true,
        ).toJson()
    }

    private fun dispatchNonStickyInputProbe(displayId: Int): Boolean {
        if (displayId <= Display.DEFAULT_DISPLAY || destroyed.get()) return false
        if (displayId != activeVirtualDisplayId()) return false
        val confirm = VirtualDisplayManager.getLastConfirmation()
        val cfg = VirtualDisplayManager.getConfig()
        val maxW = if (confirm != null && confirm.actualWidth > 0) confirm.actualWidth else cfg.width
        val maxH = if (confirm != null && confirm.actualHeight > 0) confirm.actualHeight else cfg.height
        val probeX = if (maxW > 2) maxW / 2 else 1
        val probeY = 1
        // 严格 allowSticky = false，严禁污染 stickyDisplayId，保留云手机 SecurityException 秒切逻辑
        return ShellTouchFallback.dispatchTap(displayId, probeX, probeY, 20L, maxW, maxH, false)
    }

    private fun scheduleAsyncInputRecovery(displayId: Int, reason: String) {
        if (destroyed.get() || displayId <= Display.DEFAULT_DISPLAY) return
        if (virtualDisplayMode.get() != DisplayMode.BACKGROUND) return
        if (displayId != activeVirtualDisplayId()) return
        if (!inputRecoveryScheduled.compareAndSet(false, true)) return
        runCatching {
            inputRecoveryExecutor.execute {
                try {
                    if (destroyed.get() || virtualDisplayMode.get() != DisplayMode.BACKGROUND) return@execute
                    if (displayId != activeVirtualDisplayId()) return@execute
                    vdInputRecoverer.recoverVirtualDisplayInputInPlace(
                        displayId = displayId,
                        reason = reason,
                        runProbeIfNeeded = true,
                    )
                } finally {
                    inputRecoveryScheduled.set(false)
                }
            }
        }.onFailure { err ->
            inputRecoveryScheduled.set(false)
            Ln.w("$TAG: failed to schedule async VD input recovery: ${err.message}")
        }
    }

    override fun getDisplayDiagnosticsJson(executionId: String?, targetPackage: String?): String {
        val modeName = if (virtualDisplayMode.get() == DisplayMode.PRIMARY) "foreground" else "background"
        val resolvedPkg = targetPackage?.takeIf { it.isNotBlank() } ?: AppWatchdog.targetPackage
        val snapshot = VirtualDisplayManager.buildDiagnosticsSnapshot(
            executionId = executionId?.takeIf { it.isNotBlank() },
            targetPackage = resolvedPkg,
            mode = modeName,
            previewTouchRejectedByLeaseCount = inputLease.previewTouchRejectedByLeaseCount(),
            previewTouchLastRejectionReason = inputLease.previewTouchLastRejectionReason(),
        )
        return DisplayDiagnosticsBuilder.encodeToJson(snapshot)
    }

    override fun getLastRunResultJson(executionId: String?): String =
        if (runnerDelegate.isInitialized()) runner.getLastRunResultJson(executionId.orEmpty()) else ""

    override fun registerClientDeathToken(token: IBinder?) {
        if (destroyed.get()) return
        clientDeathLink.register(token)
    }

    override fun getStagedPiRootIfMatches(fingerprint: String?): String {
        if (destroyed.get()) return ""
        return runCatching {
            PiMirror.findMatchingMirror(
                mirrorBaseDir = ShellDirs.PI_MIRROR_BASE_DIR,
                fingerprint = fingerprint,
                currentUid = Process.myUid(),
            )?.absolutePath.orEmpty()
        }.onFailure { err ->
            Ln.w("$TAG: getStagedPiRootIfMatches failed: ${err.message}")
        }.getOrDefault("")
    }

    override fun stagePiFromPipe(readFd: ParcelFileDescriptor?, fingerprint: String?): String {
        if (readFd == null) {
            Ln.e("$TAG: stagePiFromPipe rejected null pipe fd")
            return ""
        }
        if (destroyed.get()) {
            runCatching { readFd.close() }
            return ""
        }
        return try {
            ParcelFileDescriptor.AutoCloseInputStream(readFd).use { input ->
                val staged = PiMirror.stageFromStream(
                    input = input,
                    mirrorBaseDir = ShellDirs.PI_MIRROR_BASE_DIR,
                    fingerprint = fingerprint,
                    currentUid = Process.myUid(),
                )
                Ln.i("$TAG: staged PI mirror ready (category=${PathDiagnosis.pathCategoryOf(staged.absolutePath)})")
                staged.absolutePath
            }
        } catch (t: Throwable) {
            Ln.e("$TAG: stagePiFromPipe failed: ${t.javaClass.simpleName}: ${t.message}")
            ""
        }
    }

    override fun maaVersion(): String? = MaaFrameworkLoader.library?.MaaVersion()

    /**
     * 逐项独立执行：一项失败不影响其余，返回实际授到的位
     * 失败不抛——app 侧据返回值决定要不要再引导用户手点
     */
    override fun grantPermissions(packageName: String?, uid: Int, permissions: Int): Int {
        if (packageName.isNullOrBlank()) return 0
        var granted = 0
        // 结果不进返回位免改 AIDL 返回协议；放开失败由 App 侧预检兜底
        if (permissions and PrivilegedGrant.FGS_SPECIAL_USE != 0) {
            PermissionGrantHelper.grantForegroundServiceSpecialUse(packageName, uid)
        }
        if (permissions and PrivilegedGrant.SCHEDULE != 0) {
            PermissionGrantHelper.grantScheduleOps(packageName, uid)
        }
        if (permissions and PrivilegedGrant.NOTIFICATION != 0 &&
            PermissionGrantHelper.grantNotificationPermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.NOTIFICATION
        }
        if (permissions and PrivilegedGrant.BATTERY != 0 &&
            PermissionGrantHelper.grantBatteryOptimizationExemption(packageName)
        ) {
            granted = granted or PrivilegedGrant.BATTERY
        }
        if (permissions and PrivilegedGrant.BACKGROUND != 0 &&
            PermissionGrantHelper.grantBackgroundUnrestricted(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.BACKGROUND
        }
        if (permissions and PrivilegedGrant.OVERLAY != 0 &&
            PermissionGrantHelper.grantFloatingWindowPermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.OVERLAY
        }
        // 服务 id 不用过 binder 传：特权进程跑的就是这个 APK，直接引用常量即可
        if (permissions and PrivilegedGrant.ACCESSIBILITY != 0 &&
            PermissionGrantHelper.grantAccessibilityService(AccessibilityHelperService.SERVICE_ID)
        ) {
            granted = granted or PrivilegedGrant.ACCESSIBILITY
        }
        if (permissions and PrivilegedGrant.STORAGE != 0 &&
            PermissionGrantHelper.grantStoragePermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.STORAGE
        }
        Ln.i("$TAG: grantPermissions($packageName) requested=$permissions granted=$granted")
        return granted
    }

    override fun isPackageInstalled(packageName: String): Boolean = try {
        FakeContext.get().packageManager.getPackageInfo(packageName, 0)
        true
    } catch (e: Exception) {
        Ln.w("$TAG: isPackageInstalled: $packageName not found", e)
        false
    }

    /**
     * 逐项隔离，不共用一个 runCatching：原先四项串在一个块里，头一项抛了后面全跳过
     *
     * [ScreenManager.destroy] 尤其漏不得——它撤的是**物理主屏**的强改尺寸，
     * 漏掉的话用户会留在一块被改小的屏幕上，而且只能靠再拉一次特权进程才撤得回来。
     * 它自己按 flag 文件判要不要动手，没改过时是空操作
     */
    private fun cleanup() {
        // 兜底 shutdown hook 单独调 cleanup() 时同样严先停看门狗与强固定器再拆虚拟屏
        step("display pin") { DisplayPinEnforcer.stop() }
        step("watchdog") { AppWatchdog.stopWatching() }
        step("stale frame") {
            staleFrameGuardActive.set(false)
            pushPreviewGuardStateToNative()
            StaleFrameGuard.stop()
        }
        step("bgr consumer") { NativeBridgeLib.setBgrConsumerActive(true) }
        step("cancel touches") { cancelTouches() }
        step("game fps") { GameFpsMonitor.stop() }
        step("screen size") { ScreenManager.destroy() }
        step("power") { PowerController.destroy() }
        // 排在拆屏之前：拆屏要排在卡住的显示调用后面等锁，被退出期限掐掉时断网规则还留在 netd 里，得等下次拉起才放开
        step("xmsf") { XmsfFirewall.restoreIfNeeded() }
        step("primary display") { PrimaryDisplayManager.stop() }
        step("virtual display") { VirtualDisplayManager.stop() }
        step("preview") { shutdownPreview() }
    }

    private inline fun step(name: String, action: () -> Unit) {
        runCatching(action).onFailure { Ln.e("$TAG: cleanup $name failed: ${it.message}") }
    }

    /**
     * 退出前断开预览 Surface：SurfaceView 的缓冲队列认不出 producer 进程死了，不断开的话
     * 这块 Surface 会一直算在本进程头上，下一个特权进程 `eglCreateWindowSurface` 报 already connected
     *
     * 排在最后且限时：渲染线程可能正卡在 swap 上，等不到就走，不能拖住前面那几项和进程退出
     */
    private fun shutdownPreview() {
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
        worker.join(PREVIEW_SHUTDOWN_TIMEOUT_MS)
        if (worker.isAlive) Ln.w("$TAG: preview shutdown still running after ${PREVIEW_SHUTDOWN_TIMEOUT_MS}ms, leaving it")
    }

    /**
     * app 进程消失后特权进程必须自杀
     * linkToDeath 是主路径，这里兜住「binder 还没建立就崩了」的窗口
     */
    private fun startHeartbeatWatchdog() {
        Thread {
            while (!destroyed.get()) {
                try {
                    Thread.sleep(HEARTBEAT_INTERVAL_MS)
                } catch (_: InterruptedException) {
                    return@Thread
                }
                val pid = appPid.get()
                if (pid <= 0) continue
                if (!File("/proc/$pid").exists()) {
                    Ln.w("$TAG: app process (pid=$pid) gone, destroying remote service")
                    destroy()
                    return@Thread
                }
            }
        }.apply {
            name = "remote-heartbeat-watchdog"
            isDaemon = true
        }.start()
    }

    internal companion object {
        private const val JPEG_MAX_EDGE = 1280
        private const val MCP_CAPTURES_DIR = "mcp_captures"
        private const val MAX_TOUCH_CONTACT = 15
        internal const val MAX_TOUCH_DURATION_MS = 10_000
        internal const val PREVIEW_DETACH_DEBOUNCE_MS = 3_000L
        /**
         * 蓄力按住截帧拖拽前默认静止时长（ms）：
         * 实机标定确认游戏抛竿长按蓄力门槛约 250ms；若 DOWN 后仅等 15ms 即拖动会被误判为滑屏转镜。
         */
        internal const val DEFAULT_HOLD_BEFORE_DRAG_MS = 260
        internal const val MAX_HOLD_BEFORE_DRAG_MS = 2_000
        private const val MAX_PINCH_DURATION_MS = 2_000
        private const val MAX_GESTURE_STEPS = 120
        private const val DEFAULT_CONTROL_PACKAGE = "com.miHoYo.Planet"
        private const val MAX_PACKAGE_NAME_LENGTH = 128
        private val VALID_ANDROID_PACKAGE_REGEX =
            Regex("^[a-zA-Z][a-zA-Z0-9_]*(\\.[a-zA-Z][a-zA-Z0-9_]*)+$")
        private val VALID_COMPONENT_ACTIVITY_REGEX =
            Regex("^[a-zA-Z0-9_.$]+$")
        internal val ALLOWED_CONTROL_PACKAGES = setOf(
            "com.miHoYo.Planet",
            "com.miHoYo.Planet.bilibili",
            "com.HoYoverse.Planet",
            "com.hoyoverse.Planet",
        )
        /** 系统高危与基础设施包黑名单：无论是否自定义包名均禁止受控启停或强杀。 */
        internal val BLOCKED_SYSTEM_PACKAGES = setOf(
            "android",
            "system",
            "com.android.systemui",
            "com.android.settings",
            "com.android.phone",
            "com.android.shell",
            "com.android.nfc",
            "com.android.bluetooth",
            "com.android.launcher",
            "com.android.launcher3",
            "com.android.providers.settings",
            "com.android.providers.telephony",
            "com.android.permissioncontroller",
            "com.google.android.permissioncontroller",
            "com.android.packageinstaller",
            "com.google.android.packageinstaller",
            "com.android.vending",
            "com.google.android.gms",
            "com.google.android.gsf",
            "com.miui.home",
            "com.oppo.launcher",
            "com.oplus.launcher",
            "com.huawei.android.launcher",
            "com.sec.android.app.launcher",
            "moe.shizuku.privileged.api",
        )
        private val BLOCKED_SYSTEM_PREFIXES = listOf(
            "android.",
            "com.android.internal.",
        )

        /**
         * 校验虚拟屏/特权服务受控启停包名：
         * 1. 放行官服 / B服 / 国际服（含大小写兼容）；
         * 2. 安全放开合法 Android 包名（支持可选 `/Activity` 后缀）及看门狗已登记目标包名；
         * 3. 强拦截系统高危黑名单、宿主自身包名、空白及非法注入字符。
         */
        internal fun isAllowedControlPackageName(
            packageName: String?,
            watchdogTargetPackage: String? = null,
            selfPackage: String = BuildConfig.APPLICATION_ID,
        ): Boolean {
            if (packageName.isNullOrBlank()) return false
            val trimmed = packageName.trim()
            if (trimmed.length > MAX_PACKAGE_NAME_LENGTH * 2) return false
            if (trimmed.any { it.isISOControl() || it.isWhitespace() }) return false

            val slashIdx = trimmed.indexOf('/')
            val pkg: String
            if (slashIdx >= 0) {
                // 仅允许单个 "/Component" 后缀，严禁多斜杠或空组件名
                if (trimmed.indexOf('/', slashIdx + 1) >= 0) return false
                pkg = trimmed.substring(0, slashIdx)
                val component = trimmed.substring(slashIdx + 1)
                if (component.isEmpty() || !VALID_COMPONENT_ACTIVITY_REGEX.matches(component)) return false
            } else {
                pkg = trimmed
            }

            if (pkg.isEmpty() || pkg.length > MAX_PACKAGE_NAME_LENGTH) return false
            val lowerPkg = pkg.lowercase()
            if (lowerPkg == selfPackage.lowercase()) return false
            if (lowerPkg in BLOCKED_SYSTEM_PACKAGES) return false
            if (BLOCKED_SYSTEM_PREFIXES.any { lowerPkg.startsWith(it) }) return false

            if (pkg in ALLOWED_CONTROL_PACKAGES) return true
            if (!VALID_ANDROID_PACKAGE_REGEX.matches(pkg)) return false

            // 看门狗当前盯住的目标包名与合法非系统高危自定义包名均放行
            val normalizedWatchdog = watchdogTargetPackage?.trim()?.substringBefore('/')
            if (!normalizedWatchdog.isNullOrEmpty() && pkg == normalizedWatchdog) return true
            return true
        }
        const val TAG = "RemoteService"
        /** /proc/$pid 心跳兜底轮询周期（1s），配合 client death token 形成双保险。 */
        const val HEARTBEAT_INTERVAL_MS = 1_000L
        const val PREVIEW_SHUTDOWN_TIMEOUT_MS = 1_000L
    }
}

/**
 * 客户端死亡令牌监控器：向主进程 [IBinder] 挂接 [IBinder.DeathRecipient] 实现毫秒级死亡感知。
 *
 * - 替换旧令牌时先执行 `unlinkToDeath` 防止受体泄漏，并通过身份比对丢弃旧令牌的迟到回调；
 * - 注册瞬间遇 [RemoteException]（主进程已死）立即在锁外触发 [onClientDied] 销毁特权服务。
 */
internal class ClientDeathLink(
    private val onClientDied: (reason: String) -> Unit,
    private val logInfo: (String) -> Unit = Ln::i,
    private val logWarn: (String) -> Unit = Ln::w,
) {
    private val lock = Any()
    private var linkedToken: IBinder? = null
    private var linkedRecipient: IBinder.DeathRecipient? = null
    private var closed = false

    fun register(token: IBinder?) {
        if (token == null) {
            logWarn("${RemoteServiceImpl.TAG}: registerClientDeathToken ignored null token")
            return
        }
        var deadOnRegister = false
        synchronized(lock) {
            if (closed) return
            if (linkedToken === token) return
            unlinkLocked()
            val recipient = IBinder.DeathRecipient {
                val shouldDestroy = synchronized(lock) {
                    if (closed || linkedToken !== token) {
                        false
                    } else {
                        linkedToken = null
                        linkedRecipient = null
                        true
                    }
                }
                if (shouldDestroy) {
                    logWarn("${RemoteServiceImpl.TAG}: client death token died")
                    onClientDied("client_death_token_died")
                }
            }
            try {
                token.linkToDeath(recipient, 0)
                linkedToken = token
                linkedRecipient = recipient
                logInfo("${RemoteServiceImpl.TAG}: client death token linked")
            } catch (e: RemoteException) {
                logWarn("${RemoteServiceImpl.TAG}: client death token already dead on register: ${e.message}")
                deadOnRegister = true
            }
        }
        if (deadOnRegister) {
            onClientDied("client_death_token_dead_on_register")
        }
    }

    fun unlink() {
        synchronized(lock) {
            closed = true
            unlinkLocked()
        }
    }

    private fun unlinkLocked() {
        val oldToken = linkedToken
        val oldRecipient = linkedRecipient
        linkedToken = null
        linkedRecipient = null
        if (oldToken != null && oldRecipient != null) {
            runCatching { oldToken.unlinkToDeath(oldRecipient, 0) }
                .onFailure {
                    logWarn("${RemoteServiceImpl.TAG}: unlinkToDeath old client token failed: ${it.message}")
                }
        }
    }
}

/**
 * 特权进程销毁清理序列：逐项异常隔离，严格确保 `AppWatchdog.stopWatching()` 与释放触点
 * 位于拆除虚拟屏之前，防止拆屏瞬间看门狗把目标游戏拉回已销毁虚拟屏。
 */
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
    onStepError: (step: String, error: Throwable) -> Unit = { name, err ->
        Ln.e("${RemoteServiceImpl.TAG}: cleanup $name failed: ${err.message}")
    },
) {
    fun runStep(name: String, action: () -> Unit) {
        runCatching(action).onFailure { onStepError(name, it) }
    }
    runStep("death link", unlinkClientDeath)
    runStep("watchdog", stopWatchdog)
    // 先停 runner 再撤 StaleFrameGuard，避免撤卫早于停控出现后台业务输入放行竞态窗口
    runStep("runner stop", stopRunner)
    runStep("stale frame", stopStaleFrameGuard)
    runStep("cancel touches", cancelTouches)
    runStep("touch callback", clearTouchCallback)
    runStep("text sink", clearTextSink)
    runStep("game fps", stopGameFps)
    runStep("screen size", destroyScreenSize)
    runStep("power", destroyPower)
    runStep("xmsf", restoreXmsf)
    runStep("primary display", stopPrimaryDisplay)
    runStep("virtual display", stopVirtualDisplay)
    runStep("preview", shutdownPreview)
    runStep("runner", destroyRunner)
}

internal data class ResolvedLogDir(
    val effectiveLogDir: String?,
    val usedFallback: Boolean,
)

/**
 * 解析特权端生效日志目录并应用 MaaFramework 全局选项：
 * - 外部 [requestedLogDir] 可写时原样使用（零改动真机热路径）；
 * - 不可写时自动回退到受控 [fallbackLogDir]（`/data/local/tmp/maafw-log/<pkg>`），继续调用 [applyGlobalOptions]，
 *   避免跳过 `MaaGlobalOption.LOG_DIR` / `STDOUT_LEVEL` / `SAVE_ON_ERROR` 导致 Screencap 因不可写 CWD 失败。
 */
internal fun resolveAndApplyLogDir(
    requestedLogDir: String?,
    requestedLogDirWritable: Boolean,
    fallbackLogDir: File,
    isDebug: Boolean,
    ensureWritable: (File) -> Boolean = { dir ->
        (dir.isDirectory || dir.mkdirs()) && dir.canWrite()
    },
    applyGlobalOptions: (logDir: String, isDebug: Boolean) -> Unit,
    degradedReason: String? = null,
    logWarn: (String) -> Unit = Ln::w,
    logInfo: (String) -> Unit = Ln::i,
): ResolvedLogDir {
    if (requestedLogDirWritable && !requestedLogDir.isNullOrBlank()) {
        applyGlobalOptions(requestedLogDir, isDebug)
        return ResolvedLogDir(effectiveLogDir = requestedLogDir, usedFallback = false)
    }
    if (ensureWritable(fallbackLogDir)) {
        val fallbackPath = fallbackLogDir.absolutePath
        logInfo(
            "${RemoteServiceImpl.TAG}: external log dir degraded ($degradedReason), " +
                "falling back to controlled tmp log dir (category=${PathDiagnosis.pathCategoryOf(fallbackPath)})",
        )
        applyGlobalOptions(fallbackPath, isDebug)
        return ResolvedLogDir(effectiveLogDir = fallbackPath, usedFallback = true)
    }
    logWarn(
        "${RemoteServiceImpl.TAG}: log dir degraded ($degradedReason) and fallback log dir unwritable, " +
            "continuing without MaaFramework LOG_DIR",
    )
    return ResolvedLogDir(effectiveLogDir = null, usedFallback = false)
}

/**
 * 计算原生采集侧 `g_bgr_consumer_active` 的目标值：
 * 仅在「后台虚拟屏模式 + 预览已附着 + 无自动任务运行 + StaleFrameGuard 未运行」的纯手动预览空闲态返回 false，
 * 跳过每帧 CPU NEON 转码；其余一切运行期、无预览态或主屏模式均保持 true，保障抓图与自动化零退化。
 */
internal fun computeBgrConsumerActive(
    isTaskRunning: Boolean,
    isStaleGuardActive: Boolean,
    isPreviewAttached: Boolean,
    isBackgroundMode: Boolean,
): Boolean {
    val purePreviewIdle = isBackgroundMode && isPreviewAttached && !isTaskRunning && !isStaleGuardActive
    return !purePreviewIdle
}

/**
 * 纯手动预览态 FPS 观测接线（仅当后台虚拟屏模式且已有活跃目标包时生效，绝不碰 Display #0）：
 * - 预览挂载时为虚拟屏活跃应用补调 `ensureFpsStarted`；
 * - 预览断开且当前无自动任务运行时回收 FPS 监控，避免后台空转。
 */
internal fun syncPreviewFpsMonitor(
    previewAttached: Boolean,
    isTaskRunning: Boolean,
    activeBackgroundDisplayId: Int?,
    resolveTargetPackage: (Int) -> String?,
    ensureFpsStarted: (String) -> Unit,
    stopFps: () -> Unit,
) {
    if (previewAttached) {
        val vdId = activeBackgroundDisplayId?.takeIf { it > Display.DEFAULT_DISPLAY } ?: return
        val pkg = resolveTargetPackage(vdId)?.trim()?.takeIf(String::isNotEmpty) ?: return
        ensureFpsStarted(pkg)
    } else if (!isTaskRunning) {
        stopFps()
    }
}

/**
 * `startRun` 编排与 `DisplayMode.PRIMARY` 硬隔离：
 * - 起跑前立即开启 BGR24 消费者（无论主屏还是虚拟屏），确保 `CbScreencap` 与 `StaleFrameGuard` 立即可用；
 * - `blankIfVacant`、`AppWatchdog.startWatching`、`StaleFrameGuard.start` 严格限定在 `DisplayMode.BACKGROUND`，
 *   杜绝任何残留虚拟屏状态在主屏模式下误黑屏或误触发拉回；
 * - 若 `startRunner` 拒收则即时同步回当前 BGR 状态。
 */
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
    onBeforeRunnerStartBackground: () -> Unit = {},
    onRunStartedBackground: () -> Unit = {},
): Boolean {
    val isBackground = displayMode == DisplayMode.BACKGROUND
    setBgrConsumerActive(true)
    if (isBackground) {
        ensureDisplayAwake()
        onBeforeRunnerStartBackground()
        blankIfVacant()
    }
    val started = try {
        startRunner()
    } catch (t: Throwable) {
        syncBgrConsumerOnReject()
        throw t
    }
    if (started) {
        if (isBackground) {
            onRunStartedBackground()
            startWatchdog()
            startStaleFrameGuard()
        }
        syncKeepAlive()
    } else {
        syncBgrConsumerOnReject()
    }
    return started
}

/**
 * 停机顺序约束（纯 JVM 可测）：
 * 必须先阻断在途自动化触控并调用 [stopRunner] 下发停控信号，再在 finally 中调用 [stopWatchers] 撤除
 * `StaleFrameGuard` / `AppWatchdog`，防止先撤卫使 `isBusinessInputAllowed()` 提前变 `true`。
 */
internal fun executeStopRun(
    onBeforeRunnerStop: () -> Unit = {},
    stopRunner: () -> Boolean,
    stopWatchers: () -> Unit,
): Boolean {
    onBeforeRunnerStop()
    return try {
        stopRunner()
    } finally {
        stopWatchers()
    }
}

internal data class ControlledRecoveryOutcome(
    val attempted: Boolean,
    val executed: Boolean,
    val action: String,
    val detail: String,
    val displayGeneration: Long,
    val scheduledRecreateForNextStart: Boolean = false,
    val escalatedToStop: Boolean = false,
)

/**
 * VD-01 `StaleFrameGuard` 分诊处置执行器（纯 JVM 可测）：
 * - 阻断输入时先释放自动化触控（绝不强杀活跃 `PREVIEW` 租约）；
 * - 收到 `CONTROLLED_RECOVER` 时仅执行**严格同代次/同 `vdId` 原地受控恢复**（`wake` + `readback` + `verify` +
 *   `repin` 聚焦回同一 `vdId`），严禁在 `MaaRunner` 运行中途静默 `restart()` 换新 `vdId`/代次导致原生控制器
 *   固化旧 `display_id` 或与 `frozenDisplayGeneration` 脱节；
 * - 若原 `vdId` 失效/休眠不可唤醒/代次漂移或原地 `repin` 失败，诚实记录 `executed = false`，通过
 *   [markVirtualDisplayNeedsRecreate] 标记下次启动前重建 VD，并安全退化至 [onStopForFailure] 受控停机诊断；
 * - 收到 `STOP_AND_DIAGNOSE` 时直接调用 [onStopForFailure] 业务熔断停机。
 */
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
): ControlledRecoveryOutcome? {
    if (verdict.allowBusinessInput) return null
    releaseAutomationTouches()

    when (verdict.recoveryAction) {
        RecoveryAction.NONE -> return null

        RecoveryAction.STOP_AND_DIAGNOSE -> {
            if (isRunnerRunning()) {
                onStopForFailure(
                    verdict.errorCode ?: DisplayErrorCodes.CAPTURE_STALE,
                    verdict.detail,
                )
            }
            return null
        }

        RecoveryAction.CONTROLLED_RECOVER -> {
            val liveGen = currentDisplayGeneration()
            if (isDestroyed() || !isBackgroundMode() || !isRunnerRunning()) {
                val skipped = ControlledRecoveryOutcome(
                    attempted = true,
                    executed = false,
                    action = "skipped_inactive",
                    detail = "destroyed=${isDestroyed()} bg=${isBackgroundMode()} running=${isRunnerRunning()}",
                    displayGeneration = liveGen,
                )
                logWarn("${RemoteServiceImpl.TAG}: controlled recovery not executed: ${skipped.action} (${skipped.detail})")
                return skipped
            }
            if (!recoveryInProgress.compareAndSet(false, true)) {
                val busy = ControlledRecoveryOutcome(
                    attempted = false,
                    executed = false,
                    action = "skipped_in_progress",
                    detail = "another controlled recovery is already running",
                    displayGeneration = liveGen,
                )
                logInfo("${RemoteServiceImpl.TAG}: controlled recovery skipped: already in progress")
                return busy
            }
            return try {
                val vdId = activeVirtualDisplayId()
                val errorCode = verdict.errorCode ?: DisplayErrorCodes.CAPTURE_STALE
                if (vdId <= Display.DEFAULT_DISPLAY || liveGen <= 0L) {
                    markVirtualDisplayNeedsRecreate()
                    val reason = "controlled recovery failed: virtual display unavailable (vd=$vdId gen=$liveGen); ${verdict.detail}"
                    onStopForFailure(errorCode, reason)
                    val noVd = ControlledRecoveryOutcome(
                        attempted = true,
                        executed = false,
                        action = "vd_lost_stop",
                        detail = reason,
                        displayGeneration = liveGen,
                        scheduledRecreateForNextStart = true,
                        escalatedToStop = true,
                    )
                    logWarn("${RemoteServiceImpl.TAG}: controlled recovery aborted and escalated to stop: $noVd")
                    return noVd
                }

                val awake = runCatching { ensureDisplayAwake(vdId) }.getOrDefault(false)
                val readbackOk = runCatching { refreshDisplayReadback() }.getOrDefault(false)
                val genAfterReadback = currentDisplayGeneration()
                val sameGeneration = genAfterReadback == liveGen
                val targetPkg = runCatching { resolveTargetPackage(vdId) }.getOrNull()?.takeIf(String::isNotBlank)
                val onDisplayBefore = if (targetPkg != null) {
                    runCatching { isTargetOnDisplay(targetPkg, vdId) }.getOrDefault(false)
                } else {
                    false
                }

                var repinOk = false
                if (awake && readbackOk && sameGeneration && targetPkg != null) {
                    repinOk = runCatching { repinAppToDisplay(targetPkg, vdId) }.getOrDefault(false)
                    if (repinOk) {
                        val inputRecovery = runCatching { recoverInputInPlace?.invoke(vdId) }.getOrNull()
                        reapplyFocusBoost(vdId)
                        syncKeepAlive()
                        val action = if (onDisplayBefore) "inplace_repin_refresh" else "inplace_repin_redrift"
                        val inputSuffix = if (inputRecovery != null) {
                            " inputRecovered=${inputRecovery.recovered} syncTx=${inputRecovery.l2SyncInputTransactionsOk}"
                        } else {
                            ""
                        }
                        val outcome = ControlledRecoveryOutcome(
                            attempted = true,
                            executed = true,
                            action = action,
                            detail = "status=${verdict.status} vd=$vdId gen=$liveGen pkg=$targetPkg onDisplayBefore=$onDisplayBefore$inputSuffix",
                            displayGeneration = liveGen,
                            scheduledRecreateForNextStart = inputRecovery?.needsRecreateMarked == true,
                        )
                        logInfo("${RemoteServiceImpl.TAG}: controlled recovery executed in-place: $outcome")
                        return outcome
                    }
                }

                // 原地同代恢复失败：绝不在运行中换新 vdId/代次；标记下次启动前重建并安全退化至受控停机诊断
                markVirtualDisplayNeedsRecreate()
                val failureAction = when {
                    !awake -> "inplace_failed_display_asleep"
                    !readbackOk || !sameGeneration -> "inplace_failed_display_invalid"
                    targetPkg == null -> "inplace_failed_no_target"
                    else -> "inplace_repin_failed"
                }
                val failDetail = "status=${verdict.status} vd=$vdId gen=$liveGen->$genAfterReadback " +
                    "awake=$awake readbackOk=$readbackOk sameGen=$sameGeneration pkg=$targetPkg repinOk=$repinOk"
                onStopForFailure(errorCode, "$failureAction ($failDetail); ${verdict.detail}")
                val failed = ControlledRecoveryOutcome(
                    attempted = true,
                    executed = false,
                    action = failureAction,
                    detail = failDetail,
                    displayGeneration = genAfterReadback,
                    scheduledRecreateForNextStart = true,
                    escalatedToStop = true,
                )
                logWarn("${RemoteServiceImpl.TAG}: in-place controlled recovery failed, escalated to stop: $failed")
                failed
            } finally {
                recoveryInProgress.set(false)
            }
        }
    }
}

/**
 * 将后台虚拟屏中的目标应用安全热迁回物理主屏（Display #0）的状态机编排：
 * 1. 参数为空时回退读取看门狗目标包名，仍空或不在允许范围返回 false；
 * 2. 若无活跃后台虚拟屏：直接切 PRIMARY 并按需在主屏拉起目标；
 * 3. 若存在活跃后台虚拟屏且目标在其上存活：
 *    严格按序「停看门狗 → moveTask 回 Display #0 并校验落位 → 成功后再切 PRIMARY 并拆空虚拟屏」，
 *    避开 `VD_DESTROY_CONTENT = true` 误杀存活游戏；
 *    若热迁或校验失败，兜底先切 PRIMARY 拆虚拟屏，再以 `forceStop = true` 在主屏冷启动并返回真实结果。
 */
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
): Boolean {
    val resolvedSpec = requestedPackage?.trim()?.takeIf(String::isNotEmpty)
        ?: watchdogTargetPackage?.trim()?.takeIf(String::isNotEmpty)
        ?: run {
            logWarn("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay skipped, packageName is empty")
            return false
        }
    if (!isAllowedPackage(resolvedSpec)) {
        logWarn("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay rejected disallowed package")
        return false
    }
    val targetPackage = extractPackageName(resolvedSpec)
    val vdId = activeVirtualDisplayId()

    if (vdId <= Display.DEFAULT_DISPLAY) {
        setModePrimary()
        if (isAppOnPrimary(targetPackage)) {
            logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: no active VD, $targetPackage already on Display #0")
            return true
        }
        logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: no active VD, launching $resolvedSpec on Display #0")
        return startAppOnPrimary(resolvedSpec, false)
    }

    stopWatchdog()
    if (isAppAliveOnVirtualDisplay(targetPackage, vdId)) {
        logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: moving $targetPackage from vd=$vdId to Display #0")
        if (moveTaskToPrimaryAndVerify(targetPackage)) {
            setModePrimary()
            stopBackgroundDisplay()
            logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: $targetPackage hot-migrated to Display #0 and VD torn down")
            return true
        }
        logWarn("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: hot move failed for $targetPackage, tearing down VD and cold-starting on Display #0")
        setModePrimary()
        stopBackgroundDisplay()
        return startAppOnPrimary(resolvedSpec, true)
    }

    setModePrimary()
    stopBackgroundDisplay()
    if (isAppOnPrimary(targetPackage)) {
        logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: $targetPackage not on vd=$vdId, already on Display #0")
        return true
    }
    logInfo("${RemoteServiceImpl.TAG}: migrateAppToPrimaryDisplay: $targetPackage not on vd=$vdId, launching on Display #0")
    return startAppOnPrimary(resolvedSpec, false)
}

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

/**
 * 兼容档（flagTier >= 1 或 ROM 落入 group 0）纯手操态的有限保活租约：
 * - 预览挂载或手操触控按节流窗口续租，防止失焦降频；
 * - 预览断开、虚拟屏停止或超过 [leaseDurationMs] 无手操交互即失效，避免阻断主屏自然息屏或后台空转耗电。
 */
internal class CompatManualKeepAliveLease(
    private val leaseDurationMs: Long = DEFAULT_LEASE_DURATION_MS,
    private val touchRenewThrottleMs: Long = DEFAULT_TOUCH_RENEW_THROTTLE_MS,
) {
    var expiresAtMs: Long = 0L
        private set
    private var lastRenewedAtMs: Long = Long.MIN_VALUE

    fun grant(nowElapsedMs: Long): Long {
        val nextExpiry = nowElapsedMs + leaseDurationMs
        expiresAtMs = nextExpiry
        lastRenewedAtMs = nowElapsedMs
        return nextExpiry
    }

    /** 仅当无有效租约或距上次续租已满节流窗口时返回 true 并延长租约，避免高频 touchMove 反复同步 */
    fun renewOnTouch(nowElapsedMs: Long): Boolean {
        val expired = expiresAtMs <= nowElapsedMs
        val throttled = lastRenewedAtMs != Long.MIN_VALUE &&
            (nowElapsedMs - lastRenewedAtMs) < touchRenewThrottleMs
        if (!expired && throttled) return false
        grant(nowElapsedMs)
        return true
    }

    fun isActive(nowElapsedMs: Long): Boolean = expiresAtMs > nowElapsedMs

    fun clear() {
        expiresAtMs = 0L
        lastRenewedAtMs = Long.MIN_VALUE
    }

    companion object {
        const val DEFAULT_LEASE_DURATION_MS = 60_000L
        const val DEFAULT_TOUCH_RENEW_THROTTLE_MS = 1_000L
    }
}

/**
 * 预览 Surface 短时 detach 防抖状态机（纯 JVM 可测）：
 * 消除全屏/小窗切换或切 Tab 瞬间的 SurfaceView 销毁重建抖动，真正退屏满防抖窗口后才回收预览态。
 */
internal class PreviewDetachDebouncer(
    private val debounceMs: Long = RemoteServiceImpl.PREVIEW_DETACH_DEBOUNCE_MS,
) {
    private var attached = false
    private var seq = 0L
    private var pendingCommitAtMs: Long? = null

    fun onAttach(): Long {
        attached = true
        pendingCommitAtMs = null
        return ++seq
    }

    fun onDetach(nowMs: Long): Long {
        attached = false
        val token = ++seq
        pendingCommitAtMs = nowMs + debounceMs
        return token
    }

    fun shouldCommit(token: Long, nowMs: Long): Boolean {
        val deadline = pendingCommitAtMs ?: return false
        if (attached || token != seq || nowMs < deadline) return false
        pendingCommitAtMs = null
        return true
    }

    fun cancelAndReset() {
        attached = false
        pendingCommitAtMs = null
        seq++
    }
}

/**
 * 08-D 后台预览坐标源与 displayGeneration 原子守卫（纯 JVM 可测）：
 * - 原子保存当前虚拟屏实测 `(width, height, displayGeneration)` 快照；
 * - 当 `displayGeneration` 发生变化时自动失效旧代次的活跃触控槽位记录，防止跨代次注入残留 MOVE/UP；
 * - 按当前代次实测边界安全裁剪坐标，避免切分辨率瞬间越界。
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
 * - 先吊销在途自动化触控尝试并只释放 `AUTOMATION` 租约，绝不碰活跃 `PREVIEW` / `TOOL` 租约；
 * - `displayId < 0`（无有效屏）时，若不存在残留自动化/非预览触点返回 true，否则如实返回 false 写入 `cleanupErrors`；
 * - 存在活跃 `PREVIEW` 租约时，仅对 `AUTOMATION` 槽位逐个补发抬指，严禁全量 `ACTION_CANCEL` 强杀用户正在按住的手操；
 * - 无非自动化活跃租约时（含主屏 `displayId == 0` 的 MIC-01 场景），先逐槽抬指，若进程共享槽位仍有残留则执行全量 `cancelDisplay`。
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
 * 预览手动触控单指 shell 兜底状态跟踪器（纯 JVM 可测）：
 * - 独立维护按 `(displayId, displayGeneration)` 隔离的预览连续 DROPPED 计数，绝不被自动化全局计数污染；
 * - 不在 `oneway` Binder 线程阻塞 sleep 重试；普通偶发 DROPPED 绝不把单次按下切进松手回放，更不锁死粘性；
 * - 明确 `SecurityException("INJECT_EVENTS")` 首击立即接管并标记 `allowSticky = true`，保障云手机兼容；
 * - 普通 DROPPED 仅在跨多次独立按下连续达到阈值（默认 4）时做单次非粘性兜底，下一次按下仍优先直注入并在 DELIVERED 后瞬时恢复实时拖动与长按；
 * - 入队时冻结 `displayGeneration` 与单调 `previewToken`（T04），自动任务抢占、停机或切屏时立即递增令牌作废未发射手势。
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

    /**
     * 异步发射前核验冻结的屏号、虚拟屏代次、预览令牌及自动任务并发冲突（T04）。
     */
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
