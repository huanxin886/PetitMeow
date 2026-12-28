package com.aliothmoon.maafw.remote.internal

import android.os.Build
import android.os.SystemClock
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.bridge.DisplayInputDiagRing
import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.remote.internal.ActivityUtils.DisplayOccupancy
import com.aliothmoon.maafw.remote.internal.StaleFrameDetector.Observation
import com.aliothmoon.maafw.third.Ln
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicLong

/**
 * 后台虚拟屏帧健康看门与残影清理（VD-01）：
 * 1. 保留原有「屏上无人画时换黑帧」残影清理能力；
 * 2. 结合原生生产帧号、单调帧龄、亮度统计与目标窗口归属分诊旧缓存 / 持续白帧 / 静态加载页 / 错屏；
 * 3. 提供有上限的受控恢复决策（首版最多 1 次，超限即停止，不循环杀进程）。
 */
object StaleFrameGuard {

    internal const val TICK_MS = 500L
    /** 单帧瞬态纯黑/纯白宽限期缩短复检间隔，避免 1 帧渲染抖动将业务触控平白阻塞满 500ms。 */
    internal const val TRANSIENT_SOLID_RECHECK_MS = 80L

    internal fun nextTickDelayMs(status: FrameHealthStatus?): Long =
        if (status == FrameHealthStatus.SINGLE_SOLID_TOLERATED) TRANSIENT_SOLID_RECHECK_MS else TICK_MS

    /** 进程探活指数退避区间：首检与死亡复核保持 1s 快速响应，静止存活期逐步退避至 15s 降杂波 */
    internal const val LIVENESS_INITIAL_INTERVAL_MS = 1_000L
    internal const val LIVENESS_MAX_INTERVAL_MS = 15_000L

    /** 实测退场动画的帧在强杀返回后 250ms 内还会来 */
    private const val SETTLE_QUIET_MS = 500L
    private const val SETTLE_TIMEOUT_MS = 1_500L
    private const val SETTLE_POLL_MS = 50L
    /** `start_app` 之后冷启动开屏宽限期（覆盖 Unity 白屏/黑屏开屏阶段）。 */
    const val COLD_START_APP_LAUNCH_WINDOW_MS = 30_000L

    private val scope = PrivilegedCoroutineGuard.createGuardedScope(
        tag = "StaleFrameGuard",
        dispatcher = MaaDispatchers.IO.limitedParallelism(1),
    )

    private var job: Job? = null
    private val livenessBackoff = LivenessProbeBackoff(
        initialIntervalMs = LIVENESS_INITIAL_INTERVAL_MS,
        maxIntervalMs = LIVENESS_MAX_INTERVAL_MS,
    )
    private var lastObservedFrameCount = -1L
    // 单调会话令牌：防止旧协程异步取消的 finally 覆写新会话的 guardActive 或写入过期裁决
    private val activeSessionSeq = AtomicLong(0L)
    private val lastAppLaunchElapsedMs = AtomicLong(0L)

    @Volatile
    private var lastVerdict: FrameHealthVerdict? = null

    @Volatile
    private var lastMetrics: NativeFrameHealthMetrics? = null

    @Volatile
    private var guardActive: Boolean = false

    /** 读取原生帧健康快照；原生库未加载或异常时退回最小帧号视图 */
    fun readNativeHealthMetrics(): NativeFrameHealthMetrics {
        val raw = if (NativeBridgeLib.LOADED) {
            runCatching { NativeBridgeLib.getFrameHealthMetrics() }.getOrNull()
        } else {
            null
        }
        if (raw != null && raw.size >= NativeFrameHealthMetrics.METRICS_LENGTH) {
            return NativeFrameHealthMetrics.fromRawArray(raw).also { lastMetrics = it }
        }
        val count = if (NativeBridgeLib.LOADED) {
            runCatching { NativeBridgeLib.getFrameCount() }.getOrDefault(0L)
        } else {
            0L
        }
        val gen = BackgroundDisplay.displayGeneration()
        val cfg = BackgroundDisplay.config()
        return NativeFrameHealthMetrics(
            producedFrameSeq = count,
            lastNewFrameMonotonicMs = 0L,
            frameAgeMs = null,
            bufferReadCount = 0L,
            displayGeneration = gen,
            width = cfg.width,
            height = cfg.height,
            lumaMin = 0,
            lumaMax = 0,
            lumaMean = 0,
            isSolidWhite = false,
            isSolidBlack = false,
            isBlankSeeded = count <= 0L,
            contentHash = 0L,
        ).also { lastMetrics = it }
    }

