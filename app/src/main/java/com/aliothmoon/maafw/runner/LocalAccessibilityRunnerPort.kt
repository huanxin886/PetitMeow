package com.aliothmoon.maafw.runner

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.accessibility.AccessibilityControllerBridge
import com.aliothmoon.maafw.accessibility.CustomControllerNative
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.maa.MaaAgentClientLibrary
import com.aliothmoon.maafw.maa.MaaAgentClientLoader
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.maa.PetitInProcAgentLoader
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.AgentLaunchException
import com.aliothmoon.maafw.remote.AgentLaunchRequest
import com.aliothmoon.maafw.remote.AgentOutputBatcher
import com.aliothmoon.maafw.remote.AgentRuntimeDescriptor
import com.aliothmoon.maafw.remote.AgentRuntimeEntry
import com.aliothmoon.maafw.remote.AgentSession
import com.aliothmoon.maafw.remote.ExecAgentHost
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.service.RunForegroundService
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import com.sun.jna.Pointer
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import java.io.File
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * App 进程内无障碍 + MediaProjection 执行器（[RunnerPort] 实现）。
 *
 * 100% 复用 MaaFramework、PP-OCRv6、`overrides/` 三层资源包与 `location: nativeLibs` C++ Agent
 * （`libpetit_agent.so`）。
 * 关键差异：
 * - 普通 App 进程无权写 `/data/local/tmp`，加载前必须将 `jna.tmpdir` 设为 `context.cacheDir`。
 * - 仅支持前台主屏模式；若用户停留在后台虚拟屏选项，本轮自动回退为前台模式并记日志提示。
 * - 通过 `libcustom_controller.so` 的 C++ `MaaCustomControllerCallbacks` 桥接截图与无障碍手势，
 *   避免逐帧截图走 JNA Callback 开销。
 */
