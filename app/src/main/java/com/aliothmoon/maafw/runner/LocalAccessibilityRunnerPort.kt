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
import com.aliothmoon.maafw.maa.MaaGlobalOption
import com.aliothmoon.maafw.maa.MaaLoggingLevel
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.maa.PetitInProcAgentLoader
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.AgentLaunchException
import com.aliothmoon.maafw.remote.AgentLaunchRequest
import com.aliothmoon.maafw.remote.AgentRuntimeDescriptor
import com.aliothmoon.maafw.remote.AgentRuntimeEntry
import com.aliothmoon.maafw.remote.AgentSession
import com.aliothmoon.maafw.remote.ExecAgentHost
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.service.RunForegroundService
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.sun.jna.Memory
import com.sun.jna.Pointer
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.BufferOverflow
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
import kotlinx.serialization.json.JsonArray
import timber.log.Timber
import java.io.File
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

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
    /** 本地视觉推理计算后端（auto/nnapi/xnnpack/cpu/ncnn；null 表示兼容不注入） */
    private val inferenceEpProvider: () -> InferenceEp? = { null },
    /** 分模型生效精度映射（按资源包动态扫描回退后的规范小写值） */
    private val modelPrecisionsProvider: () -> Map<String, String> = { emptyMap() },
    /** 鱼影暗夜 LUT 预处理配置快照（默认关闭不注入环境变量） */
    private val fishDetLutProvider: () -> FishDetLutConfig? = { null },
) : RunnerPort {

    private val appContext = context.applicationContext
    private val apkPath = appContext.applicationInfo.sourceDir
    private val nativeLibraryDir = appContext.applicationInfo.nativeLibraryDir

    private val _state = MutableStateFlow(RunnerState())
    override val state: StateFlow<RunnerState> = _state.asStateFlow()

    private val _events = MutableSharedFlow<RunnerEventEnvelope>(
        extraBufferCapacity = 256,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    override val events: Flow<RunnerEventEnvelope> = _events.asSharedFlow()

    internal class RunState(val executionId: String) {
        val lock = Any()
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

        fun isAnyStopRequested(): Boolean = stopRequested.get() || failureStopRequested.get()

        fun isTerminalOrStopped(): Boolean = terminalCommitted.get() || isAnyStopRequested()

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

    override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
        if (_state.value.phase.isBusy || activeRun.get() != null) {
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_reject_already_running))
        }
        if (nativeLeaseHolder.get() != null) {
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
            RunForegroundService.start(appContext)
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
            nativeLeaseHolder.compareAndSet(run, null)
            finishRun(run, ExecutionResult.Cancelled(emptyList()))
            throw cancel
        } catch (t: Throwable) {
            val reason = uiTextFromFramework(t.message ?: t.javaClass.simpleName)
            nativeLeaseHolder.compareAndSet(run, null)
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
        val lib = MaaFrameworkLoader.library ?: return@withContext false
        val run = activeRun.get() ?: return@withContext false
        val ctrl = synchronized(run.lock) { run.controller } ?: return@withContext false
        val buffer = lib.MaaImageBufferCreate() ?: return@withContext false
        try {
            if (lib.MaaControllerCachedImage(ctrl, buffer).toInt() == 0) return@withContext false
            if (lib.MaaImageBufferIsEmpty(buffer).toInt() != 0) return@withContext false
            val size = lib.MaaImageBufferGetEncodedSize(buffer)
            if (size <= 0) return@withContext false
            val data = lib.MaaImageBufferGetEncoded(buffer) ?: return@withContext false
            File(path).apply { parentFile?.mkdirs() }.writeBytes(data.getByteArray(0, size.toInt()))
            true
        } catch (e: Throwable) {
            Timber.w(e, "LocalAccessibilityRunnerPort: saveCurrentFrame failed")
            false
        } finally {
            runCatching { lib.MaaImageBufferDestroy(buffer) }
        }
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
            run.inProcAgents.forEach { it.requestStop() }
            val lib = MaaFrameworkLoader.library
            val tsk = synchronized(run.lock) { run.tasker }
            if (lib != null && tsk != null && activeRun.get() === run) {
                runCatching { lib.MaaTaskerPostStop(tsk) }
                    .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: MaaTaskerPostStop failed") }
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
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedOrigin = if (stopOrigin == StopOrigin.NONE || stopOrigin == StopOrigin.USER_CANCEL) {
            StopOrigin.BUSINESS_FAILURE
        } else {
            stopOrigin
        }
        run.failureStopRequested.set(true)
        run.failureStopCode.compareAndSet(null, normalizedCode)
        if (reason.isNotBlank()) {
            run.failureStopReason.compareAndSet(null, reason.trim())
        }
        run.failureStopOrigin.set(normalizedOrigin)
        synchronized(run.lock) {
            run.coordinator?.markBusinessFailureStopRequested(normalizedCode, reason, normalizedOrigin)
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
        withContext(MaaDispatchers.IO) {
            run.inProcAgents.forEach { it.requestStop() }
            val lib = MaaFrameworkLoader.library
            val tsk = synchronized(run.lock) { run.tasker }
            if (lib != null && tsk != null && activeRun.get() === run) {
                runCatching { lib.MaaTaskerPostStop(tsk) }
                    .onFailure { Timber.w(it, "LocalAccessibilityRunnerPort: MaaTaskerPostStop(failure) failed") }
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
        val taskResults = mutableListOf<TaskResult>()
        val resultChannel = AgentResultChannel(File(appContext.cacheDir, "petit-run-results")).also {
            it.ensureReadyAndPrune()
        }
        run.resultChannel.set(resultChannel)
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

            resource = lib.MaaResourceCreate()
            if (resource == null) {
                finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.RESOURCE_CREATE))
                return
            }
            lib.MaaResourceAddSink(resource, sink, null)

            val basePaths = plan.resourceBundlePaths().map { File(piRoot, it).absolutePath }
            val bundlePaths = PetitAgentEnv.appendOverridesLayer(piRoot, basePaths)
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
                    Timber.e("LocalAccessibilityRunnerPort: resource load failed: %s", path)
                    finalResult = ExecutionResult.Failed(prepareFailureText(PrepareFailureCode.RESOURCE_LOAD))
                    return
                }
            }

            if (plan.agents.isNotEmpty()) {
                val inProcLib = PetitInProcAgentLoader.library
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
                    modelPrecisions = modelPrecisionsProvider(),
                    displayDpi = PetitAgentEnv.readForegroundDisplayDpi(appContext),
                    displayShortSide = PetitAgentEnv.readForegroundDisplayShortSide(appContext),
                    accountSaltFile = if (saltSynced) PetitAgentEnv.accountSaltFile(piRoot).absolutePath else null,
                    multiAccountStatsEnabled = AccountScopedStatsBus.registryState.value.multiAccountEnabled,
                    fishDetLut = fishDetLutProvider(),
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
                        val inProc = PetitInProcAgentSession.register(
                            lib = inProcLib,
                            resource = resource,
                            workingDir = piRoot.absolutePath,
                            piEnv = mergedEnv,
                            onOutputLine = onAgentOutput,
                            context = appContext,
                            targetPackage = com.aliothmoon.maafw.remote.internal.AppWatchdog.targetPackage,
                        )
                        if (inProc != null) {
                            inProcAgents += inProc
                            run.inProcAgents = inProcAgents.toList()
                            Timber.i("LocalAccessibilityRunnerPort: agent[%d] registered in-process (zero TCP loopback)", index)
                            emit(
                                executionId,
                                run.currentTaskLabel.get(),
                                RunnerEvent.AgentConnected(index, plan.agents.size, inProc.executable, agentName(index)),
                            )
                            continue
                        }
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
                    val connected = awaitAgentConnect(run, rpcLib, client, session)
                    if (!connected) {
                        runCatching { session.close() }
                        rpcLib.MaaAgentClientDestroy(client)
                        finalResult = when {
                            run.failureStopRequested.get() -> ExecutionResult.CompletedWithFailures(
                                taskResults = emptyList(),
                                errorCode = run.failureStopCode.get() ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                                stopOrigin = run.failureStopOrigin.get(),
                            )
                            run.stopRequested.get() -> ExecutionResult.Cancelled(emptyList())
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
            synchronized(run.lock) { run.controller = controller }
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
            synchronized(run.lock) { run.tasker = tasker }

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
                flushAgents = { activeAgents.forEach { (_, session) -> runCatching { session.flushOutput() } } },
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
        synchronized(run.lock) {
            run.tasker = null
            run.coordinator = null
            run.controller = null
        }
        run.resultChannel.set(null)
        run.watchdogJob?.cancel()
        run.watchdogJob = null
        try {
            destroyNativeResources()
        } finally {
            // Stop ScreenCaptureSession only if this run is still active: a late worker waking up after
            // watchdog abort must never tear down a newer run's capture session.
            if (activeRun.get() === run) {
                onStopCapture()
            }
            // Release native lease before committing Idle so an immediate next start() is never spuriously rejected.
            nativeLeaseHolder.compareAndSet(run, null)
            finishRun(run, finalResult)
        }
    }

    private fun awaitAgentConnect(
        run: RunState,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
        session: AgentSession,
    ): Boolean {
        agentLib.MaaAgentClientSetTimeout(client, AGENT_CONNECT_STEP_MS)
        val deadline = System.currentTimeMillis() + AGENT_CONNECT_TIMEOUT_MS
        while (System.currentTimeMillis() < deadline) {
            if (run.isAnyStopRequested() || !session.isAlive()) return false
            if (agentLib.MaaAgentClientConnect(client).toInt() != 0) return true
            try {
                Thread.sleep(AGENT_CONNECT_POLL_MS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                return false
            }
        }
        return false
    }

    private fun readIdentifier(
        lib: MaaFrameworkLibrary,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
    ): String? {
        val buf = lib.MaaStringBufferCreate() ?: return null
        return try {
            if (agentLib.MaaAgentClientIdentifier(client, buf).toInt() == 0) {
                null
            } else {
                lib.MaaStringBufferGet(buf)?.takeIf(String::isNotEmpty)
            }
        } finally {
            lib.MaaStringBufferDestroy(buf)
        }
    }

    private fun applyGlobalOptions(
        lib: MaaFrameworkLibrary,
        logDir: String,
        debug: Boolean,
        saveOnError: Boolean,
    ) {
        val bytes = logDir.toByteArray(Charsets.UTF_8)
        val strMem = Memory(bytes.size.toLong().coerceAtLeast(1L)).apply {
            if (bytes.isNotEmpty()) write(0, bytes, 0, bytes.size)
        }
        lib.MaaGlobalSetOption(MaaGlobalOption.LOG_DIR, strMem, bytes.size.toLong())

        val intMem = Memory(4L).apply {
            setInt(0, if (debug) MaaLoggingLevel.INFO else MaaLoggingLevel.ERROR)
        }
        lib.MaaGlobalSetOption(MaaGlobalOption.STDOUT_LEVEL, intMem, 4L)

        val debugMem = Memory(1L).apply { setByte(0, if (debug) 1 else 0) }
        lib.MaaGlobalSetOption(MaaGlobalOption.DEBUG_MODE, debugMem, 1L)

        val saveErrMem = Memory(1L).apply { setByte(0, if (saveOnError) 1 else 0) }
        lib.MaaGlobalSetOption(MaaGlobalOption.SAVE_ON_ERROR, saveErrMem, 1L)
    }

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
        val wasActive = activeRun.compareAndSet(run, null)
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

        fun releaseTouchesSafely() {
            runCatching(releaseTouches).onFailure { err ->
                Timber.w(err, "LocalAccessibilityRunnerPort: touch cleanup failed")
                coordinator.recordCleanupError("touchCleanup: ${err.message ?: err.javaClass.simpleName}")
            }
        }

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

        fun isTerminated(): Boolean = runState?.terminalCommitted?.get() == true

        val resilience = QueueResilienceTracker(
            QueueResilienceConfig(
                continueOnFailure = plan.continueOnFailure,
                maxConsecutiveFailures = plan.maxConsecutiveFailures,
            ),
        )

        for ((index, task) in plan.tasks.withIndex()) {
            // AR-068：看门狗或外部已逻辑终结本次运行时，旧 worker 必须立即封口退出，严禁继续 PostTask 或发触控。
            if (isTerminated()) {
                releaseTouchesSafely()
                lib.MaaTaskerPostStop(tasker)
                break
            }
            runState?.applyStopStateToCoordinator(coordinator)
            val fallbackDep = PetitTaskDependencyRegistry.resolve(task.taskName, task.entry)
            val resolvedInstanceId = coordinator.resolveTaskInstanceId(index, task.taskInstanceId, task.taskName)
            val spec = DispatchTaskSpec(
                index = index,
                taskName = task.taskName,
                entry = task.entry,
                taskInstanceId = resolvedInstanceId,
                taskAttempt = task.taskAttempt.coerceAtLeast(1),
                providesWorldReady = task.providesWorldReady || fallbackDep.providesWorldReady,
                requiresWorldReady = task.requiresWorldReady || fallbackDep.requiresWorldReady,
                taskCategory = if (task.taskCategory != TaskCategory.BUSINESS) {
                    task.taskCategory
                } else {
                    fallbackDep.category
                },
            )
            val label = instanceLabels[resolvedInstanceId]?.takeIf(String::isNotBlank)
                ?: task.label.takeIf(String::isNotBlank)
                ?: taskLabels[task.taskName]?.takeIf(String::isNotBlank)
                ?: task.taskName

            var decision = coordinator.evaluateBeforeDispatch(spec, 0L)
            if (decision is DispatchDecision.RequireLiveWorldProbe) {
                val probeInstanceId = "$executionId:world_probe:${spec.index}"
                val probeFile = resultChannel.prepareForTask(
                    executionId = executionId,
                    taskInstanceId = probeInstanceId,
                    taskAttempt = 1,
                    displayGeneration = 0L,
                    taskName = WORLD_PROBE_ENTRY,
                    entry = WORLD_PROBE_ENTRY,
                )
                val probeId = lib.MaaTaskerPostTask(tasker, WORLD_PROBE_ENTRY, WORLD_PROBE_OVERRIDE_JSON)
                if (probeId != INVALID_ID && (isTerminated() || runState?.isAnyStopRequested() == true || coordinator.isUserStopRequested() || coordinator.isFailureStopRequested())) {
                    lib.MaaTaskerPostStop(tasker)
                }
                val probeStatus = if (probeId == INVALID_ID) MaaStatus.FAILED else lib.MaaTaskerWait(tasker, probeId)
                flushAgents()
                // AR-067/068：世界探针返回后先检查逻辑终结并同步最新停止位到 coordinator，再裁决是否放行主任务。
                if (isTerminated()) {
                    releaseTouchesSafely()
                    lib.MaaTaskerPostStop(tasker)
                    break
                }
                runState?.applyStopStateToCoordinator(coordinator)
                val probeReceipt = if (probeId == INVALID_ID) {
                    null
                } else {
                    resultChannel.readReceipt(
                        executionId = executionId,
                        taskInstanceId = probeInstanceId,
                        taskAttempt = 1,
                        resultFile = probeFile,
                        awaitIfMissing = hasAgents,
                        maxWaitMs = receiptWaitMs,
                    )
                }
                if (isTerminated()) {
                    releaseTouchesSafely()
                    lib.MaaTaskerPostStop(tasker)
                    break
                }
                runState?.applyStopStateToCoordinator(coordinator)
                decision = coordinator.recordLiveWorldProbeResult(
                    task = spec,
                    probeTaskInstanceId = probeInstanceId,
                    frameworkStatus = probeStatus,
                    receipt = probeReceipt,
                    currentDisplayGeneration = 0L,
                )
            }

            when (decision) {
                DispatchDecision.CancelRun -> {
                    releaseTouchesSafely()
                    lib.MaaTaskerPostStop(tasker)
                    break
                }

                is DispatchDecision.BlockTask -> {
                    if (decision.needTouchCleanup) releaseTouchesSafely()
                    runState?.currentTaskLabel?.set(label)
                    recordOutcome(decision.outcome, label)
                    continue
                }

                DispatchDecision.ExecuteTask -> Unit
                DispatchDecision.RequireLiveWorldProbe -> Unit
            }

            if (isTerminated()) {
                releaseTouchesSafely()
                lib.MaaTaskerPostStop(tasker)
                break
            }

            runState?.currentTaskLabel?.set(label)
            updateExecution(executionId) {
                it.copy(
                    currentTaskName = task.taskName,
                    currentTaskInstanceId = resolvedInstanceId,
                    totalTaskCount = plan.tasks.size,
                )
            }
            emit(
                executionId,
                label,
                RunnerEvent.Progress(
                    taskName = task.taskName,
                    completed = index,
                    total = plan.tasks.size,
                    taskInstanceId = resolvedInstanceId,
                    taskAttempt = spec.taskAttempt,
                ),
            )

            val resultFile = resultChannel.prepareForTask(
                executionId = executionId,
                taskInstanceId = resolvedInstanceId,
                taskAttempt = spec.taskAttempt,
                displayGeneration = 0L,
                taskName = spec.taskName,
                entry = spec.entry,
            )

            val overrides = JsonArray(task.pipelineOverrides).toString()
            val taskId = lib.MaaTaskerPostTask(tasker, task.entry, overrides)
            if (taskId == INVALID_ID) {
                if (isTerminated()) {
                    releaseTouchesSafely()
                    lib.MaaTaskerPostStop(tasker)
                    break
                }
                runState?.applyStopStateToCoordinator(coordinator)
                val settled = coordinator.settlePostTaskRejected(spec, 0L)
                if (settled.needTouchCleanup) releaseTouchesSafely()
                recordOutcome(settled.outcome, label)
                if (settled.haltRemainingTasks || lib.MaaTaskerStopping(tasker).toInt() != 0) break
                continue
            }
            // v6.0 停机竞态防护（#1660 / 66ba63ed）：叫停若落在前置检查与 PostTask 之间，补发一次 PostStop
            if (isTerminated() || runState?.isAnyStopRequested() == true || coordinator.isUserStopRequested() || coordinator.isFailureStopRequested()) {
                lib.MaaTaskerPostStop(tasker)
            }

            val status = lib.MaaTaskerWait(tasker, taskId)
            flushAgents()
            if (isTerminated()) {
                releaseTouchesSafely()
                lib.MaaTaskerPostStop(tasker)
                break
            }
            runState?.applyStopStateToCoordinator(coordinator)
            val receipt = resultChannel.readReceipt(
                executionId = executionId,
                taskInstanceId = resolvedInstanceId,
                taskAttempt = spec.taskAttempt,
                resultFile = resultFile,
                awaitIfMissing = hasAgents,
                maxWaitMs = if (spec.providesWorldReady) {
                    receiptWaitMs
                } else {
                    minOf(receiptWaitMs, AgentResultChannel.DEFAULT_NON_WORLD_RECEIPT_WAIT_MS)
                },
            )

            val settled = coordinator.settleExecutedTask(
                task = spec,
                frameworkStatus = status,
                receipt = receipt,
                currentDisplayGeneration = 0L,
            )
            if (settled.needTouchCleanup) releaseTouchesSafely()
            recordOutcome(settled.outcome, label)

            val resilienceAction = resilience.onTaskSettled(
                outcome = settled.outcome,
                userCancelled = coordinator.isUserStopRequested(),
                displayInvalid = coordinator.stopOrigin == StopOrigin.DISPLAY_INVALID,
            )
            when (resilienceAction) {
                is QueueResilienceAction.TripCircuitBreaker -> {
                    Timber.w(
                        "LocalAccessibilityRunnerPort: queue circuit breaker tripped after %d/%d consecutive failures (%s)",
                        resilienceAction.consecutiveFailures,
                        resilienceAction.maxConsecutiveFailures,
                        resilienceAction.failedTasks.joinToString(", "),
                    )
                    break
                }

                is QueueResilienceAction.ContinueAfterFailure -> {
                    Timber.w(
                        "LocalAccessibilityRunnerPort: task %s failed (%d/%d consecutive), continuing queue due to continueOnFailure",
                        resilienceAction.taskName,
                        resilienceAction.consecutiveFailures,
                        resilienceAction.maxConsecutiveFailures,
                    )
                }

                QueueResilienceAction.ResetAndContinue,
                QueueResilienceAction.DefaultPolicy,
                -> {
                    if (settled.haltRemainingTasks) break
                }
            }

            if (status == MaaStatus.CANCELLED || lib.MaaTaskerStopping(tasker).toInt() != 0) {
                while (lib.MaaTaskerStopping(tasker).toInt() != 0) {
                    runCatching { Thread.sleep(20L) }
                }
                if (coordinator.isUserStopRequested() && coordinator.primaryCauseEventId == null) {
                    break
                }
            }
        }

        val summary = coordinator.buildRunSummary(currentDisplayGeneration = 0L)
        val stopOrigin = StopOrigin.fromWire(summary.stopOrigin)
        return when (summary.runOutcome) {
            RunOutcome.CANCELLED -> ExecutionResult.Cancelled(
                taskResults = taskResultsOut.toList(),
                errorCode = summary.primaryErrorCode ?: RunErrorCode.TASK_CANCELLED,
                causeEventId = summary.primaryCauseEventId,
                stopOrigin = stopOrigin,
            )

            RunOutcome.COMPLETED_WITH_FAILURES -> ExecutionResult.CompletedWithFailures(
                taskResults = taskResultsOut.toList(),
                errorCode = summary.primaryErrorCode,
                causeEventId = summary.primaryCauseEventId,
                stopOrigin = stopOrigin,
            )

            else -> ExecutionResult.Completed(
                taskResults = taskResultsOut.toList(),
                errorCode = summary.primaryErrorCode,
                causeEventId = summary.primaryCauseEventId,
                stopOrigin = stopOrigin,
            )
        }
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
                val lib = MaaFrameworkLoader.library ?: continue
                val tasker = synchronized(run.lock) { run.tasker } ?: continue
                val running = withTimeoutOrNull(WATCHDOG_QUERY_TIMEOUT_MS) {
                    withContext(MaaDispatchers.IO) {
                        runCatching { lib.MaaTaskerRunning(tasker).toInt() != 0 }.getOrNull()
                    }
                }
                when (running) {
                    true -> deadStreak = 0
                    false -> {
                        if (++deadStreak < WATCHDOG_DEAD_STREAK) continue
                        abortUnresponsive(run)
                        return@launch
                    }

                    // 探针本身连续超时同属卡死：只兜 false 会漏掉「binder/native 一起挂」那种，
                    // 那时 MaaTaskerRunning 根本回不来。阈值放宽一拍避免瞬时抖动
                    null -> {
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
        val committed = finishRun(
            run = run,
            result = ExecutionResult.Failed(uiTextOf(R.string.msg_fail_runner_unresponsive)),
            cancelActivePlatformHandles = true,
        )
        if (committed) {
            recycleWorker()
        }
        return committed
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

    companion object {
        private const val INVALID_ID = 0L
        private const val FGS_READY_TIMEOUT_MS = 2_000L
        private const val AGENT_CONNECT_TIMEOUT_MS = 30_000L
        private const val AGENT_CONNECT_STEP_MS = 1_500L
        private const val AGENT_CONNECT_POLL_MS = 100L
        private const val AGENT_REQUEST_TIMEOUT_MS = -1L

        /** 看门狗自检间隔；与 native 查询的超时分开：查询本身也可能卡 */
        private const val WATCHDOG_INTERVAL_MS = 5_000L
        private const val WATCHDOG_QUERY_TIMEOUT_MS = 3_000L

        /** 连续几次「没在跑」才判死；两次约 10s，既不被瞬时抖动误伤，也不至于拖太久 */
        private const val WATCHDOG_DEAD_STREAK = 2

        /** 连续几次探针超时才判死；比 false 多一拍，避免一次 binder 抖动就回收 */
        private const val WATCHDOG_UNRESPONSIVE_STREAK = 3
        private const val WORLD_PROBE_ENTRY = "PetitStartGame"
        private const val WORLD_PROBE_OVERRIDE_JSON =
            """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":3.0,"hud_confirm_frames":1}}}]"""
    }
}