    fun latestVerdict(): FrameHealthVerdict? = lastVerdict

    fun latestMetrics(): NativeFrameHealthMetrics? = lastMetrics

    fun isGuardActive(): Boolean = guardActive

    /** 新一轮运行开始前清理上一轮可能残留的陈旧分诊裁决（如 FRAME_WHITE_PERSISTENT），防止跨轮污染 display.json。 */
    @Synchronized
    fun clearStaleVerdictForNewRun() {
        if (!guardActive) {
            lastVerdict = null
        }
    }

    /** 记录目标应用刚触发拉起，进入冷启动开屏宽限窗口。 */
    @JvmOverloads
    fun markAppLaunchStarted(nowElapsedMs: Long = SystemClock.elapsedRealtime()) {
        lastAppLaunchElapsedMs.set(nowElapsedMs.coerceAtLeast(1L))
    }

    /** 当前是否处于 `start_app` 后的冷启动开屏宽限窗口内。 */
    fun isWithinColdStartAppLaunchWindow(nowElapsedMs: Long = SystemClock.elapsedRealtime()): Boolean {
        val launchedAt = lastAppLaunchElapsedMs.get()
        if (launchedAt <= 0L) return false
        val elapsed = nowElapsedMs - launchedAt
        return elapsed in 0L until COLD_START_APP_LAUNCH_WINDOW_MS
    }

    /** 最近一次分诊是否允许后台业务输入；未运行或尚未产生异常裁决时不额外拦截 */
    fun isBusinessInputAllowed(): Boolean {
        if (!guardActive) return true
        return lastVerdict?.allowBusinessInput ?: true
    }

    /** [isRunActive] 返回 false 后自己收摊：冻结调用时刻的虚拟屏代次，避免与实时值自比 */
    @Synchronized
    fun start(isRunActive: () -> Boolean) {
        val capturedGeneration = BackgroundDisplay.displayGeneration()
        start(
            isRunActive = isRunActive,
            expectedDisplayGeneration = { capturedGeneration },
            targetPackageProvider = { AppWatchdog.targetPackage },
            policy = FrameHealthPolicy.forSdk(Build.VERSION.SDK_INT),
            onVerdict = null,
        )
    }

    @Synchronized
    fun start(
        isRunActive: () -> Boolean,
        expectedDisplayGeneration: () -> Long,
        targetPackageProvider: () -> String?,
        policy: FrameHealthPolicy = FrameHealthPolicy.forSdk(Build.VERSION.SDK_INT),
        isColdStartActive: () -> Boolean = { false },
        onVerdict: ((FrameHealthVerdict) -> Unit)? = null,
        deliveredTouchCountProvider: () -> Long = DriverClass::getVirtualDisplayDeliveredTouchCount,
        onSilentTouchUnresponsive: ((displayId: Int, reason: String) -> Unit)? = null,
        isUntrustedOrSharedGroupDisplay: (displayId: Int) -> Boolean = BackgroundDisplay::isUntrustedOrSharedGroupActive,
    ) {
        val sessionToken = activeSessionSeq.incrementAndGet()
        job?.cancel()
        lastVerdict = null
        guardActive = true
        job = scope.launch {
            val detector = StaleFrameDetector()
            val triage = FrameHealthTriage(policy)
            val silentTouchDetector = SilentTouchLossDetector()
            livenessBackoff.reset()
            lastObservedFrameCount = -1L
            try {
                while (isActive && activeSessionSeq.get() == sessionToken && checkRunActiveGuarded(isRunActive)) {
                    delay(nextTickDelayMs(lastVerdict?.status))
                    if (activeSessionSeq.get() != sessionToken) break
                    PrivilegedCoroutineGuard.runGuardedStep("StaleFrameGuard.tick") {
                        tick(
                            sessionToken = sessionToken,
                            detector = detector,
                            triage = triage,
                            silentTouchDetector = silentTouchDetector,
                            expectedDisplayGeneration = expectedDisplayGeneration,
                            targetPackageProvider = targetPackageProvider,
                            isColdStartActive = isColdStartActive,
                            onVerdict = onVerdict,
                            deliveredTouchCountProvider = deliveredTouchCountProvider,
                            onSilentTouchUnresponsive = onSilentTouchUnresponsive,
                            isUntrustedOrSharedGroupDisplay = isUntrustedOrSharedGroupDisplay,
                        )
                    }
                }
            } finally {
                // 仅当本协程仍归属当前活跃会话时才关闭守卫，绝不覆盖后续 restart/start 的 guardActive
                if (activeSessionSeq.get() == sessionToken) {
                    guardActive = false
                }
            }
        }
    }