class LocalAccessibilityRunnerPort(
    context: Context,
    private val installer: PiInstaller,
    private val runMode: () -> RunMode,
    private val debugMode: () -> Boolean,
    private val saveOnError: () -> Boolean,
    /** 本地视觉推理线程预算（0=自动取 <=50% 上限；null 表示兼容不注入） */
    private val inferenceThreadsProvider: () -> Int? = { null },
    /** 本地视觉推理计算后端（auto/ncnn/cpu；null 表示兼容不注入） */
    private val inferenceEpProvider: () -> InferenceEp? = { null },
    /** ARM64 中核能效亲和性开关（PETIT_CPU_AFFINITY，null 表示兼容不注入由 C++ 默认开启） */
    private val aiCpuAffinityProvider: () -> Boolean? = { null },
    /** NCNN 计算精度开关（PETIT_NCNN_FP16，true=自动 FP16，false=FP32 兼容，null 表示兼容不注入） */
    private val aiNcnnFp16Provider: () -> Boolean? = { null },
    /** 保守并存灰度开关：手机极速模型（PETIT_EXPERIMENTAL_MOBILE_MODELS，默认关闭） */
    private val experimentalMobileModelsProvider: () -> Boolean = { false },
    /** 分模型生效精度映射（按资源包动态扫描回退后的规范小写值） */
    private val modelPrecisionsProvider: () -> Map<String, String> = { emptyMap() },
    /** 鱼影暗夜 LUT 预处理配置快照（默认关闭不注入环境变量） */
    private val fishDetLutProvider: () -> FishDetLutConfig? = { null },
    /** 视觉遥测双开关门控（主遥测 + 二级优化均开启时返回 true，默认严格关闭） */
    private val visionTelemetryCaptureEnabled: () -> Boolean = { false },
) : RunnerPort {

    private val appContext = context.applicationContext
    private val apkPath = appContext.applicationInfo.sourceDir
    private val nativeLibraryDir = appContext.applicationInfo.nativeLibraryDir

    private val _state = MutableStateFlow(RunnerState())
    override val state: StateFlow<RunnerState> = _state.asStateFlow()

    // 后台节流或高频 Agent 输出期间回调只能 tryEmit，有限缓冲 + DROP_OLDEST 会丢失 CONFIG_ACK / METRIC / ExecutionFinished；
    // 对齐 MaaFrameworkRunnerPort 使用无界按需增长缓冲。
    private val _events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = Int.MAX_VALUE)
    override val events: Flow<RunnerEventEnvelope> = _events.asSharedFlow()

    /**
     * 进程内无障碍 Agent 输出批聚合中继：
     * - stdout 结构化回执先直通 [onImmediateLine]（绝不等待批窗口延迟）；
     * - 普通日志行经 [AgentOutputBatcher] 攒批后再投递到 [_events]，缓解无障碍后台节流时的背压风暴。
     */
    internal class InProcOutputRelay(
        private val onImmediateLine: (line: String, fromStderr: Boolean) -> Unit,
        private val onBatchedOutput: (batch: String, fromStderr: Boolean) -> Unit,
    ) : AutoCloseable {
        private val flusher = Executors.newSingleThreadScheduledExecutor { target ->
            Thread(target, "local-inproc-agent-out-flush").apply { isDaemon = true }
        }
        private val stdoutBatcher = AgentOutputBatcher(false, flusher, onBatchedOutput)
        private val stderrBatcher = AgentOutputBatcher(true, flusher, onBatchedOutput)

        fun accept(line: String, fromStderr: Boolean) {
            runCatching { onImmediateLine(line, fromStderr) }
                .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: immediate agent output handler failed") }
            if (fromStderr) stderrBatcher.add(line) else stdoutBatcher.add(line)
        }

        fun flush() {
            stdoutBatcher.flush()
            stderrBatcher.flush()
        }

        override fun close() {
            flush()
            flusher.shutdownNow()
        }
    }

    internal class RunState(val executionId: String) {
        val lock = Any()
        /** 串行保护 stop_signal.json 的写/清与 failureStopRequested 判断，避免并发停机竞态覆写首因信号。 */
        val stopSignalLock = Any()
        private val nativeBarrierLock = ReentrantLock()
        private val nativeCallsDrained = nativeBarrierLock.newCondition()
        private var nativeHandlesSealed = false
        private var inFlightNativeCalls = 0

        val terminalCommitted = AtomicBoolean(false)
        val workerFinalizing = AtomicBoolean(false)
        val stopRequested = AtomicBoolean(false)
        val failureStopRequested = AtomicBoolean(false)
        val failureStopCode = AtomicReference<String?>(null)
        val failureStopReason = AtomicReference<String?>(null)
        val failureStopOrigin = AtomicReference(StopOrigin.BUSINESS_FAILURE)
        val currentTaskLabel = AtomicReference<String?>(null)
        val resultChannel = AtomicReference<AgentResultChannel?>(null)

        @Volatile
        var tasker: Pointer? = null

        @Volatile
        var coordinator: RunDispatchCoordinator? = null

        /** 采集截帧用：worker 建好 controller 后挂上，收尾时清掉；不参与生命周期决策 */
        @Volatile
        var controller: Pointer? = null

        @Volatile
        var inProcAgents: List<PetitInProcAgentSession> = emptyList()

        @Volatile
        var watchdogJob: kotlinx.coroutines.Job? = null

        /** 租约释放完成信号：供紧邻新一轮 start() 有限等待旧 worker 完成收尾，避免瞬间拒单。 */
        val leaseReleased = CompletableDeferred<Unit>()

        /** 看门狗判定无响应中止时的单调时钟（ms）；用于极端卡死线程的超时租约兜底回收。 */
        @Volatile
        var abortedAtElapsedMs: Long = 0L

        @Volatile
        var leaseReclaimJob: kotlinx.coroutines.Job? = null

        fun isAnyStopRequested(): Boolean = stopRequested.get() || failureStopRequested.get()

        fun isTerminalOrStopped(): Boolean = terminalCommitted.get() || isAnyStopRequested()

        fun inFlightNativeCallsCount(): Int = nativeBarrierLock.withLock { inFlightNativeCalls }

        fun attachController(handle: Pointer) {
            nativeBarrierLock.withLock {
                if (nativeHandlesSealed || workerFinalizing.get()) return
                synchronized(lock) {
                    controller = handle
                }
            }
        }

        fun attachTasker(handle: Pointer) {
            nativeBarrierLock.withLock {
                if (nativeHandlesSealed || workerFinalizing.get()) return
                synchronized(lock) {
                    tasker = handle
                }
            }
        }

        fun hasTaskerHandle(): Boolean = nativeBarrierLock.withLock {
            !nativeHandlesSealed && !workerFinalizing.get() && tasker != null
        }

        /** 在句柄读屏障保护下借用 `controller` 执行 native 调用；已封禁或置空时返回 `null`。 */
        inline fun <T> withControllerHandle(block: (Pointer) -> T): T? {
            val handle = acquireControllerHandle() ?: return null
            return try {
                block(handle)
            } finally {
                releaseNativeCall()
            }
        }

        /** 在句柄读屏障保护下借用 `tasker` 执行 native 调用；已封禁或置空时返回 `null`。 */
        inline fun <T> withTaskerHandle(block: (Pointer) -> T): T? {
            val handle = acquireTaskerHandle() ?: return null
            return try {
                block(handle)
            } finally {
                releaseNativeCall()
            }
        }

        @PublishedApi
        internal fun acquireControllerHandle(): Pointer? = nativeBarrierLock.withLock {
            if (nativeHandlesSealed || workerFinalizing.get()) return null
            val handle = controller ?: return null
            inFlightNativeCalls += 1
            handle
        }

        @PublishedApi
        internal fun acquireTaskerHandle(): Pointer? = nativeBarrierLock.withLock {
            if (nativeHandlesSealed || workerFinalizing.get()) return null
            val handle = tasker ?: return null
            inFlightNativeCalls += 1
            handle
        }

        @PublishedApi
        internal fun releaseNativeCall() {
            nativeBarrierLock.withLock {
                if (inFlightNativeCalls > 0) {
                    inFlightNativeCalls -= 1
                }
                if (inFlightNativeCalls == 0) {
                    nativeCallsDrained.signalAll()
                }
            }
        }

        /**
         * 原子封禁并置空对外暴露的 native 句柄，随后阻塞等待全部在途跨线程 native 调用归零（P1-03 / V14a）。
         * 必须在 `MaaTaskerDestroy` / `MaaControllerDestroy` / `releaseControllerContext` 前调用，杜绝并发 Native UAF。
         */
        fun sealHandlesAndAwaitInFlightCalls() {
            nativeBarrierLock.withLock {
                nativeHandlesSealed = true
                synchronized(lock) {
                    tasker = null
                    coordinator = null
                    controller = null
                }
                while (inFlightNativeCalls > 0) {
                    nativeCallsDrained.awaitUninterruptibly()
                }
            }
        }

        fun applyStopStateToCoordinator(target: RunDispatchCoordinator) {
            if (failureStopRequested.get()) {
                target.markBusinessFailureStopRequested(
                    errorCode = failureStopCode.get().orEmpty().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED },
                    reason = failureStopReason.get().orEmpty(),
                    origin = failureStopOrigin.get(),
                )
            } else if (stopRequested.get()) {
                target.markUserStopRequested()
            }
        }
    }

    private val watchdogScope = CoroutineScope(
        SupervisorJob() + MaaDispatchers.IO + CoroutineExceptionHandler { _, e ->
            Timber.e(e, "accessibility runner watchdog failed")
        },
    )

    @Volatile
    private var worker: ExecutorService = newWorker()

    /** 最近一次加载的 MaaResource 路径列表与热更包指纹，便于感知热更版本变更并记录重建。 */
    @Volatile
    private var loadedResourcePaths: List<String> = emptyList()

    @Volatile
    private var loadedHotfixFingerprint: String? = null

    private val lifecycleLock = Any()
    private val activeRun = AtomicReference<RunState?>(null)

    /**
     * Native lease held from run acquisition until the worker thread finishes destroying its own C++ handles.
     * Prevents a new run from mutating process-global MaaGlobalSetOption / ScreenCaptureSession while an aborted
     * previous worker is still unwinding native calls, while keeping native destruction strictly on the owning worker.
     */
    private val nativeLeaseHolder = AtomicReference<RunState?>(null)

    internal var onCancelGestures: () -> Unit = { AccessibilityHelperService.cancelActiveGestures() }
    internal var onStopCapture: () -> Unit = { ScreenCaptureSession.stopCapture(clearConsent = false) }
    internal var libraryProvider: () -> MaaFrameworkLibrary? = { MaaFrameworkLoader.library }
    internal var clockMs: () -> Long = { System.nanoTime() / 1_000_000L }
    internal var nativeLeaseDrainTimeoutMs: Long = NATIVE_LEASE_DRAIN_TIMEOUT_MS
    internal var staleLeaseReclaimTimeoutMs: Long = STALE_LEASE_RECLAIM_TIMEOUT_MS
    internal var saveCachedImageOp: (MaaFrameworkLibrary, Pointer, String) -> Boolean = { lib, ctrl, path ->
        MaaNativeHelpers.saveCachedImage(lib, ctrl, path) { e ->
            Timber.w(e, "LocalAccessibilityRunnerPort: saveCurrentFrame failed")
        }
    }

    internal fun activeRunForTest(): RunState? = activeRun.get()
    internal fun nativeLeaseHolderForTest(): RunState? = nativeLeaseHolder.get()

    private val agentRuntimes: List<AgentRuntimeEntry> by lazy {
        runCatching { AgentRuntimeDescriptor.readFromApk(apkPath)?.runtimes }
            .onFailure { Timber.w(it, "Failed to read agent runtime descriptor") }
            .getOrNull()
            .orEmpty()
    }

    private fun agentName(index: Int): String? = agentRuntimes.getOrNull(index)?.name

    internal fun tryAcquireRun(plan: RunPlan, executionId: String): RunState? = synchronized(lifecycleLock) {
        if (_state.value.phase.isBusy || activeRun.get() != null || nativeLeaseHolder.get() != null) {
            return@synchronized null
        }
        val run = RunState(executionId)
        activeRun.set(run)
        nativeLeaseHolder.set(run)
        _state.value = RunnerState(
            phase = RunnerPhase.Preparing,
            activeExecution = ActiveExecution(
                executionId = executionId,
                runConfigurationId = plan.runConfigurationId,
                currentTaskName = null,
                completedTaskCount = 0,
                totalTaskCount = plan.tasks.size,
                taskResults = emptyList(),
                taskLabels = plan.taskLabelMap(),
                taskInstanceLabels = plan.taskInstanceLabelMap(),
            ),
            latestResult = null,
        )
        run
    }

    internal suspend fun awaitLingeringNativeLeaseIfNeeded(executionId: String): Boolean {
        val lingering = nativeLeaseHolder.get() ?: return true
        if (_state.value.phase.isBusy || activeRun.get() != null) return false
        if (lingering.terminalCommitted.get() || lingering.workerFinalizing.get()) {
            if (lingering.abortedAtElapsedMs > 0L &&
                staleLeaseReclaimTimeoutMs > 0L &&
                (clockMs() - lingering.abortedAtElapsedMs) >= staleLeaseReclaimTimeoutMs
            ) {
                Timber.w(
                    "LocalAccessibilityRunnerPort: reclaiming expired native lease before start(%s) (prev=%s)",
                    executionId,
                    lingering.executionId,
                )
                releaseNativeLease(lingering)
                return nativeLeaseHolder.get() == null
            }
            withTimeoutOrNull(nativeLeaseDrainTimeoutMs) {
                lingering.leaseReleased.await()
            }
        }
        return nativeLeaseHolder.get() == null
    }

    private fun releaseNativeLease(run: RunState) {
        run.leaseReclaimJob?.cancel()
        run.leaseReclaimJob = null
        synchronized(lifecycleLock) {
            nativeLeaseHolder.compareAndSet(run, null)
        }
        run.leaseReleased.complete(Unit)
    }

    override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
        if (_state.value.phase.isBusy || activeRun.get() != null) {
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_reject_already_running))
        }
        if (!awaitLingeringNativeLeaseIfNeeded(executionId)) {
            Timber.w("LocalAccessibilityRunnerPort: rejecting start(%s) while previous worker still holds native lease", executionId)
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_reject_already_running))
        }
        if (!AccessibilityHelperService.isConnected.value) {
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_backend_accessibility_not_enabled))
        }
        if (!ScreenCaptureSession.hasPermission()) {
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_backend_accessibility_capture_denied))
        }

        val piRoot = runCatching { withContext(MaaDispatchers.IO) { installer.installedDir() } }
            .getOrElse {
                return RunnerCommandResult.Rejected(uiTextFromFramework(it.message ?: it.javaClass.simpleName), it)
            }

        val run = tryAcquireRun(plan, executionId)
            ?: return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_reject_already_running))

        if (runMode() == RunMode.BACKGROUND) {
            emit(
                executionId,
                null,
                RunnerEvent.Log("Accessibility backend supports foreground mode only; falling back to foreground display."),
            )
        }

        return try {
            // Android 14-16 要求在 getMediaProjection() 前激活带 mediaProjection 类型的 FGS
            RunForegroundService.start(appContext, requireMediaProjection = true)
            // 只等不判的话，FGS 被拒/还没起来时 startCapture 会在 Android 14 上报
            // SecurityException，被 runCatching 吞成 false，整轮只剩一个笼统的 CONTROLLER_CONNECT
            if (!waitForMediaProjectionFgs()) {
                throw IllegalStateException(
                    "MediaProjection foreground service not ready within ${FGS_READY_TIMEOUT_MS}ms",
                )
            }
            val safeInsets = PetitAgentEnv.readForegroundSafeInsets(appContext)
            val isDebug = debugMode()
            val isSaveOnError = saveOnError()
            startWatchdog(run)
            worker.execute {
                executeOnWorker(run, plan, piRoot, safeInsets, isDebug, isSaveOnError)
            }
            RunnerCommandResult.Accepted
        } catch (cancel: CancellationException) {
            RunForegroundService.clearPendingMediaProjectionHandshake()
            releaseNativeLease(run)
            finishRun(run, ExecutionResult.Cancelled(emptyList()))
            throw cancel
        } catch (t: Throwable) {
            RunForegroundService.clearPendingMediaProjectionHandshake()
            val reason = uiTextFromFramework(t.message ?: t.javaClass.simpleName)
            releaseNativeLease(run)
            finishRun(run, ExecutionResult.Failed(reason))
            RunnerCommandResult.Rejected(reason, t)
        }
    }

    /**
     * 训练数据采集：把当前缓存帧写成 PNG
     *
     * 无障碍后端的帧同样进 MaaFramework 的 image buffer，所以直接走 `MaaControllerCachedImage`，
     * 不需要另开 MediaProjection 或启用每帧 RGB→BGR 转换。
     */
    override suspend fun saveCurrentFrame(path: String): Boolean = withContext(MaaDispatchers.IO) {
        if (path.isBlank()) return@withContext false
        val lib = libraryProvider() ?: return@withContext false
        val run = activeRun.get() ?: return@withContext false
        run.withControllerHandle { ctrl ->
            saveCachedImageOp(lib, ctrl, path)
        } ?: false
    }

    override suspend fun stop(): RunnerCommandResult {
        val run = activeRun.get()
        if (run == null || !_state.value.phase.isBusy) {
            return RunnerCommandResult.Accepted
        }
        run.stopRequested.set(true)
        synchronized(run.lock) {
            run.coordinator?.markUserStopRequested()
        }
        _state.update { current ->
            if (current.activeExecution?.executionId == run.executionId && current.phase.isBusy) {
                current.copy(phase = RunnerPhase.Stopping)
            } else {
                current
            }
        }
        if (activeRun.get() === run) {
            // 立刻抬起并取消所有活跃无障碍笔画，防止卡死长按
            onCancelGestures()
        }
        withContext(MaaDispatchers.IO) {
            // 首因已锁定 BUSINESS_FAILURE 时，迟到的用户 stop() 绝不覆写 stop_signal.json，防止 C++ Agent 误报为用户取消
            synchronized(run.stopSignalLock) {
                if (!run.failureStopRequested.get()) {
                    run.resultChannel.get()?.writeStopSignal(
                        executionId = run.executionId,
                        stopOrigin = StopOrigin.USER_CANCEL.name,
                        errorCode = "TASK_CANCELLED",
                        reason = "",
                    )
                }
            }
            run.inProcAgents.forEach { it.requestStop() }
            val lib = libraryProvider()
            if (lib != null && activeRun.get() === run) {
                run.withTaskerHandle { tsk ->
                    if (activeRun.get() === run) {
                        runCatching { lib.MaaTaskerPostStop(tsk) }
                            .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: MaaTaskerPostStop failed") }
                    }
                }
            }
        }
        return RunnerCommandResult.Accepted
    }

    override suspend fun stopForFailure(
        errorCode: String,
        reason: String,
        stopOrigin: StopOrigin,
    ): RunnerCommandResult = stopForFailureInternal(
        expectedExecutionId = null,
        errorCode = errorCode,
        reason = reason,
        stopOrigin = stopOrigin,
    )

    override suspend fun stopForFailure(
        expectedExecutionId: String,
        errorCode: String,
        reason: String,
        stopOrigin: StopOrigin,
    ): RunnerCommandResult = stopForFailureInternal(
        expectedExecutionId = expectedExecutionId,
        errorCode = errorCode,
        reason = reason,
        stopOrigin = stopOrigin,
    )

    private suspend fun stopForFailureInternal(
        expectedExecutionId: String?,
        errorCode: String,
        reason: String,
        stopOrigin: StopOrigin,
    ): RunnerCommandResult {
        val run = activeRun.get()
        if (run == null || !_state.value.phase.isBusy) {
            return RunnerCommandResult.Accepted
        }
        if (expectedExecutionId != null && run.executionId != expectedExecutionId) {
            Timber.d(
                "LocalAccessibilityRunnerPort: ignoring stale stopForFailure for %s (active=%s)",
                expectedExecutionId,
                run.executionId,
            )
            return RunnerCommandResult.Accepted
        }
        val normalized = RunOutcomeMapper.normalizeFailureStop(errorCode, reason, stopOrigin)
        val normalizedCode = normalized.errorCode
        val normalizedOrigin = normalized.stopOrigin
        run.failureStopRequested.set(true)
        run.failureStopCode.compareAndSet(null, normalizedCode)
        if (normalized.reason.isNotEmpty()) {
            run.failureStopReason.compareAndSet(null, normalized.reason)
        }
        run.failureStopOrigin.set(normalizedOrigin)
        synchronized(run.lock) {
            run.coordinator?.markBusinessFailureStopRequested(normalizedCode, normalized.reason, normalizedOrigin)
        }
        _state.update { current ->
            if (current.activeExecution?.executionId == run.executionId && current.phase.isBusy) {
                current.copy(phase = RunnerPhase.Stopping)
            } else {
                current
            }
        }
        if (activeRun.get() === run) {
            onCancelGestures()
        }
        val effectiveCode = run.failureStopCode.get() ?: normalizedCode
        val effectiveReason = run.failureStopReason.get().orEmpty()
        withContext(MaaDispatchers.IO) {
            // 在 requestStop / MaaTaskerPostStop 之前落盘停止归因信号，避免 C++ Agent 将业务熔断误写为 TASK_CANCELLED
            synchronized(run.stopSignalLock) {
                run.resultChannel.get()?.writeStopSignal(
                    executionId = run.executionId,
                    stopOrigin = normalizedOrigin.name,
                    errorCode = effectiveCode,
                    reason = effectiveReason,
                )
            }
            run.inProcAgents.forEach { it.requestStop() }
            val lib = libraryProvider()
            if (lib != null && activeRun.get() === run) {
                run.withTaskerHandle { tsk ->
                    if (activeRun.get() === run) {
                        runCatching { lib.MaaTaskerPostStop(tsk) }
                            .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: MaaTaskerPostStop(failure) failed") }
                    }
                }
            }
        }
        return RunnerCommandResult.Accepted
    }

    /** 等 FGS 就绪；返回 false 表示超时，调用方必须当成失败而不是继续往下跑 */
    private suspend fun waitForMediaProjectionFgs(): Boolean {
        val deadline = System.currentTimeMillis() + FGS_READY_TIMEOUT_MS
        while (!RunForegroundService.isMediaProjectionActive && System.currentTimeMillis() < deadline) {
            delay(30L)
        }
        return RunForegroundService.isMediaProjectionActive
    }

    private fun executeOnWorker(
        run: RunState,
        plan: RunPlan,
        piRoot: File,
        safeInsets: PetitAgentEnv.SafeInsets,
        debug: Boolean,
        saveOnError: Boolean,
    ) {
        val executionId = run.executionId
        var resource: Pointer? = null
        var controller: Pointer? = null
        var controllerAddr = 0L
        var tasker: Pointer? = null
        val activeAgents = mutableListOf<Pair<Pointer, AgentSession>>()
        val inProcAgents = mutableListOf<PetitInProcAgentSession>()
        val inProcOutputRelays = mutableListOf<InProcOutputRelay>()
        val taskResults = mutableListOf<TaskResult>()
        val resultChannel = AgentResultChannel(File(appContext.cacheDir, "petit-run-results")).also {
            it.ensureReadyAndPrune()
            it.clearStopSignal()
        }
        synchronized(run.stopSignalLock) {
            run.resultChannel.set(resultChannel)
            // 若在 worker 建好 resultChannel 之前已收到停机请求，立即补写对应的 stop_signal.json
            if (run.failureStopRequested.get()) {
                resultChannel.writeStopSignal(
                    executionId = executionId,
                    stopOrigin = run.failureStopOrigin.get().name,
                    errorCode = run.failureStopCode.get().orEmpty().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED },
                    reason = run.failureStopReason.get().orEmpty(),
                )
            } else if (run.stopRequested.get()) {
                resultChannel.writeStopSignal(
                    executionId = executionId,
                    stopOrigin = StopOrigin.USER_CANCEL.name,
                    errorCode = "TASK_CANCELLED",
                    reason = "",
                )
            }
        }
        val coordinator = RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = 0L,
            strictDisplayGeneration = false,
        )
        synchronized(run.lock) {
            run.coordinator = coordinator
            run.applyStopStateToCoordinator(coordinator)
        }

        val sink = MaaFrameworkLibrary.MaaEventCallback { _, message, details, _ ->
            val msg = message.orEmpty()
            val det = details.orEmpty()
            val event = when {
                msg.isEmpty() -> RunnerEvent.MalformedCallback(det)
                else -> FocusParser.parse(msg, det)?.let { RunnerEvent.Focus(it, det) }
                    ?: RunnerEvent.Callback(msg, det)
            }
            emit(executionId, run.currentTaskLabel.get(), event)
        }

        var finalResult: ExecutionResult = ExecutionResult.Failed(uiTextOf(R.string.msg_fail_default))
        try {
            val jnaTmp = File(appContext.cacheDir, "jna-tmp").apply { mkdirs() }
            MaaFrameworkLoader.configureTmpDir(jnaTmp.absolutePath)
            val lib = MaaFrameworkLoader.library
            if (lib == null) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.FRAMEWORK_NOT_LOADED))
                return
            }

            applyGlobalOptions(lib, AppPaths.LOG_DIR.absolutePath, debug, saveOnError)

            com.aliothmoon.maafw.maa.MaaResourceInferenceConfig.pinOpenMpRuntimeIfNcnn {
                Timber.w("LocalAccessibilityRunnerPort: %s", it)
            }
            resource = lib.MaaResourceCreate()
            if (resource == null) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.RESOURCE_CREATE))
                return
            }
            lib.MaaResourceAddSink(resource, sink, null)
            if (!com.aliothmoon.maafw.maa.MaaResourceInferenceConfig.configure(lib, resource)) {
                Timber.e("LocalAccessibilityRunnerPort: MaaResourceSetOption rejected NCNN")
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.RESOURCE_OPTION))
                return
            }

            val basePaths = plan.resourceBundlePaths().map { File(piRoot, it).absolutePath }
            val bundlePaths = PetitAgentEnv.appendOverridesLayer(piRoot, basePaths)
            val currentHotfixFingerprint = HotfixOverlayManager.combinedOverlayFingerprint(piRoot)
            if (loadedResourcePaths != bundlePaths || loadedHotfixFingerprint != currentHotfixFingerprint) {
                Timber.i(
                    "LocalAccessibilityRunnerPort: loading fresh MaaResource (hotfix=%s -> %s, bundles=%d)",
                    loadedHotfixFingerprint?.take(12) ?: "none",
                    currentHotfixFingerprint?.take(12) ?: "none",
                    bundlePaths.size,
                )
            }
            for (path in bundlePaths) {
                if (run.isTerminalOrStopped()) {
                    finalResult = if (run.failureStopRequested.get()) {
                        ExecutionResult.CompletedWithFailures(
                            taskResults = emptyList(),
                            errorCode = run.failureStopCode.get() ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                            stopOrigin = run.failureStopOrigin.get(),
                        )
                    } else {
                        ExecutionResult.Cancelled(emptyList())
                    }
                    return
                }
                val id = lib.MaaResourcePostBundle(resource, path)
                if (id == INVALID_ID || lib.MaaResourceWait(resource, id) != MaaStatus.SUCCEEDED) {
                    loadedResourcePaths = emptyList()
                    loadedHotfixFingerprint = null
                    Timber.e("LocalAccessibilityRunnerPort: resource load failed: %s", path)
                    finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.RESOURCE_LOAD))
                    return
                }
            }
            loadedResourcePaths = bundlePaths
            loadedHotfixFingerprint = currentHotfixFingerprint

            if (plan.agents.isNotEmpty()) {
                val resolvedInProc = PetitInProcAgentLoader.resolveForRun()
                val inProcLib = resolvedInProc?.lib
                val agentLib = MaaAgentClientLoader.library
                val allCanUseInProc = inProcLib != null && plan.agents.all {
                    PetitInProcAgentSession.isPetitAgentExecutable(it.childExec, it.childArgs)
                }
                if (agentLib == null && !allCanUseInProc) {
                    finalResult = ExecutionResult.Failed(uiTextOf(R.string.msg_fail_agent_launch_any))
                    return
                }
                val saltSynced = PetitAgentEnv.syncAccountSaltToPiRoot(
                    piRoot = piRoot,
                    sourceSaltFile = AccountScopedStatsBus.ensureSaltFile(),
                )
                val petitEnv = PetitAgentEnv.build(
                    backend = RemoteBackend.ACCESSIBILITY,
                    runMode = RunMode.FOREGROUND,
                    piRoot = piRoot,
                    foregroundSafeInsets = safeInsets,
                    inferenceThreads = inferenceThreadsProvider(),
                    inferenceEp = inferenceEpProvider(),
                    aiCpuAffinity = aiCpuAffinityProvider(),
                    aiNcnnFp16 = aiNcnnFp16Provider(),
                    experimentalMobileModels = experimentalMobileModelsProvider(),
                    modelPrecisions = modelPrecisionsProvider(),
                    displayDpi = PetitAgentEnv.readForegroundDisplayDpi(appContext),
                    displayShortSide = PetitAgentEnv.readForegroundDisplayShortSide(appContext),
                    accountSaltFile = if (saltSynced) PetitAgentEnv.accountSaltFile(piRoot).absolutePath else null,
                    multiAccountStatsEnabled = AccountScopedStatsBus.registryState.value.multiAccountEnabled,
                    fishDetLut = fishDetLutProvider(),
                    debugMode = debug,
                    traceId = TraceContext.sanitizeTraceId(plan.traceId) ?: TraceContext.generateTraceId(),
                    spanId = TraceContext.sanitizeSpanId(plan.spanId) ?: TraceContext.generateSpanId(),
                    runId = executionId,
                    visionTelemetryCaptureEnabled = visionTelemetryCaptureEnabled(),
                )
                val mergedEnv = buildMap {
                    put(PiAgentEnv.USER_DATA_DIR_KEY, piRoot.absolutePath)
                    put(AgentResultChannel.ENV_RESULT_DIR, resultChannel.directoryPath())
                    putAll(plan.piEnv)
                    putAll(petitEnv)
                }
                val onAgentOutput: (String, Boolean) -> Unit = { line, fromStderr ->
                    if (!fromStderr) {
                        resultChannel.onDirectAgentOutput(line)
                    }
                    emit(executionId, run.currentTaskLabel.get(), RunnerEvent.AgentOutput(line, fromStderr))
                }
                val host = ExecAgentHost(
                    onOutput = onAgentOutput,
                    onExit = { exit ->
                        emit(
                            executionId,
                            run.currentTaskLabel.get(),
                            RunnerEvent.AgentExited(
                                index = exit.index,
                                exec = exit.executable,
                                exitCode = exit.exitCode,
                                crashReport = exit.crashReport,
                                name = agentName(exit.index),
                            ),
                        )
                    },
                )
                for ((index, agent) in plan.agents.withIndex()) {
                    if (inProcLib != null &&
                        PetitInProcAgentSession.isPetitAgentExecutable(agent.childExec, agent.childArgs)
                    ) {
                        val outputRelay = InProcOutputRelay(
                            onImmediateLine = { line, fromStderr ->
                                if (!fromStderr) {
                                    resultChannel.onDirectAgentOutput(line)
                                }
                            },
                            onBatchedOutput = { batch, fromStderr ->
                                emit(executionId, run.currentTaskLabel.get(), RunnerEvent.AgentOutput(batch, fromStderr))
                            },
                        )
                        val inProc = PetitInProcAgentSession.register(
                            lib = inProcLib,
                            resource = resource,
                            workingDir = piRoot.absolutePath,
                            piEnv = mergedEnv,
                            onOutputLine = outputRelay::accept,
                            context = appContext,
                            targetPackage = com.aliothmoon.maafw.remote.internal.AppWatchdog.targetPackage,
                            executableLabel = resolvedInProc.executableLabel,
                        )
                        if (inProc != null) {
                            inProcAgents += inProc
                            inProcOutputRelays += outputRelay
                            run.inProcAgents = inProcAgents.toList()
                            Timber.i("LocalAccessibilityRunnerPort: agent[%d] registered in-process (zero TCP loopback)", index)
                            emit(
                                executionId,
                                run.currentTaskLabel.get(),
                                RunnerEvent.AgentConnected(index, plan.agents.size, inProc.executable, agentName(index)),
                            )
                            continue
                        }
                        outputRelay.close()
                        Timber.w("LocalAccessibilityRunnerPort: agent[%d] in-process register failed, falling back to TCP", index)
                    }
                    val rpcLib = agentLib
                    if (rpcLib == null) {
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val client = rpcLib.MaaAgentClientCreateTcp(0)
                    if (client == null || rpcLib.MaaAgentClientBindResource(client, resource).toInt() == 0) {
                        client?.let(rpcLib::MaaAgentClientDestroy)
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val identifier = readIdentifier(lib, rpcLib, client)
                    if (identifier == null) {
                        rpcLib.MaaAgentClientDestroy(client)
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val session = try {
                        host.launch(
                            AgentLaunchRequest(
                                index = index,
                                agent = AgentPayload(agent.childExec, agent.childArgs),
                                identifier = identifier,
                                apkPath = apkPath,
                                nativeLibraryDir = nativeLibraryDir,
                                workingDir = piRoot.absolutePath,
                                piEnv = mergedEnv,
                            ),
                        )
                    } catch (e: AgentLaunchException) {
                        Timber.e(e, "LocalAccessibilityRunnerPort: agent[%d] launch failed", index)
                        rpcLib.MaaAgentClientDestroy(client)
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val connectOutcome = awaitAgentConnect(run, rpcLib, client, session)
                    if (connectOutcome != AgentConnectOutcome.CONNECTED) {
                        Timber.w(
                            "LocalAccessibilityRunnerPort: agent[%d] connect failed (%s): %s",
                            index,
                            connectOutcome,
                            agent.childExec,
                        )
                        runCatching { session.close() }
                        rpcLib.MaaAgentClientDestroy(client)
                        finalResult = when {
                            run.failureStopRequested.get() -> ExecutionResult.CompletedWithFailures(
                                taskResults = emptyList(),
                                errorCode = run.failureStopCode.get() ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                                stopOrigin = run.failureStopOrigin.get(),
                            )
                            connectOutcome == AgentConnectOutcome.CANCELLED || run.stopRequested.get() ->
                                ExecutionResult.Cancelled(emptyList())
                            else -> ExecutionResult.Failed(agentFailureText(index))
                        }
                        return
                    }
                    rpcLib.MaaAgentClientSetTimeout(client, AGENT_REQUEST_TIMEOUT_MS)
                    activeAgents += client to session
                    emit(
                        executionId,
                        run.currentTaskLabel.get(),
                        RunnerEvent.AgentConnected(index, plan.agents.size, session.executable, agentName(index)),
                    )
                }
            }

            if (!CustomControllerNative.loaded) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.CONTROLLER_CREATE))
                return
            }
            val bridge = AccessibilityControllerBridge(appContext)
            controllerAddr = CustomControllerNative.createController(bridge)
            if (controllerAddr == 0L) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.CONTROLLER_CREATE))
                return
            }
            controller = Pointer(controllerAddr)
            run.attachController(controller)
            lib.MaaControllerAddSink(controller, sink, null)
            val connId = lib.MaaControllerPostConnection(controller)
            if (connId == INVALID_ID || lib.MaaControllerWait(controller, connId) != MaaStatus.SUCCEEDED) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.CONTROLLER_CONNECT))
                return
            }

            tasker = lib.MaaTaskerCreate()
            if (tasker == null) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.TASKER_CREATE))
                return
            }
            lib.MaaTaskerAddSink(tasker, sink, null)
            lib.MaaTaskerAddContextSink(tasker, sink, null)
            if (lib.MaaTaskerBindResource(tasker, resource).toInt() == 0 ||
                lib.MaaTaskerBindController(tasker, controller).toInt() == 0 ||
                lib.MaaTaskerInited(tasker).toInt() == 0
            ) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.TASKER_BIND))
                return
            }
            run.attachTasker(tasker)

            val agentLib = MaaAgentClientLoader.library
            if (agentLib != null) {
                for ((client, _) in activeAgents) {
                    val ok = agentLib.MaaAgentClientRegisterResourceSink(client, resource).toInt() != 0 &&
                        agentLib.MaaAgentClientRegisterControllerSink(client, controller).toInt() != 0 &&
                        agentLib.MaaAgentClientRegisterTaskerSink(client, tasker).toInt() != 0
                    if (!ok) {
                        finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.AGENT_SINKS))
                        return
                    }
                }
            }

            if (run.terminalCommitted.get()) {
                return
            }
            _state.update { current ->
                if (current.activeExecution?.executionId == executionId && current.phase == RunnerPhase.Preparing) {
                    current.copy(phase = RunnerPhase.Running)
                } else {
                    current
                }
            }

            finalResult = executeTaskLoop(
                lib = lib,
                tasker = tasker,
                plan = plan,
                coordinator = coordinator,
                resultChannel = resultChannel,
                hasAgents = activeAgents.isNotEmpty() || inProcAgents.isNotEmpty(),
                flushAgents = {
                    activeAgents.forEach { (_, session) -> runCatching { session.flushOutput() } }
                    inProcOutputRelays.forEach { relay -> runCatching { relay.flush() } }
                },
                releaseTouches = { if (activeRun.get() === run) onCancelGestures() },
                taskResultsOut = taskResults,
                runState = run,
            )
        } catch (t: Throwable) {
            Timber.e(t, "LocalAccessibilityRunnerPort: execution error")
            finalResult = ExecutionResult.Failed(
                uiTextFromFramework(t.message ?: t.javaClass.simpleName),
                taskResults.toList(),
            )
        } finally {
            finalizeWorkerRun(run, finalResult) {
                val lib = MaaFrameworkLoader.library
                val agentLib = MaaAgentClientLoader.library
                activeAgents.forEach { (_, session) -> runCatching { session.flushOutput() } }
                inProcOutputRelays.forEach { relay -> runCatching { relay.flush() } }
                // 必须先断开并销毁 agent（它们会对已登记的 resource/controller/tasker 执行 remove_sink）
                activeAgents.forEach { (client, session) ->
                    if (agentLib != null) {
                        runCatching { agentLib.MaaAgentClientDisconnect(client) }
                        runCatching { agentLib.MaaAgentClientDestroy(client) }
                    }
                    runCatching { session.close() }
                }
                if (lib != null && tasker != null) {
                    runCatching { lib.MaaTaskerDestroy(tasker) }
                }
                // 进程内自定义 Action 必须在 MaaTaskerDestroy 之后、MaaResourceDestroy 之前注销
                inProcAgents.forEach { runCatching { it.close() } }
                run.inProcAgents = emptyList()
                // 在 finishRun 发送 ExecutionFinished 之前刷空并释放批聚合中继线程，确保尾部日志不丢失且不漏线程
                inProcOutputRelays.forEach { relay -> runCatching { relay.close() } }
                inProcOutputRelays.clear()
                if (lib != null && controller != null) {
                    runCatching { lib.MaaControllerDestroy(controller) }
                }
                if (controllerAddr != 0L) {
                    CustomControllerNative.releaseControllerContext(controllerAddr)
                }
                if (lib != null && resource != null) {
                    runCatching { lib.MaaResourceDestroy(resource) }
                }
            }
        }
    }

    internal fun finalizeWorkerRun(
        run: RunState,
        finalResult: ExecutionResult,
        destroyNativeResources: () -> Unit,
    ) {
        run.workerFinalizing.set(true)
        if (activeRun.get() === run) {
            onCancelGestures()
        }
        run.watchdogJob?.cancel()
        run.watchdogJob = null
        // 置空对外句柄并等待全部在途 native 调用（saveCurrentFrame / stop / stopForFailure / watchdog）归零后再销毁
        run.sealHandlesAndAwaitInFlightCalls()
        try {
            destroyNativeResources()
        } finally {
            // 无论正常结束还是异常中止，在释放 nativeLeaseHolder 前清理 stop_signal.json 防止污染下一轮
            synchronized(run.stopSignalLock) {
                run.resultChannel.getAndSet(null)?.clearStopSignal()
            }
            // Stop ScreenCaptureSession only if this run is still active: a late worker waking up after
            // watchdog abort must never tear down a newer run's capture session.
            if (activeRun.get() === run) {
                onStopCapture()
            }
            // Release native lease under lifecycleLock and notify waiters before committing Idle
            // so an immediate next start() is never spuriously rejected.
            releaseNativeLease(run)
            finishRun(run, finalResult)
        }
    }

    private fun awaitAgentConnect(
        run: RunState,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
        session: AgentSession,
    ): AgentConnectOutcome = MaaNativeHelpers.awaitAgentConnect(
        agentLib = agentLib,
        client = client,
        session = session,
        timeoutMillis = AGENT_CONNECT_TIMEOUT_MS,
        stopRequested = run::isAnyStopRequested,
    )

    private fun readIdentifier(
        lib: MaaFrameworkLibrary,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
    ): String? = MaaNativeHelpers.readIdentifier(lib, agentLib, client)

    private fun applyGlobalOptions(
        lib: MaaFrameworkLibrary,
        logDir: String,
        debug: Boolean,
        saveOnError: Boolean,
    ) = MaaNativeHelpers.applyGlobalOptions(
        lib = lib,
        logDir = logDir,
        debug = debug,
        saveOnError = saveOnError,
        applyDebugModeFlag = true,
    )

    private fun agentFailureText(index: Int): UiText {
        val entry = agentRuntimes.getOrNull(index)
        return uiTextOf(R.string.msg_fail_agent_launch, agentLabel(entry?.name, entry?.executable.orEmpty(), index))
    }

    private inline fun updateExecution(
        executionId: String,
        crossinline transform: (ActiveExecution) -> ActiveExecution,
    ) {
        _state.update { current ->
            val active = current.activeExecution ?: return@update current
            if (active.executionId != executionId) return@update current
            current.copy(activeExecution = transform(active))
        }
    }

    internal fun finishRun(
        run: RunState,
        result: ExecutionResult,
        cancelActivePlatformHandles: Boolean = false,
    ): Boolean {
        if (!run.terminalCommitted.compareAndSet(false, true)) return false
        val wasActive = synchronized(lifecycleLock) {
            activeRun.compareAndSet(run, null)
        }
        // AR-068：逻辑终结提交后立即封口 runState 停止位与 coordinator，防止被看门狗中止的旧 worker 醒来后继续派发后续任务。
        when (result) {
            is ExecutionResult.Cancelled -> run.stopRequested.set(true)
            is ExecutionResult.Failed, is ExecutionResult.CompletedWithFailures -> {
                if (!run.stopRequested.get()) {
                    run.failureStopRequested.set(true)
                    run.failureStopCode.compareAndSet(null, result.errorCode ?: RunErrorCode.FRAMEWORK_TASK_FAILED)
                    run.failureStopOrigin.set(
                        result.stopOrigin.takeIf { it != StopOrigin.NONE && it != StopOrigin.USER_CANCEL }
                            ?: StopOrigin.BUSINESS_FAILURE,
                    )
                }
            }
            is ExecutionResult.Completed -> Unit
        }
        synchronized(run.lock) {
            run.coordinator?.let { run.applyStopStateToCoordinator(it) }
        }
        run.watchdogJob?.cancel()
        run.watchdogJob = null
        if (cancelActivePlatformHandles && wasActive) {
            onCancelGestures()
            onStopCapture()
        }
        emit(run.executionId, run.currentTaskLabel.get(), RunnerEvent.ExecutionFinished(result))
        _state.update { current ->
            if (current.activeExecution?.executionId != run.executionId) return@update current
            RunnerState(phase = RunnerPhase.Idle, latestResult = result)
        }
        return true
    }

    /**
     * 无障碍执行端的权威任务派发循环（与特权路径共用 [RunDispatchCoordinator] 与 [AgentResultChannel]），
     * 供 [executeOnWorker] 直接调用，亦供 JVM 回归单测在无 Android 框架依赖下覆盖真实无障碍派发路径。
     */
    internal fun executeTaskLoop(
        lib: MaaFrameworkLibrary,
        tasker: Pointer,
        plan: RunPlan,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        flushAgents: () -> Unit = {},
        releaseTouches: () -> Unit = {},
        taskResultsOut: MutableList<TaskResult> = mutableListOf(),
        receiptWaitMs: Long = AgentResultChannel.DEFAULT_RECEIPT_WAIT_MS,
        runState: RunState? = activeRun.get(),
    ): ExecutionResult {
        val executionId = coordinator.executionId
        val taskLabels = plan.taskLabelMap()
        val instanceLabels = plan.taskInstanceLabelMap()

        fun resolveLabel(spec: DispatchTaskSpec, item: SharedTaskQueueItem): String =
            instanceLabels[spec.taskInstanceId]?.takeIf(String::isNotBlank)
                ?: item.displayLabel.takeIf(String::isNotBlank)
                ?: taskLabels[spec.taskName]?.takeIf(String::isNotBlank)
                ?: spec.taskName

        fun recordOutcome(outcome: TaskOutcomeWire, label: String) {
            val taskResult = outcome.toTaskResult()
            taskResultsOut += taskResult
            updateExecution(executionId) {
                it.copy(
                    currentTaskName = outcome.taskName,
                    currentTaskInstanceId = outcome.taskInstanceId,
                    completedTaskCount = taskResultsOut.size,
                    taskResults = taskResultsOut.toList(),
                    stopOrigin = coordinator.stopOrigin,
                    primaryErrorCode = coordinator.primaryErrorCode,
                    primaryCauseEventId = coordinator.primaryCauseEventId,
                )
            }
            emit(
                executionId,
                label,
                RunnerEvent.TaskFinished(
                    index = outcome.index,
                    success = outcome.success,
                    cancelled = outcome.cancelled,
                    taskInstanceId = outcome.taskInstanceId,
                    taskAttempt = outcome.taskAttempt,
                    outcome = TaskOutcome.fromWire(outcome.outcome),
                    errorCode = outcome.errorCode,
                    causeEventId = outcome.causeEventId,
                    eventId = outcome.eventId,
                    sourceSeq = outcome.sourceSeq,
                    lastStage = outcome.lastStage,
                    message = outcome.message,
                    evidence = outcome.evidence,
                ),
            )
        }

        val queueItems = plan.tasks.map { task ->
            SharedTaskQueueItem(
                taskName = task.taskName,
                entry = task.entry,
                pipelineOverrides = task.pipelineOverrides,
                taskInstanceId = task.taskInstanceId,
                taskAttempt = task.taskAttempt,
                providesWorldReady = task.providesWorldReady,
                requiresWorldReady = task.requiresWorldReady,
                taskCategory = task.taskCategory,
                displayLabel = task.label,
            )
        }

        val summary = SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = tasker,
            tasks = queueItems,
            resilienceConfig = QueueResilienceConfig(
                continueOnFailure = plan.continueOnFailure,
                maxConsecutiveFailures = plan.maxConsecutiveFailures,
            ),
            coordinator = coordinator,
            resultChannel = resultChannel,
            hasAgents = hasAgents,
            receiptWaitMs = receiptWaitMs,
            logTag = "LocalAccessibilityRunnerPort",
            recoveryPolicy = AppRecoveryPolicyConfig(
                // 无障碍后端仅运行于物理主屏 Display #0，严禁触发后台虚拟屏 L4 重启与主世界虚拟屏短路
                autoRelaunchEnabled = false,
                autoRelaunchMaxAttempts = AppRecoveryPolicyConfig.clampMaxAttempts(plan.autoRelaunchMaxAttempts),
                skipStartAppWhenInWorld = false,
                autoRelaunchOnUnexpectedTaskFailure = false,
                autoRelaunchResetAttemptsOnRecovery = false,
            ),
            hooks = object : SharedTaskQueueHooks {
                override fun isTerminated(): Boolean = runState?.terminalCommitted?.get() == true

                override fun syncStopState(coordinator: RunDispatchCoordinator) {
                    runState?.applyStopStateToCoordinator(coordinator)
                }

                override fun isAnyStopRequested(coordinator: RunDispatchCoordinator): Boolean =
                    runState?.isAnyStopRequested() == true ||
                        coordinator.isUserStopRequested() ||
                        coordinator.isFailureStopRequested()

                override fun onTaskStarting(spec: DispatchTaskSpec, item: SharedTaskQueueItem, totalTasks: Int) {
                    val label = resolveLabel(spec, item)
                    runState?.currentTaskLabel?.set(label)
                    updateExecution(executionId) {
                        it.copy(
                            currentTaskName = spec.taskName,
                            currentTaskInstanceId = spec.taskInstanceId,
                            totalTaskCount = totalTasks,
                        )
                    }
                    emit(
                        executionId,
                        label,
                        RunnerEvent.Progress(
                            taskName = spec.taskName,
                            completed = spec.index,
                            total = totalTasks,
                            taskInstanceId = spec.taskInstanceId,
                            taskAttempt = spec.taskAttempt,
                        ),
                    )
                }

                override fun onTaskSettled(spec: DispatchTaskSpec, item: SharedTaskQueueItem, outcome: TaskOutcomeWire) {
                    val label = resolveLabel(spec, item)
                    runState?.currentTaskLabel?.set(label)
                    recordOutcome(outcome, label)
                }

                override fun releaseTouchesSafely(coordinator: RunDispatchCoordinator) {
                    runCatching(releaseTouches).onFailure { err ->
                        Timber.w(err, "LocalAccessibilityRunnerPort: touch cleanup failed")
                        coordinator.recordCleanupError("touchCleanup: ${err.message ?: err.javaClass.simpleName}")
                    }
                }

                override fun flushAgents() {
                    flushAgents.invoke()
                }

                override fun logWarn(message: String) {
                    Timber.w("%s", message)
                }
            },
        )

        return RunOutcomeMapper.mapRunSummary(
            summary = summary,
            fallbackTaskResults = taskResultsOut.toList(),
            resolveAgentLaunchFailure = { idx -> agentFailureText(idx ?: 0) },
        )
    }

    /**
     * 运行期看门狗
     *
     * `MaaTaskerWait` 没有超时参数（C API 只提供状态查询），native 一侧死锁时 worker
     * 线程永不返回，`finally` 不执行、phase 永卡 Running，之后所有启动都被拒。
     * 这里定期反问 `MaaTaskerRunning`：连续两次答「没在跑」就强制收尾并换掉 worker。
     *
     * 只有明确的 false 才算数：问不出来（binder 超时/native 报错）时不能据此判死。
     */
    private fun startWatchdog(run: RunState) {
        run.watchdogJob?.cancel()
        run.watchdogJob = watchdogScope.launch {
            var deadStreak = 0
            while (isActive) {
                delay(WATCHDOG_INTERVAL_MS)
                if (activeRun.get() !== run || run.terminalCommitted.get() || run.workerFinalizing.get()) {
                    return@launch
                }
                if (!_state.value.phase.isBusy) return@launch
                val lib = libraryProvider() ?: continue
                if (!run.hasTaskerHandle()) continue
                val probe = withTimeoutOrNull(WATCHDOG_QUERY_TIMEOUT_MS) {
                    withContext(MaaDispatchers.IO) {
                        run.withTaskerHandle { tsk ->
                            val isRunning = runCatching { lib.MaaTaskerRunning(tsk).toInt() != 0 }.getOrNull()
                            when (isRunning) {
                                true -> WatchdogProbeResult.Running
                                false -> WatchdogProbeResult.NotRunning
                                null -> WatchdogProbeResult.Failed
                            }
                        } ?: WatchdogProbeResult.HandleUnavailable
                    }
                }
                when (probe) {
                    WatchdogProbeResult.HandleUnavailable -> continue
                    WatchdogProbeResult.Running -> deadStreak = 0
                    WatchdogProbeResult.NotRunning -> {
                        if (++deadStreak < WATCHDOG_DEAD_STREAK) continue
                        abortUnresponsive(run)
                        return@launch
                    }

                    // 探针本身连续超时同属卡死：只兜 false 会漏掉「binder/native 一起挂」那种，
                    // 那时 MaaTaskerRunning 根本回不来。阈值放宽一拍避免瞬时抖动
                    WatchdogProbeResult.Failed, null -> {
                        if (++deadStreak < WATCHDOG_UNRESPONSIVE_STREAK) continue
                        Timber.w(
                            "accessibility runner: tasker never answered for %d probes, forcing abort (%s)",
                            deadStreak,
                            run.executionId,
                        )
                        abortUnresponsive(run)
                        return@launch
                    }
                }
            }
        }
    }

    /**
     * Watchdog deems the tasker unresponsive: commit logical terminal state and recycle the worker
     * without destroying native C++ pointers from the watchdog thread.
     * Native handle destruction and native lease release stay exclusively on the owning worker thread
     * after native calls unwind, preventing Native UAF / SIGSEGV.
     */
    internal fun abortUnresponsive(run: RunState): Boolean {
        if (run.workerFinalizing.get()) return false
        // 先经读屏障与读写锁安全唤醒可能阻塞在 C++ 睡眠或 MaaTaskerWait 的旧 worker，促使其尽快退出并释放租约
        run.inProcAgents.forEach { runCatching { it.requestStop() } }
        libraryProvider()?.let { lib ->
            run.withTaskerHandle { tsk ->
                runCatching { lib.MaaTaskerPostStop(tsk) }
                    .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: abortUnresponsive MaaTaskerPostStop failed") }
            }
        }
        val committed = finishRun(
            run = run,
            result = ExecutionResult.Failed(uiTextOf(R.string.msg_fail_runner_unresponsive)),
            cancelActivePlatformHandles = true,
        )
        if (committed) {
            run.abortedAtElapsedMs = clockMs()
            synchronized(run.stopSignalLock) {
                run.resultChannel.get()?.writeStopSignal(
                    executionId = run.executionId,
                    stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
                    errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED,
                    reason = "runner_unresponsive",
                )
            }
            scheduleStaleLeaseReclaim(run)
            recycleWorker()
        }
        return committed
    }

    /** 极端情况下被中止旧 worker 永久卡死于不可中断原生调用时，超过保底窗口后回收陈旧租约防止 App 永久拒单。 */
    private fun scheduleStaleLeaseReclaim(run: RunState) {
        val timeoutMs = staleLeaseReclaimTimeoutMs
        if (timeoutMs <= 0L) return
        run.leaseReclaimJob?.cancel()
        run.leaseReclaimJob = watchdogScope.launch {
            delay(timeoutMs)
            if (nativeLeaseHolder.get() === run && !run.workerFinalizing.get()) {
                Timber.w(
                    "LocalAccessibilityRunnerPort: reclaiming stale native lease after %dms from wedged worker (%s)",
                    timeoutMs,
                    run.executionId,
                )
                releaseNativeLease(run)
            }
        }
    }

    private fun newWorker(): ExecutorService = Executors.newSingleThreadExecutor { r ->
        Thread(r, "local-accessibility-runner").apply { isDaemon = true }
    }

    /**
     * 换掉 worker 线程池
     *
     * 旧线程可能还卡在 MaaTaskerWait 上（native 调用不可中断），单线程池不会再有
     * 空闲线程执行新任务。旧池只 shutdown 不 await，让它自然结束。
     */
    private fun recycleWorker() {
        val old = worker
        worker = newWorker()
        old.shutdown()
    }

    private fun emit(executionId: String, taskLabel: String?, event: RunnerEvent) {
        _events.tryEmit(RunnerEventEnvelope(executionId, taskLabel, event))
    }

    private enum class WatchdogProbeResult {
        Running,
        NotRunning,
        Failed,
        HandleUnavailable,
    }

    companion object {
        private const val INVALID_ID = 0L
        private const val FGS_READY_TIMEOUT_MS = 2_000L
        private const val NATIVE_LEASE_DRAIN_TIMEOUT_MS = 3_000L
        private const val STALE_LEASE_RECLAIM_TIMEOUT_MS = 15_000L
        private const val AGENT_CONNECT_TIMEOUT_MS = 30_000L
        private const val AGENT_REQUEST_TIMEOUT_MS = -1L

        /** 看门狗自检间隔；与 native 查询的超时分开：查询本身也可能卡 */
        private const val WATCHDOG_INTERVAL_MS = 5_000L
        private const val WATCHDOG_QUERY_TIMEOUT_MS = 3_000L

        /** 连续几次「没在跑」才判死；两次约 10s，既不被瞬时抖动误伤，也不至于拖太久 */
        private const val WATCHDOG_DEAD_STREAK = 2

        /** 连续几次探针超时才判死；比 false 多一拍，避免一次 binder 抖动就回收 */
        private const val WATCHDOG_UNRESPONSIVE_STREAK = 3
    }
}
