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
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.AgentLaunchException
import com.aliothmoon.maafw.remote.AgentLaunchRequest
import com.aliothmoon.maafw.remote.AgentRuntimeDescriptor
import com.aliothmoon.maafw.remote.AgentRuntimeEntry
import com.aliothmoon.maafw.remote.AgentSession
import com.aliothmoon.maafw.remote.ExecAgentHost
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.service.RunForegroundService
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
    /** 本地视觉推理线程预算（0=自动取 <=20% 上限；null 表示兼容不注入） */
    private val inferenceThreadsProvider: () -> Int? = { null },
    /** 分模型生效精度映射（按资源包动态扫描回退后的规范小写值） */
    private val modelPrecisionsProvider: () -> Map<String, String> = { emptyMap() },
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

    private val watchdogScope = CoroutineScope(
        SupervisorJob() + MaaDispatchers.IO + CoroutineExceptionHandler { _, e ->
            Timber.e(e, "accessibility runner watchdog failed")
        },
    )
    private var watchdogJob: kotlinx.coroutines.Job? = null

    @Volatile
    private var worker: ExecutorService = newWorker()

    private val lifecycleLock = Any()
    private var activeTasker: Pointer? = null
    private var activeCoordinator: RunDispatchCoordinator? = null
    private val activeResultChannel = AtomicReference<AgentResultChannel?>()

    /** 采集截帧用：worker 建好 controller 后挂上，收尾时清掉；不参与生命周期决策 */
    @Volatile
    private var activeController: Pointer? = null
    private val stopRequested = AtomicBoolean(false)
    private val failureStopRequested = AtomicBoolean(false)
    private val failureStopCode = AtomicReference<String?>(null)
    private val failureStopReason = AtomicReference<String?>(null)
    private val failureStopOrigin = AtomicReference(StopOrigin.BUSINESS_FAILURE)

    private val currentExecutionId = AtomicReference<String?>(null)
    private val currentTaskLabel = AtomicReference<String?>(null)
    private val terminalCommittedExecutionId = AtomicReference<String?>(null)

    private val agentRuntimes: List<AgentRuntimeEntry> by lazy {
        runCatching { AgentRuntimeDescriptor.readFromApk(apkPath)?.runtimes }
            .onFailure { Timber.w(it, "Failed to read agent runtime descriptor") }
            .getOrNull()
            .orEmpty()
    }

    private fun agentName(index: Int): String? = agentRuntimes.getOrNull(index)?.name

    override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
        if (_state.value.phase.isBusy) {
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

        stopRequested.set(false)
        failureStopRequested.set(false)
        failureStopCode.set(null)
        failureStopReason.set(null)
        failureStopOrigin.set(StopOrigin.BUSINESS_FAILURE)
        currentExecutionId.set(executionId)
        currentTaskLabel.set(null)
        terminalCommittedExecutionId.set(null)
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
            startWatchdog(executionId)
            worker.execute {
                executeOnWorker(plan, executionId, piRoot, safeInsets, isDebug, isSaveOnError)
            }
            RunnerCommandResult.Accepted
        } catch (cancel: CancellationException) {
            finishRun(executionId, ExecutionResult.Cancelled(emptyList()))
            throw cancel
        } catch (t: Throwable) {
            val reason = uiTextFromFramework(t.message ?: t.javaClass.simpleName)
            finishRun(executionId, ExecutionResult.Failed(reason))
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
        val ctrl = activeController ?: return@withContext false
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

    private fun isAnyStopRequested(): Boolean = stopRequested.get() || failureStopRequested.get()

    private fun applyStopStateToCoordinator(coordinator: RunDispatchCoordinator) {
        if (failureStopRequested.get()) {
            coordinator.markBusinessFailureStopRequested(
                errorCode = failureStopCode.get().orEmpty().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED },
                reason = failureStopReason.get().orEmpty(),
                origin = failureStopOrigin.get(),
            )
        } else if (stopRequested.get()) {
            coordinator.markUserStopRequested()
        }
    }

    override suspend fun stop(): RunnerCommandResult {
        if (!_state.value.phase.isBusy) {
            return RunnerCommandResult.Accepted
        }
        stopRequested.set(true)
        synchronized(lifecycleLock) {
            activeCoordinator?.markUserStopRequested()
        }
        _state.update { it.copy(phase = RunnerPhase.Stopping) }
        // 立刻抬起并取消所有活跃无障碍笔画，防止卡死长按
        AccessibilityHelperService.cancelActiveGestures()
        withContext(MaaDispatchers.IO) {
            val lib = MaaFrameworkLoader.library
            val tsk = synchronized(lifecycleLock) { activeTasker }
            if (lib != null && tsk != null) {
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
    ): RunnerCommandResult {
        if (!_state.value.phase.isBusy) {
            return RunnerCommandResult.Accepted
        }
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedOrigin = if (stopOrigin == StopOrigin.NONE || stopOrigin == StopOrigin.USER_CANCEL) {
            StopOrigin.BUSINESS_FAILURE
        } else {
            stopOrigin
        }
        failureStopRequested.set(true)
        failureStopCode.compareAndSet(null, normalizedCode)
        if (reason.isNotBlank()) {
            failureStopReason.compareAndSet(null, reason.trim())
        }
        failureStopOrigin.set(normalizedOrigin)
        synchronized(lifecycleLock) {
            activeCoordinator?.markBusinessFailureStopRequested(normalizedCode, reason, normalizedOrigin)
        }
        _state.update { it.copy(phase = RunnerPhase.Stopping) }
        AccessibilityHelperService.cancelActiveGestures()
        withContext(MaaDispatchers.IO) {
            val lib = MaaFrameworkLoader.library
            val tsk = synchronized(lifecycleLock) { activeTasker }
            if (lib != null && tsk != null) {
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
        plan: RunPlan,
        executionId: String,
        piRoot: File,
        safeInsets: PetitAgentEnv.SafeInsets,
        debug: Boolean,
        saveOnError: Boolean,
    ) {
        var resource: Pointer? = null
        var controller: Pointer? = null
        var controllerAddr = 0L
        var tasker: Pointer? = null
        val activeAgents = mutableListOf<Pair<Pointer, AgentSession>>()
        val taskResults = mutableListOf<TaskResult>()
        val resultChannel = AgentResultChannel(File(appContext.cacheDir, "petit-run-results")).also {
            it.ensureReadyAndPrune()
        }
        activeResultChannel.set(resultChannel)
        val coordinator = RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = 0L,
            strictDisplayGeneration = false,
        )
        synchronized(lifecycleLock) {
            activeCoordinator = coordinator
            applyStopStateToCoordinator(coordinator)
        }

        val sink = MaaFrameworkLibrary.MaaEventCallback { _, message, details, _ ->
            val msg = message.orEmpty()
            val det = details.orEmpty()
            val event = when {
                msg.isEmpty() -> RunnerEvent.MalformedCallback(det)
                else -> FocusParser.parse(msg, det)?.let { RunnerEvent.Focus(it, det) }
                    ?: RunnerEvent.Callback(msg, det)
            }
            emit(executionId, currentTaskLabel.get(), event)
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
                if (isAnyStopRequested()) {
                    finalResult = if (failureStopRequested.get()) {
                        ExecutionResult.CompletedWithFailures(
                            taskResults = emptyList(),
                            errorCode = failureStopCode.get() ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                            stopOrigin = failureStopOrigin.get(),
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
                val agentLib = MaaAgentClientLoader.library
                if (agentLib == null) {
                    finalResult = ExecutionResult.Failed(uiTextOf(R.string.msg_fail_agent_launch_any))
                    return
                }
                val petitEnv = PetitAgentEnv.build(
                    backend = RemoteBackend.ACCESSIBILITY,
                    runMode = RunMode.FOREGROUND,
                    piRoot = piRoot,
                    foregroundSafeInsets = safeInsets,
                    inferenceThreads = inferenceThreadsProvider(),
                    modelPrecisions = modelPrecisionsProvider(),
                )
                val mergedEnv = buildMap {
                    put(PiAgentEnv.USER_DATA_DIR_KEY, piRoot.absolutePath)
                    put(AgentResultChannel.ENV_RESULT_DIR, resultChannel.directoryPath())
                    putAll(plan.piEnv)
                    putAll(petitEnv)
                }
                val host = ExecAgentHost(
                    onOutput = { line, fromStderr ->
                        if (!fromStderr) {
                            resultChannel.onDirectAgentOutput(line)
                        }
                        emit(executionId, currentTaskLabel.get(), RunnerEvent.AgentOutput(line, fromStderr))
                    },
                    onExit = { exit ->
                        emit(
                            executionId,
                            currentTaskLabel.get(),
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
                    val client = agentLib.MaaAgentClientCreateTcp(0)
                    if (client == null || agentLib.MaaAgentClientBindResource(client, resource).toInt() == 0) {
                        client?.let(agentLib::MaaAgentClientDestroy)
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val identifier = readIdentifier(lib, agentLib, client)
                    if (identifier == null) {
                        agentLib.MaaAgentClientDestroy(client)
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
                        agentLib.MaaAgentClientDestroy(client)
                        finalResult = ExecutionResult.Failed(agentFailureText(index))
                        return
                    }
                    val connected = awaitAgentConnect(agentLib, client, session)
                    if (!connected) {
                        runCatching { session.close() }
                        agentLib.MaaAgentClientDestroy(client)
                        finalResult = when {
                            failureStopRequested.get() -> ExecutionResult.CompletedWithFailures(
                                taskResults = emptyList(),
                                errorCode = failureStopCode.get() ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                                stopOrigin = failureStopOrigin.get(),
                            )
                            stopRequested.get() -> ExecutionResult.Cancelled(emptyList())
                            else -> ExecutionResult.Failed(agentFailureText(index))
                        }
                        return
                    }
                    agentLib.MaaAgentClientSetTimeout(client, AGENT_REQUEST_TIMEOUT_MS)
                    activeAgents += client to session
                    emit(
                        executionId,
                        currentTaskLabel.get(),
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
            activeController = controller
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
            synchronized(lifecycleLock) { activeTasker = tasker }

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
                hasAgents = activeAgents.isNotEmpty(),
                flushAgents = { activeAgents.forEach { (_, session) -> runCatching { session.flushOutput() } } },
                releaseTouches = { AccessibilityHelperService.cancelActiveGestures() },
                taskResultsOut = taskResults,
            )
        } catch (t: Throwable) {
            Timber.e(t, "LocalAccessibilityRunnerPort: execution error")
            finalResult = ExecutionResult.Failed(
                uiTextFromFramework(t.message ?: t.javaClass.simpleName),
                taskResults.toList(),
            )
        } finally {
            AccessibilityHelperService.cancelActiveGestures()
            val lib = MaaFrameworkLoader.library
            val agentLib = MaaAgentClientLoader.library

            synchronized(lifecycleLock) {
                activeTasker = null
                activeCoordinator = null
            }
            activeResultChannel.set(null)
            activeController = null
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
            if (lib != null && controller != null) {
                runCatching { lib.MaaControllerDestroy(controller) }
            }
            if (controllerAddr != 0L) {
                CustomControllerNative.releaseControllerContext(controllerAddr)
            }
            if (lib != null && resource != null) {
                runCatching { lib.MaaResourceDestroy(resource) }
            }
            // 保留 MediaProjection 授权会话还是释放：停止任务后释放 VirtualDisplay/ImageReader 避免后台耗电。
            // 只在「这一轮仍是当前轮」时停：卡死线程被看门狗摘掉后，它的 finally 可能在新一轮
            // 已经重新开好截屏之后才苏醒，无条件 stopCapture 会把新会话一起关掉。
            if (currentExecutionId.get() == executionId) {
                ScreenCaptureSession.stopCapture(clearConsent = false)
                currentExecutionId.set(null)
            }
            watchdogJob?.cancel()
            currentTaskLabel.set(null)
            stopRequested.set(false)
            failureStopRequested.set(false)
            failureStopCode.set(null)
            failureStopReason.set(null)
            finishRun(executionId, finalResult)
        }
    }

    private fun awaitAgentConnect(
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
        session: AgentSession,
    ): Boolean {
        agentLib.MaaAgentClientSetTimeout(client, AGENT_CONNECT_STEP_MS)
        val deadline = System.currentTimeMillis() + AGENT_CONNECT_TIMEOUT_MS
        while (System.currentTimeMillis() < deadline) {
            if (isAnyStopRequested() || !session.isAlive()) return false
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

    private fun finishRun(executionId: String, result: ExecutionResult) {
        if (!terminalCommittedExecutionId.compareAndSet(null, executionId)) return
        emit(executionId, currentTaskLabel.get(), RunnerEvent.ExecutionFinished(result))
        _state.update { current ->
            if (current.activeExecution?.executionId != executionId) return@update current
            RunnerState(phase = RunnerPhase.Idle, latestResult = result)
        }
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
                ),
            )
        }

        for ((index, task) in plan.tasks.withIndex()) {
            applyStopStateToCoordinator(coordinator)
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
                val probeStatus = if (probeId == INVALID_ID) MaaStatus.FAILED else lib.MaaTaskerWait(tasker, probeId)
                flushAgents()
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
                    currentTaskLabel.set(label)
                    recordOutcome(decision.outcome, label)
                    continue
                }

                DispatchDecision.ExecuteTask -> Unit
                DispatchDecision.RequireLiveWorldProbe -> Unit
            }

            currentTaskLabel.set(label)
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
                applyStopStateToCoordinator(coordinator)
                val settled = coordinator.settlePostTaskRejected(spec, 0L)
                if (settled.needTouchCleanup) releaseTouchesSafely()
                recordOutcome(settled.outcome, label)
                if (settled.haltRemainingTasks) break
                continue
            }

            val status = lib.MaaTaskerWait(tasker, taskId)
            flushAgents()
            val receipt = resultChannel.readReceipt(
                executionId = executionId,
                taskInstanceId = resolvedInstanceId,
                taskAttempt = spec.taskAttempt,
                resultFile = resultFile,
                awaitIfMissing = spec.providesWorldReady && hasAgents,
                maxWaitMs = receiptWaitMs,
            )

            val settled = coordinator.settleExecutedTask(
                task = spec,
                frameworkStatus = status,
                receipt = receipt,
                currentDisplayGeneration = 0L,
            )
            if (settled.needTouchCleanup) releaseTouchesSafely()
            recordOutcome(settled.outcome, label)

            if (settled.haltRemainingTasks) break

            if (lib.MaaTaskerStopping(tasker).toInt() != 0) {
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
    private fun startWatchdog(executionId: String) {
        watchdogJob?.cancel()
        watchdogJob = watchdogScope.launch {
            var deadStreak = 0
            while (isActive) {
                delay(WATCHDOG_INTERVAL_MS)
                if (_state.value.activeExecution?.executionId != executionId) return@launch
                if (!_state.value.phase.isBusy) return@launch
                val lib = MaaFrameworkLoader.library ?: continue
                val tasker = synchronized(lifecycleLock) { activeTasker } ?: continue
                val running = withTimeoutOrNull(WATCHDOG_QUERY_TIMEOUT_MS) {
                    withContext(MaaDispatchers.IO) {
                        runCatching { lib.MaaTaskerRunning(tasker).toInt() != 0 }.getOrNull()
                    }
                }
                when (running) {
                    true -> deadStreak = 0
                    false -> {
                        if (++deadStreak < WATCHDOG_DEAD_STREAK) continue
                        abortUnresponsive(executionId)
                        return@launch
                    }

                    // 探针本身连续超时同属卡死：只兜 false 会漏掉「binder/native 一起挂」那种，
                    // 那时 MaaTaskerRunning 根本回不来。阈值放宽一拍避免瞬时抖动
                    null -> {
                        if (++deadStreak < WATCHDOG_UNRESPONSIVE_STREAK) continue
                        Timber.w(
                            "accessibility runner: tasker never answered for %d probes, forcing abort (%s)",
                            deadStreak,
                            executionId,
                        )
                        abortUnresponsive(executionId)
                        return@launch
                    }
                }
            }
        }
    }

    /**
     * 看门狗认定 tasker 失联：先清轮次标记再回收 worker
     *
     * 顺序不能反：旧线程的 finally 靠 `currentExecutionId` 判断自己还算不算数，
     * 清晚了它会以为仍是当前轮，把下一轮刚开好的截屏会话关掉。
     */
    private fun abortUnresponsive(executionId: String) {
        currentExecutionId.set(null)
        recycleWorker()
        finishRun(
            executionId,
            ExecutionResult.Failed(uiTextOf(R.string.msg_fail_runner_unresponsive)),
        )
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