    private fun checkRunActiveGuarded(isRunActive: () -> Boolean): Boolean {
        var active = true
        PrivilegedCoroutineGuard.runGuardedStep("StaleFrameGuard.isRunActive") {
            active = isRunActive()
        }
        return active
    }

    @Synchronized
    fun stop() {
        activeSessionSeq.incrementAndGet()
        guardActive = false
        lastAppLaunchElapsedMs.set(0L)
        job?.cancel()
        job = null
    }

    internal fun evaluateSampleForTest(
        triage: FrameHealthTriage,
        sample: FrameHealthSample,
        onVerdict: ((FrameHealthVerdict) -> Unit)? = null,
    ): FrameHealthVerdict {
        guardActive = true
        return applyVerdict(triage.evaluate(sample), onVerdict, sample.displayId)
    }

    /** 仅写入裁决而不改写 [guardActive]，用于回归验证会话切换后守卫态未被旧协程 finally 误清。 */
    internal fun applySampleWithoutTouchingGuardForTest(
        triage: FrameHealthTriage,
        sample: FrameHealthSample,
        onVerdict: ((FrameHealthVerdict) -> Unit)? = null,
    ): FrameHealthVerdict = applyVerdict(triage.evaluate(sample), onVerdict, sample.displayId)

    internal fun isGuardActiveForTest(): Boolean = guardActive

    @Synchronized
    internal fun currentJobForTest(): Job? = job

    @Synchronized
    internal fun resetForTest() {
        activeSessionSeq.incrementAndGet()
        guardActive = false
        lastAppLaunchElapsedMs.set(0L)
        job?.cancel()
        job = null
        lastVerdict = null
        lastMetrics = null
        DisplayInputDiagRing.clear()
    }

