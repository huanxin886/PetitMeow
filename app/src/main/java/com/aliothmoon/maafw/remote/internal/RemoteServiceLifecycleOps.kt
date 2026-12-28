package com.aliothmoon.maafw.remote.internal

import android.os.IBinder
import android.os.RemoteException
import android.view.Display
import com.aliothmoon.maafw.bridge.DisplayInputDiagRing
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.third.Ln
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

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
    runUnderRecoveryLease: (() -> Unit) -> Unit = { it() },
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
    runUnderRecoveryLease {
        runStep("screen size", destroyScreenSize)
        runStep("power", destroyPower)
        runStep("xmsf", restoreXmsf)
    }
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
 * 全场景（任务运行期、StaleFrameGuard 运行期、无预览态、主屏/后台模式）统一返回 false，走 Pull-on-Demand 惰性持有；
 * 原生层仅在 `GetLockedPixels*` / `GetFrameHealthSnapshot` 真正消费时才按需兑现，彻底消除 60fps CPU 盲转码。
 */
@Suppress("UNUSED_PARAMETER")
internal fun computeBgrConsumerActive(
    isTaskRunning: Boolean,
    isStaleGuardActive: Boolean,
    isPreviewAttached: Boolean,
    isBackgroundMode: Boolean,
): Boolean = false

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
 * `startRun` 编排与 `DisplayMode.PRIMARY` 硬隔离。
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
    onRunStartedBackground: () -> Unit = {},
): Boolean {
    val isBackground = displayMode == DisplayMode.BACKGROUND
    // 全场景走 Pull-on-Demand 惰性持有，仅在截图/健康检查拉取时兑现 BGR24
    setBgrConsumerActive(false)
    if (isBackground) {
        ensureDisplayAwake()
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
 * 停机顺序约束（纯 JVM 可测）：先阻断在途自动化触控并调用 [stopRunner]，再在 finally 撤除守护。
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
 * 仅执行严格同代次/同 `vdId` 原地受控恢复；若原地恢复失败则标记下次启动前重建 VD 并受控停机。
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

    fun recordRecoveryEvent(displayId: Int, result: String, detail: String?) {
        DisplayInputDiagRing.recordFrameGuardEvent(
            source = "StaleFrameGuard",
            event = "stale_frame_recovery",
            displayId = displayId,
            status = verdict.status.name,
            errorCode = verdict.errorCode,
            recoveryAction = verdict.recoveryAction.name,
            recoveryResult = result,
            frameId = verdict.producedFrameSeq,
            recoveryAttempts = verdict.recoveryAttempts,
            recoveryBudget = verdict.recoveryBudget,
            reason = detail,
        )
    }

    when (verdict.recoveryAction) {
        RecoveryAction.NONE -> return null

        RecoveryAction.STOP_AND_DIAGNOSE -> {
            if (isRunnerRunning()) {
                val vdId = runCatching { activeVirtualDisplayId() }.getOrDefault(-1)
                recordRecoveryEvent(vdId, "stop_and_diagnose", verdict.detail)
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
                recordRecoveryEvent(runCatching { activeVirtualDisplayId() }.getOrDefault(-1), "skipped_inactive", skipped.detail)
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
                recordRecoveryEvent(runCatching { activeVirtualDisplayId() }.getOrDefault(-1), "skipped_in_progress", busy.detail)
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
                    recordRecoveryEvent(vdId, "vd_lost_stop:failed", reason)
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
                        recordRecoveryEvent(vdId, "$action:ok", outcome.detail)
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
                recordRecoveryEvent(vdId, "$failureAction:failed", failDetail)
                logWarn("${RemoteServiceImpl.TAG}: in-place controlled recovery failed, escalated to stop: $failed")
                failed
            } finally {
                recoveryInProgress.set(false)
            }
        }
    }
}

/**
 * 将后台虚拟屏中的目标应用安全热迁回物理主屏（Display #0）的状态机编排。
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
 * 兼容档（flagTier >= 1 或 ROM 落入 group 0）纯手操态的有限保活租约。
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
 * 特权端运行轮次单调归属追踪器（纯 JVM 可测）：
 * - 每轮 `startRun` 分配唯一单调递增 `seq`，并在启动失败或异常时精确回滚该 `seq` 的活跃态；
 * - `onRunnerFinished(seq)` 与 `stopDisplayWatchers(seq)` 仅在 `seq == currentSeq` 时生效，
 *   杜绝旧轮收尾或迟到停机误杀新轮的 `AppWatchdog` / `DisplayPinEnforcer` / `StaleFrameGuard` 与触控；
 * - 在 `MaaRunner` 释放 `running = false` 之前触发收尾回调时，[tryClaimFinish] 先行清零活跃态，
 *   让保活决策立刻感知本轮结束，同时 `running = true` 仍物理阻塞下一轮提前抢跑。
 */
internal class RunSessionTracker {
    private val lock = Any()
    private var currentSeq: Long = 0L
    private var activeSeq: Long = 0L

    fun currentSeq(): Long = synchronized(lock) { currentSeq }

    fun isSessionActive(): Boolean = synchronized(lock) { activeSeq != 0L }

    fun isSessionActive(seq: Long): Boolean = synchronized(lock) {
        seq != 0L && activeSeq == seq
    }

    fun beginStart(): Long = synchronized(lock) {
        val next = ++currentSeq
        activeSeq = next
        next
    }

    /** `runner.start()` 拒收或抛异常时撤销本轮活跃态（不回退 `currentSeq`，保持严格单调）。 */
    fun rollbackStart(seq: Long) {
        synchronized(lock) {
            if (activeSeq == seq) {
                activeSeq = 0L
            }
        }
    }

    /** 仅当 `seq` 仍归属当前最新轮次时返回 true，并立即将本轮标为非活跃。 */
    fun tryClaimFinish(seq: Long): Boolean = synchronized(lock) {
        if (seq == 0L || seq != currentSeq) return@synchronized false
        if (activeSeq == seq) {
            activeSeq = 0L
        }
        true
    }

    /** 仅当 `expectedSeq` 匹配当前最新轮次时返回 true，防止过期 `stopRun` 误撤新轮守护。 */
    fun matchesCurrent(expectedSeq: Long): Boolean = synchronized(lock) {
        expectedSeq != 0L && expectedSeq == currentSeq
    }
}

/**
 * 预览 Surface 短时 detach 防抖状态机（纯 JVM 可测）。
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