    private fun tick(
        sessionToken: Long,
        detector: StaleFrameDetector,
        triage: FrameHealthTriage,
        silentTouchDetector: SilentTouchLossDetector,
        expectedDisplayGeneration: () -> Long,
        targetPackageProvider: () -> String?,
        isColdStartActive: () -> Boolean,
        onVerdict: ((FrameHealthVerdict) -> Unit)?,
        deliveredTouchCountProvider: () -> Long,
        onSilentTouchUnresponsive: ((displayId: Int, reason: String) -> Unit)?,
        isUntrustedOrSharedGroupDisplay: (displayId: Int) -> Boolean,
    ) {
        val displayId = BackgroundDisplay.displayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return

        val metrics = readNativeHealthMetrics()
        val frameCount = metrics.producedFrameSeq
        // 画面恢复推进时重置探活退避，保证下次真正停帧时仍能 1s 内快速首检
        if (frameCount != lastObservedFrameCount) {
            lastObservedFrameCount = frameCount
            livenessBackoff.reset()
        }

        // 1. 保留既有残影清理：游戏运行出帧期间不发任何 binder 进程探测
        if (detector.onTick(frameCount) { observe(displayId) } && NativeBridgeLib.blankFrame(frameCount)) {
            Ln.w("StaleFrameGuard: nothing draws display $displayId anymore, frame buffer blanked")
            DisplayInputDiagRing.recordFrameGuardEvent(
                source = "StaleFrameGuard",
                event = "stale_frame_blanked",
                displayId = displayId,
                status = null,
                errorCode = null,
                recoveryAction = null,
                recoveryResult = "blanked",
                frameId = frameCount,
                recoveryAttempts = DisplayInputDiagRing.NO_METRIC,
                recoveryBudget = DisplayInputDiagRing.NO_METRIC,
                reason = "display_idle_blanked",
            )
        }

        // 2. VD-01 帧健康分诊：用本轮绑定的 expectedDisplayGeneration 核对实时屏代次与原生帧缓冲代次
        val expectedGen = expectedDisplayGeneration()
        val liveGen = BackgroundDisplay.displayGeneration()
        val frameGen = metrics.displayGeneration
        val observedGen = when {
            expectedGen > 0L && liveGen != expectedGen -> liveGen
            expectedGen > 0L && frameGen > 0L && frameGen != expectedGen -> frameGen
            else -> liveGen
        }
        val targetPkg = targetPackageProvider()
        val windowCheck = if (!targetPkg.isNullOrBlank()) {
            ActivityUtils.verifyTargetWindow(targetPkg, displayId, includeDumpsysFallback = false)
        } else {
            null
        }
        val alive = if (!targetPkg.isNullOrBlank() && metrics.producedFrameSeq == 0L) {
            observeProcessAlive(targetPkg)
        } else {
            null
        }
        val nowMs = SystemClock.elapsedRealtime()
        val lastFrameMs = when {
            metrics.frameAgeMs != null -> (nowMs - metrics.frameAgeMs).coerceAtLeast(1L)
            metrics.lastNewFrameMonotonicMs > 0L -> metrics.lastNewFrameMonotonicMs
            else -> 0L
        }

        val inColdStart = isColdStartActive() || isWithinColdStartAppLaunchWindow(nowMs)
        val verdict = triage.evaluate(
            FrameHealthSample(
                nowElapsedMs = nowMs,
                displayModeBackground = true,
                displayId = displayId,
                expectedDisplayGeneration = expectedGen,
                observedDisplayGeneration = observedGen,
                targetOnExpectedDisplay = resolveTargetOnExpectedDisplay(
                    verification = windowCheck,
                    sdkInt = Build.VERSION.SDK_INT,
                    producedFrameSeq = metrics.producedFrameSeq,
                    isBlankSeeded = metrics.isBlankSeeded,
                ),
                targetObservedDisplayId = windowCheck?.observedDisplayId,
                producedFrameSeq = metrics.producedFrameSeq,
                lastNewFrameElapsedMs = lastFrameMs,
                bufferReadCount = metrics.bufferReadCount,
                isSolidWhite = metrics.isSolidWhite,
                isSolidBlack = metrics.isSolidBlack,
                isBlankSeeded = metrics.isBlankSeeded,
                lumaMin = metrics.lumaMin,
                lumaMax = metrics.lumaMax,
                lumaMean = metrics.lumaMean,
                contentHash = metrics.contentHash,
                targetProcessAlive = alive,
                inColdStartWindow = inColdStart,
            ),
        )
        if (activeSessionSeq.get() != sessionToken) return
        applyVerdict(verdict, onVerdict, displayId)

        // 3. 运行期静默失焦检测：仅在允许业务输入且画面已有正常生产帧时统计“持续触控但画面零变化”
        if (onSilentTouchUnresponsive != null && verdict.allowBusinessInput) {
            val compatUntrusted = runCatching { isUntrustedOrSharedGroupDisplay(displayId) }.getOrDefault(false)
            val signal = silentTouchDetector.onSample(
                nowElapsedMs = nowMs,
                displayId = displayId,
                inColdStartWindow = inColdStart,
                producedFrameSeq = metrics.producedFrameSeq,
                isBlankSeeded = metrics.isBlankSeeded,
                contentHash = metrics.contentHash,
                deliveredAutomationTouchCount = runCatching { deliveredTouchCountProvider() }.getOrDefault(0L),
                untrustedOrSharedGroup = compatUntrusted,
            )
            if (signal != null && activeSessionSeq.get() == sessionToken) {
                val prefix = if (compatUntrusted) "compat_untrusted_unresponsive" else "silent_touch_unresponsive"
                val reason = "$prefix:touches=${signal.unresponsiveTouchCount},staticMs=${signal.staticDurationMs}"
                Ln.w("StaleFrameGuard: silent touch loss detected on display=${signal.displayId} ($reason)")
                DisplayInputDiagRing.recordFrameGuardEvent(
                    source = "StaleFrameGuard",
                    event = "silent_touch_unresponsive",
                    displayId = signal.displayId,
                    status = verdict.status.name,
                    errorCode = verdict.errorCode,
                    recoveryAction = "ASYNC_INPUT_RECOVER",
                    recoveryResult = null,
                    frameId = metrics.producedFrameSeq,
                    recoveryAttempts = verdict.recoveryAttempts,
                    recoveryBudget = verdict.recoveryBudget,
                    reason = reason,
                )
                runCatching { onSilentTouchUnresponsive(signal.displayId, reason) }
                    .onFailure { Ln.w("StaleFrameGuard: onSilentTouchUnresponsive callback failed: ${it.message}") }
            }
        } else if (!verdict.allowBusinessInput) {
            silentTouchDetector.reset()
        }
    }

    private fun applyVerdict(
        verdict: FrameHealthVerdict,
        onVerdict: ((FrameHealthVerdict) -> Unit)?,
        displayId: Int,
    ): FrameHealthVerdict {
        val prevStatus = lastVerdict?.status
        lastVerdict = verdict
        if (verdict.status != prevStatus && verdict.status != FrameHealthStatus.OK) {
            Ln.w(
                "StaleFrameGuard triage: status=${verdict.status}, code=${verdict.errorCode}, " +
                    "action=${verdict.recoveryAction}, attempts=${verdict.recoveryAttempts}/${verdict.recoveryBudget}, " +
                    "detail=${verdict.detail}",
            )
        }
        if ((verdict.status != prevStatus && verdict.status != FrameHealthStatus.OK) ||
            verdict.recoveryAction != RecoveryAction.NONE
        ) {
            DisplayInputDiagRing.recordFrameGuardEvent(
                source = "StaleFrameGuard",
                event = "stale_frame_verdict",
                displayId = displayId,
                status = verdict.status.name,
                errorCode = verdict.errorCode,
                recoveryAction = verdict.recoveryAction.name,
                recoveryResult = null,
                frameId = verdict.producedFrameSeq,
                recoveryAttempts = verdict.recoveryAttempts,
                recoveryBudget = verdict.recoveryBudget,
                reason = verdict.detail,
            )
        }
        onVerdict?.invoke(verdict)
        return verdict
    }

    private fun observe(displayId: Int): Observation? =
        when (val occupancy = ActivityUtils.probeDisplay(displayId)) {
            DisplayOccupancy.Empty -> Observation.GONE
            DisplayOccupancy.Unknown -> Observation.STILL_THERE
            is DisplayOccupancy.Occupied -> {
                // 任务还挂在屏上但进程没了：被 kill 的应用不会来收自己的窗口
                val topPackage = occupancy.topPackage
                if (topPackage == null) Observation.STILL_THERE else observeProcess(topPackage)
            }
        }

    private fun observeProcess(packageName: String): Observation? {
        val alive = observeProcessAlive(packageName) ?: return null
        return if (!alive) Observation.GONE else Observation.STILL_THERE
    }

    private fun observeProcessAlive(packageName: String): Boolean? {
        val now = SystemClock.elapsedRealtime()
        if (!livenessBackoff.shouldProbe(now, packageName)) return null
        val alive = ProcessLiveness.probe(packageName) != ProcessLiveness.DEAD
        livenessBackoff.recordResult(now, packageName, alive)
        return alive
    }

    /** 一轮开始时屏上已经空着就直接换：上一轮收尾后退出的应用，轮询要 1.5s 才认得出来 */
    fun blankIfVacant() {
        val displayId = BackgroundDisplay.displayId()
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return
        val frameCount = NativeBridgeLib.getFrameCount()
        if (ActivityUtils.probeDisplay(displayId) != DisplayOccupancy.Empty) return
        if (NativeBridgeLib.blankFrame(frameCount)) {
            Ln.i("StaleFrameGuard: display $displayId is vacant at run start, frame buffer blanked")
        }
    }

    /**
     * 强杀完占着 [displayId] 的 [killedPackage] 后调，会阻塞到画面停稳：返回后的截图不该再是它的画面
     * 屏上换了别人就不动，它会自己出帧
     */
    fun blankAfterKill(displayId: Int, killedPackage: String) {
        if (displayId == DefaultDisplayConfig.DISPLAY_NONE) return
        if (displayId != BackgroundDisplay.displayId()) return
        val startedMs = SystemClock.elapsedRealtime()
        val settledCount = awaitFramesSettled(startedMs) ?: return
        val occupancy = ActivityUtils.probeDisplay(displayId)
        if (occupancy is DisplayOccupancy.Occupied && occupancy.topPackage != killedPackage) return
        if (NativeBridgeLib.blankFrame(settledCount)) {
            Ln.i(
                "StaleFrameGuard: $killedPackage on display $displayId was force-stopped, " +
                    "frame buffer blanked after ${SystemClock.elapsedRealtime() - startedMs}ms"
            )
        }
    }

    /** 强杀返回后窗口还要播完退场动画，那几帧画的仍是它；一直有帧就是另有东西在画，返回 null 交给轮询 */
    private fun awaitFramesSettled(startedMs: Long): Long? {
        val settle = FrameSettleDetector(
            quietMs = SETTLE_QUIET_MS,
            timeoutMs = SETTLE_TIMEOUT_MS,
            startCount = NativeBridgeLib.getFrameCount(),
            startMs = startedMs,
        )
        while (true) {
            SystemClock.sleep(SETTLE_POLL_MS)
            when (settle.sample(NativeBridgeLib.getFrameCount(), SystemClock.elapsedRealtime())) {
                FrameSettleDetector.State.SETTLED -> return settle.frameCount
                FrameSettleDetector.State.TIMED_OUT -> return null
                FrameSettleDetector.State.WAITING -> Unit
            }
        }
    }

    /**
     * 将 [ActivityUtils.TargetWindowVerification] 安全映射为帧健康分诊的 `targetOnExpectedDisplay`：
     * - 仅当确实观测到错屏或不可见（`mismatchReason != null`）时才返回 `false`；
     * - 当 `verifyTargetWindow` 在受限 ROM / 云手机 API 29 上能力受限（`mismatchReason == null && !matched`）时
     *   返回 `null`（未知），绝不误杀正常业务输入；
     * - 若仅返回 `MISMATCH_TARGET_NOT_FOUND`（无主屏/他屏归属实锤）且处于 API <= 29 或虚拟屏已有真实活跃帧，
     *   同样降级为 `null` 防误杀。
     */
    internal fun resolveTargetOnExpectedDisplay(
        verification: ActivityUtils.TargetWindowVerification?,
        sdkInt: Int,
        producedFrameSeq: Long,
        isBlankSeeded: Boolean,
    ): Boolean? {
        if (verification == null) return null
        if (verification.matched) return true
        val mismatch = verification.mismatchReason ?: return null
        if (mismatch == ActivityUtils.MISMATCH_TARGET_NOT_FOUND &&
            (sdkInt <= AndroidVersions.API_29_ANDROID_10 || (producedFrameSeq > 0L && !isBlankSeeded))
        ) {
            return null
        }
        return false
    }
}

/**
 * 停帧进程探活指数退避状态机（纯 JVM 可测）：
 * - 首检、切包、帧号恢复推进或检测到进程死亡时立即回到 [initialIntervalMs]（1s），不拖慢崩溃置黑；
 * - 静止界面连续探测进程仍存活时按 1s -> 2s -> 4s -> 8s -> 15s 退避，大幅压低后台探活频率。
 */
internal class LivenessProbeBackoff(
    private val initialIntervalMs: Long = StaleFrameGuard.LIVENESS_INITIAL_INTERVAL_MS,
    private val maxIntervalMs: Long = StaleFrameGuard.LIVENESS_MAX_INTERVAL_MS,
) {
    private var lastCheckedMs: Long = 0L
    private var hasChecked: Boolean = false
    private var currentIntervalMs: Long = initialIntervalMs.coerceAtLeast(1L)
    private var lastPackage: String? = null

    fun currentIntervalMs(): Long = currentIntervalMs

    fun reset() {
        lastCheckedMs = 0L
        hasChecked = false
        currentIntervalMs = initialIntervalMs.coerceAtLeast(1L)
        lastPackage = null
    }

    fun shouldProbe(nowMs: Long, packageName: String): Boolean {
        if (!hasChecked || packageName != lastPackage) {
            currentIntervalMs = initialIntervalMs.coerceAtLeast(1L)
            return true
        }
        return (nowMs - lastCheckedMs) >= currentIntervalMs
    }

    fun recordResult(nowMs: Long, packageName: String, alive: Boolean) {
        lastCheckedMs = nowMs
        hasChecked = true
        lastPackage = packageName
        val floor = initialIntervalMs.coerceAtLeast(1L)
        val ceil = maxIntervalMs.coerceAtLeast(floor)
        currentIntervalMs = if (alive) {
            (currentIntervalMs * 2L).coerceAtMost(ceil)
        } else {
            floor
        }
    }
}
