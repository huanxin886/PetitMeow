package com.aliothmoon.maafw.runner

import android.os.Process
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.ITextInputSink
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.DISPLAY_CALL_TIMEOUT_MS
import com.aliothmoon.maafw.privileged.LogcatServiceManager
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import com.aliothmoon.maafw.privileged.RemoteAccessPort
import com.aliothmoon.maafw.privileged.RemoteCallStuckException
import com.aliothmoon.maafw.privileged.START_DISPLAY_TIMEOUT_MS
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.privileged.ServiceConnectResult
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.privileged.message
import com.aliothmoon.maafw.privileged.remoteAccessMessage
import com.aliothmoon.maafw.privileged.remoteAccessMessageOrNull
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.remote.AgentRuntimeDescriptor
import com.aliothmoon.maafw.remote.AgentRuntimeEntry
import com.aliothmoon.maafw.remote.internal.PathDiagnosis
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.MaaDispatchers
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlin.time.Duration.Companion.seconds
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.getAndUpdate
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.flow.updateAndGet
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import timber.log.Timber
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean

/**
 * RunnerPort 的真实实现：本对象跑在 app 进程，MaaFramework 实例在特权进程里，两者经 binder 通信
 * 这里不持有任何 native handle，也不理解 C API 调用序列（docs/privileged-runtime.md §6）
 */
class MaaFrameworkRunnerPort(
    private val installer: PiInstaller,
    /** 本包 APK 的绝对路径；特权进程从中读 agent 运行时的 assets */
    private val apkPath: String,
    /** 已解压的 native 库目录；agent child 靠它 dlopen libMaaAgentServer.so 及其依赖 */
    private val nativeLibraryDir: String,
    /** 每轮开始时现读，不缓存：用户可能在两轮之间改了运行模式 */
    private val runMode: () -> RunMode,
    /** 同上：分辨率预设可能两轮之间被改 */
    private val resolutionPreset: () -> ResolutionPreset,
    /** 同上：后台虚拟屏后端（Legacy / VDM）可能两轮之间被改 */
    private val virtualDisplayBackend: () -> VirtualDisplayBackend = { VirtualDisplayBackend.AUTO },
    /** 调试模式：传给特权进程 setup 的 isDebug，开启 MaaFramework 详细日志 */
    private val debugMode: () -> Boolean,
    /** 同上：出错存图可能两轮之间被改，每轮 setup 后现读 */
    private val saveOnError: () -> Boolean,
    private val scope: CoroutineScope,
    private val servicePort: PrivilegedServicePort,
    /** 特权进程异常死亡时确认 Shizuku 是否同步停止，用于给出精准重连提示 */
    private val accessPort: RemoteAccessPort = RemoteAccessCoordinator,
    /** 取值函数而不是实例：sink → RunJournal → FocusDispatcher → RunnerPort 成环，构造时解析会栈溢出 */
    private val textInputSink: () -> ITextInputSink,
    /** 开跑前刷新本应用省电白名单与后台不受限用 */
    private val packageName: String = "",
    private val appUid: Int = 0,
    /** 前台主屏安全区物理像素（用于注入 PETIT_SAFE_INSETS；虚拟屏固定 0,0,0,0） */
    private val foregroundSafeInsets: () -> PetitAgentEnv.SafeInsets = { PetitAgentEnv.SafeInsets.ZERO },
    /** 前台主屏真实 DPI（用于注入 PETIT_DISPLAY_DPI；后台虚拟屏优先读取建屏确认 actualDpi/dpi） */
    private val foregroundDisplayDpi: () -> Int = { 0 },
    /** 前台主屏真实物理短边像素（用于注入 PETIT_DISPLAY_SHORT_SIDE；后台虚拟屏优先读取建屏确认 actualWidth/actualHeight） */
    private val foregroundDisplayShortSide: () -> Int? = { null },
    /** 当前后端（用于注入 PETIT_BACKEND_MODE） */
    private val backendProvider: () -> RemoteBackend = { servicePort.currentBackend ?: RemoteBackend.SHIZUKU },
    /** 受控 PI 镜像同步策略（仅 REMOTE_ONLY_PI_UNAVAILABLE 时按需触发；默认走 Binder 管道） */
    private val piMirrorSyncer: PiMirrorSyncer = BinderPiMirrorSyncer,
    /** 本地视觉推理线程预算（0=自动取 <=50% 上限，>0 为手动档位；null 表示保持兼容不注入） */
    private val inferenceThreadsProvider: () -> Int? = { null },
    /** 本地视觉推理计算后端（auto/ncnn/cpu；null 表示保持兼容不注入） */
    private val inferenceEpProvider: () -> InferenceEp? = { null },
    /** ARM64 中核能效亲和性开关（PETIT_CPU_AFFINITY，null 表示保持兼容不注入由 C++ 默认开启） */
    private val aiCpuAffinityProvider: () -> Boolean? = { null },
    /** NCNN 计算精度开关（PETIT_NCNN_FP16，true=自动 FP16，false=FP32 兼容，null 表示保持兼容不注入） */
    private val aiNcnnFp16Provider: () -> Boolean? = { null },
    /** 保守并存灰度开关：手机极速模型（PETIT_EXPERIMENTAL_MOBILE_MODELS，默认关闭） */
    private val experimentalMobileModelsProvider: () -> Boolean = { false },
    /** 分模型生效精度映射（按资源包动态扫描回退后的规范小写值） */
    private val modelPrecisionsProvider: () -> Map<String, String> = { emptyMap() },
    /** 鱼影暗夜 LUT 预处理配置快照（默认关闭不注入环境变量） */
    private val fishDetLutProvider: () -> FishDetLutConfig? = { null },
    /** 视觉遥测双开关门控（主遥测 + 二级优化均开启时返回 true，默认严格关闭） */
    private val visionTelemetryCaptureEnabled: () -> Boolean = { false },
    /** 建屏确认后同步写入权威快照显示摘要（flagTier / displayGroupId / creationPath / effectiveFlags）。 */
    private val onDisplaySummaryCaptured: ((DisplaySnapshotSummary) -> Unit)? = null,
) : RunnerPort {

    private val _state = MutableStateFlow(RunnerState())
    override val state: StateFlow<RunnerState> = _state.asStateFlow()

    /**
     * App 侧记录的硬拒收熔断元信息（绑定 executionId）：即使连接的是尚未升级 AIDL 109 的旧特权进程，
     * 回落调用 stopRun() 也能在结算终态时守住 BUSINESS_FAILURE 与首因错误码，不被掩盖成 USER_CANCEL。
     */
    private data class PendingFailureStop(
        val executionId: String,
        val errorCode: String,
        val reason: String,
        val stopOrigin: StopOrigin,
    )

    private val pendingFailureStop = java.util.concurrent.atomic.AtomicReference<PendingFailureStop?>(null)

    // binder 线程上只能 tryEmit，有限容量在 app 被后台节流时会丢 focus 与 agent 行；缓冲按需增长
    private val _events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = Int.MAX_VALUE)
    override val events: Flow<RunnerEventEnvelope> = _events.asSharedFlow()

    /**
     * 配方给 agent 起的显示名，按序号对应；与特权进程读的是同一个 APK 里的同一份描述
     * 在 app 侧就地查而不经 binder 传：回调的签名一改，挺过升级的旧特权进程就会解错参数
     */
    private val agentRuntimes: List<AgentRuntimeEntry> by lazy {
        runCatching { AgentRuntimeDescriptor.readFromApk(apkPath)?.runtimes }
            .onFailure { Timber.w(it, "agent runtime descriptor unreadable, agent names fall back to executables") }
            .getOrNull()
            .orEmpty()
    }

    private fun agentName(index: Int): String? = agentRuntimes.getOrNull(index)?.name

    /** 细节所在的特权进程 logcat 只有调试模式才落盘，没开就提示去打开 */
    private fun agentLaunchFailure(index: Int?): UiText {
        val failed = index?.let {
            val entry = agentRuntimes.getOrNull(it)
            uiTextOf(R.string.msg_fail_agent_launch, agentLabel(entry?.name, entry?.executable.orEmpty(), it))
        } ?: uiTextOf(R.string.msg_fail_agent_launch_any)
        return withDebugHint(failed)
    }

    /** 细节只在特权进程 logcat 里，调试模式才抓得下来 */
    private fun withDebugHint(failed: UiText): UiText =
        if (debugMode()) failed else uiTextOf(R.string.msg_fail_debug_hint, failed)

    /** 训练数据采集：让特权进程把当前缓存帧写成 PNG；拿不到帧就返回 false，不抛 */
    override suspend fun saveCurrentFrame(path: String): Boolean {
        if (path.isBlank()) return false
        return servicePort.callWithTimeout(FRAME_SAVE_TIMEOUT) { it.saveCachedImage(path) } == true
    }

    init {
        // 特权进程没了 onFinished 就永远不会来，phase 卡在 Running，configurationLocked
        // 跟着卡死，UI 全灰且再也发不起下一轮。没了不只 Died 一种：主动 unbind 与换身份重起
        // 都会 destroy 远端，而死亡通知在那之前就解绑了，状态只落到 Disconnected / Connecting
        scope.launch {
            servicePort.serviceState.collect { serviceState ->
                val current = _state.value
                val executionId = current.activeExecution?.executionId ?: return@collect
                if (current.phase.isBusy && remoteGoneDuring(serviceState, current.phase)) {
                    // 只认独立特权进程的断连。它已退出时，才额外确认 Shizuku 是否也停了，供提示重连。
                    // 问配置的后端：发 Died 之前 currentBackend 已清掉
                    val shizukuGone = serviceState == PrivilegedServiceState.Died &&
                        accessPort.state.value.configuredBackend == RemoteBackend.SHIZUKU &&
                        accessPort.awaitShizukuGone()
                    val reason = if (shizukuGone) {
                        uiTextOf(R.string.service_died_shizuku_stopped)
                    } else {
                        uiTextOf(R.string.msg_fail_privileged_exited)
                    }
                    abortRun(
                        executionId = executionId,
                        resultReason = reason,
                        logMessage = "privileged process gone mid-run ($serviceState, shizukuGone=$shizukuGone), forcing abort",
                    )
                }
            }
        }
        scope.launch { reconcileWhileRunning() }
    }

    /**
     * 定期反问特权进程「还在跑吗」，答否就收回执行态
     *
     * 状态全靠回调推进，`onFinished` 丢一次 phase 就永久卡在 Running。死亡通知只兜得住
     * 进程没了这一种丢法，binder 拥塞丢包、远端异常没走到 finally 都兜不住，这里是通用的
     * 那条兜底（桌面端 MXU 干脆全程只认 `MaaTaskerRunning` 的现查结果）
     *
     * Preparing 时 startRun 还没发出去，那边本来就没在跑，不问。
     * Stopping 也要问：PostStop 之后 onFinished 丢了，phase 会永远停在 Stopping
     */
    private suspend fun reconcileWhileRunning() {
        _state.map { it.phase to it.activeExecution?.executionId }.distinctUntilChanged().collectLatest { (phase, executionId) ->
            if (executionId == null || (phase != RunnerPhase.Running && phase != RunnerPhase.Stopping)) return@collectLatest
            while (true) {
                delay(RECONCILE_INTERVAL_MS)
                if (remoteRunning() != false) continue
                delay(RECONCILE_GRACE_MS)
                // onFinished 在宽限期内落地了，一切正常
                val latest = _state.value
                if (!latest.phase.isBusy || latest.activeExecution?.executionId != executionId) return@collectLatest
                if (remoteRunning() != false) continue
                if (tryRecoverAuthoritativeSummary(executionId)) {
                    return@collectLatest
                }
                abortRun(
                    executionId = executionId,
                    resultReason = uiTextOf(R.string.msg_fail_privileged_reported_finished),
                    logMessage = "reconciliation found run already finished but result missing, forcing abort",
                    errorCode = RunErrorCode.RUN_RESULT_MISSING,
                    stopOrigin = StopOrigin.REMOTE_GONE,
                )
                return@collectLatest
            }
        }
    }

    /** null = 问不出来（没连上或调用失败），不能据此判定，只有明确的 false 才算数 */
    private suspend fun remoteRunning(): Boolean? = withContext(MaaDispatchers.IO) {
        runCatching { servicePort.serviceOrNull()?.isRunning() }.getOrNull()
    }

    private suspend fun tryRecoverAuthoritativeSummary(executionId: String): Boolean {
        val summaryJson = withContext(MaaDispatchers.IO) {
            runCatching { servicePort.serviceOrNull()?.getLastRunResultJson(executionId) }.getOrNull()
        }?.takeIf(String::isNotBlank) ?: return false
        val summary = runCatching {
            runPlanWireJson.decodeFromString<RunSummaryWire>(summaryJson)
        }.getOrNull() ?: return false
        if (summary.executionId != executionId) return false

        val execution = _state.value.activeExecution?.takeIf { it.executionId == executionId } ?: return false
        val result = buildExecutionResultFromSummary(summary, execution.taskResults)
        val committed = _state.getAndUpdate { current ->
            if (current.activeExecution?.executionId != executionId || !current.phase.isBusy) {
                current
            } else {
                RunnerState(phase = RunnerPhase.Idle, latestResult = result)
            }
        }
        if (committed.activeExecution?.executionId == executionId && committed.phase.isBusy) {
            _events.tryEmit(
                RunnerEventEnvelope(
                    executionId,
                    execution.currentTaskLabel,
                    RunnerEvent.ExecutionFinished(result),
                ),
            )
            Timber.i("Recovered authoritative run summary via getLastRunResultJson for %s", executionId)
            return true
        }
        return false
    }

    private fun buildExecutionResultFromSummary(
        summary: RunSummaryWire,
        fallbackResults: List<TaskResult>,
    ): ExecutionResult {
        val pending = pendingFailureStop.get()?.takeIf { it.executionId == summary.executionId }
        return RunOutcomeMapper.mapRunSummary(
            summary = summary,
            fallbackTaskResults = fallbackResults,
            pendingFailureStop = pending?.let { PendingFailureStopInfo(it.errorCode, it.stopOrigin) },
            resolveAgentLaunchFailure = ::agentLaunchFailure,
            resolvePrepareFailure = { reason -> withDebugHint(prepareFailureText(reason)) },
        )
    }

    /**
     * 死讯诊断和对账都可能挂起，回来时只能收回原来那轮 [executionId]，且只有 CAS 抢到终态才做收尾
     */
    private fun abortRun(
        executionId: String,
        resultReason: UiText,
        logMessage: String,
        errorCode: String = RunErrorCode.REMOTE_GONE,
        stopOrigin: StopOrigin = StopOrigin.REMOTE_GONE,
    ) {
        while (true) {
            val current = _state.value
            val execution = current.activeExecution ?: return
            if (!current.phase.isBusy || execution.executionId != executionId) return
            val result = ExecutionResult.Failed(
                reason = resultReason,
                taskResults = execution.taskResults,
                errorCode = execution.primaryErrorCode ?: errorCode,
                causeEventId = execution.primaryCauseEventId,
                stopOrigin = stopOrigin,
            )
            if (!_state.compareAndSet(current, RunnerState(phase = RunnerPhase.Idle, latestResult = result))) continue
            _events.tryEmit(RunnerEventEnvelope(executionId, execution.currentTaskLabel, RunnerEvent.ExecutionFinished(result)))
            Timber.w(logMessage)
            return
        }
    }

    /**
     * JVM 单测里 [IMaaRunnerCallback.Stub] 会调未 mock 的 Binder.attachInterface
     * 测 start/stop/对账时换成空操作，避免为测 phase 去构造 AIDL Stub
     */
    internal var bindRunnerCallback: (RemoteService, ExecutionCallback) -> Unit = { service, callback ->
        service.setRunnerCallback(
            object : IMaaRunnerCallback.Stub() {
                override fun onEvent(message: String?, detailsJson: String?) =
                    callback.onEvent(message, detailsJson)

                override fun onAgentOutput(line: String?, fromStderr: Boolean) =
                    callback.onAgentOutput(line, fromStderr)

                override fun onAgentConnected(index: Int, total: Int, exec: String?) =
                    callback.onAgentConnected(index, total, exec)

                override fun onAgentExited(index: Int, exec: String?, exitCode: Int, crashReport: String?) =
                    callback.onAgentExited(index, exec, exitCode, crashReport)

                override fun onTaskStarted(taskName: String?, index: Int, total: Int) =
                    callback.onTaskStarted(taskName, index, total)

                override fun onTaskFinished(taskName: String?, success: Boolean, message: String?, cancelled: Boolean) =
                    callback.onTaskFinished(taskName, success, message, cancelled)

                override fun onFinished(outcome: Int, reason: String?) =
                    callback.onFinished(outcome, reason)

                override fun onTaskOutcomeJson(executionId: String?, outcomeJson: String?) =
                    callback.onTaskOutcomeJson(executionId, outcomeJson)

                override fun onRunSummaryJson(executionId: String?, summaryJson: String?) =
                    callback.onRunSummaryJson(executionId, summaryJson)
            },
        )
    }

    /** 按轮新建，排队中的旧轮调用改不动新一轮；同一 Stub 的 oneway 调用按序到达，收到时的 [taskLabel] 就是事件所属任务 */
    internal inner class ExecutionCallback(
        private val executionId: String,
        private val taskLabels: Map<String, String>,
        private val taskInstanceLabels: Map<String, String> = emptyMap(),
        private val taskInstanceIdsByIndex: List<String> = emptyList(),
        private val taskAttemptsByIndex: List<Int> = emptyList(),
    ) {
        @Volatile
        private var taskLabel: String? = null

        @Volatile
        private var taskIndex: Int = -1

        @Volatile
        private var taskInstanceId: String = ""

        /** 终态一旦提交（来自 onRunSummaryJson 或 onFinished），任何迟到回调均不得覆写状态。 */
        private val terminalCommitted = AtomicBoolean(false)

        /** 已由权威 onTaskOutcomeJson 结算的任务索引集合，避免随后的兼容 onTaskFinished 重复计入。 */
        private val structuredSettledIndices = ConcurrentHashMap.newKeySet<Int>()

        fun onEvent(message: String?, detailsJson: String?) {
            if (terminalCommitted.get()) return
            emit(toRunnerEvent(message.orEmpty(), detailsJson.orEmpty()))
        }

        fun onAgentOutput(line: String?, fromStderr: Boolean) {
            if (terminalCommitted.get()) return
            emit(RunnerEvent.AgentOutput(line.orEmpty(), fromStderr))
        }

        fun onAgentConnected(index: Int, total: Int, exec: String?) {
            if (terminalCommitted.get()) return
            emit(RunnerEvent.AgentConnected(index, total, exec.orEmpty(), agentName(index)))
        }

        fun onAgentExited(index: Int, exec: String?, exitCode: Int, crashReport: String?) {
            if (terminalCommitted.get()) return
            emit(RunnerEvent.AgentExited(index, exec.orEmpty(), exitCode, crashReport, agentName(index)))
        }

        // 不碰 completedTaskCount：那是权威结算的账，两边各记一套会在丢事件时永久漂
        fun onTaskStarted(taskName: String?, index: Int, total: Int) {
            if (terminalCommitted.get()) return
            val name = taskName.orEmpty()
            val instId = taskInstanceIdsByIndex.getOrNull(index).orEmpty()
            taskInstanceId = instId
            taskLabel = instId.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }?.takeIf(String::isNotBlank)
                ?: taskLabels[name]?.takeIf(String::isNotBlank)
                ?: name
            taskIndex = index
            updateOwn {
                it.copy(
                    currentTaskName = name,
                    currentTaskInstanceId = instId.ifBlank { null },
                    totalTaskCount = total,
                )
            }
            emit(RunnerEvent.Progress(name, index, total, instId, taskAttemptsByIndex.getOrNull(index) ?: 1))
        }

        fun onTaskFinished(taskName: String?, success: Boolean, message: String?, cancelled: Boolean) {
            if (terminalCommitted.get()) {
                emit(RunnerEvent.TaskFinished(taskIndex, success, cancelled, taskInstanceId = taskInstanceId, late = true))
                return
            }
            // 同索引已由权威 onTaskOutcomeJson 结算时，忽略紧随其后的旧兼容回调以免重复计账
            if (taskIndex >= 0 && structuredSettledIndices.contains(taskIndex)) {
                return
            }
            val resolvedTaskName = taskName.orEmpty()
            val result = TaskResult(
                taskName = resolvedTaskName,
                success = success,
                message = message,
                taskInstanceId = taskInstanceId,
                outcome = when {
                    cancelled -> TaskOutcome.CANCELLED
                    success -> TaskOutcome.SUCCEEDED
                    else -> TaskOutcome.FAILED
                },
            )
            updateOwn { execution ->
                val results = execution.taskResults + result
                execution.copy(completedTaskCount = results.size, taskResults = results)
            }
            if (success && !cancelled && resolvedTaskName.isNotBlank()) {
                runCatching { DailyTodoBus.syncTaskCompletion(resolvedTaskName) }
                    .onFailure { Timber.w(it, "DailyTodoBus.syncTaskCompletion failed for %s", resolvedTaskName) }
            }
            emit(
                RunnerEvent.TaskFinished(
                    index = taskIndex,
                    success = success,
                    cancelled = cancelled,
                    taskInstanceId = taskInstanceId,
                    taskAttempt = taskAttemptsByIndex.getOrNull(taskIndex) ?: 1,
                ),
            )
        }

        fun onFinished(outcome: Int, reason: String?) {
            if (!terminalCommitted.compareAndSet(false, true)) return
            // 已被对账或死亡通知收回的那轮，终局 marker 在 abortRun 里发过了
            val execution = _state.value.activeExecution?.takeIf { it.executionId == executionId } ?: return
            // 同一 Stub 的回调按序到达，此刻 taskResults 已是全量，marker 与 state 用同一份结局
            val results = execution.taskResults
            val pending = pendingFailureStop.get()?.takeIf { it.executionId == executionId }
            val result = RunOutcomeMapper.mapOutcomeCode(
                outcome = outcome,
                reason = reason,
                taskResults = results,
                primaryErrorCode = execution.primaryErrorCode,
                primaryCauseEventId = execution.primaryCauseEventId,
                stopOrigin = execution.stopOrigin,
                pendingFailureStop = pending?.let { PendingFailureStopInfo(it.errorCode, it.stopOrigin) },
                resolveAgentLaunchFailure = ::agentLaunchFailure,
                resolvePrepareFailure = { r -> withDebugHint(prepareFailureText(r)) },
            )
            emit(RunnerEvent.ExecutionFinished(result))
            _state.update { current ->
                if (current.activeExecution?.executionId != executionId) return@update current
                RunnerState(phase = RunnerPhase.Idle, latestResult = result)
            }
        }

        fun onTaskOutcomeJson(callbackExecutionId: String?, outcomeJson: String?) {
            if (callbackExecutionId != executionId || outcomeJson.isNullOrBlank()) return
            val wire = runCatching {
                runPlanWireJson.decodeFromString<TaskOutcomeWire>(outcomeJson)
            }.getOrNull() ?: return
            if (wire.executionId.isNotBlank() && wire.executionId != executionId) return

            val outcomeEnum = TaskOutcome.fromWire(wire.outcome)
            if (terminalCommitted.get()) {
                // 已提交终态后到达的回调只标迟到事件，绝不修改状态机
                emit(
                    RunnerEvent.TaskFinished(
                        index = wire.index,
                        success = wire.success,
                        cancelled = wire.cancelled,
                        taskInstanceId = wire.taskInstanceId,
                        taskAttempt = wire.taskAttempt,
                        outcome = outcomeEnum,
                        errorCode = wire.errorCode,
                        causeEventId = wire.causeEventId,
                        eventId = wire.eventId,
                        sourceSeq = wire.sourceSeq,
                        late = true,
                        lastStage = wire.lastStage,
                        message = wire.message,
                        evidence = wire.evidence,
                    ),
                )
                return
            }

            if (!structuredSettledIndices.add(wire.index)) {
                // 同一任务索引重复回调幂等丢弃
                return
            }
            val resolvedLabel = wire.taskInstanceId.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }
                ?.takeIf(String::isNotBlank)
                ?: taskLabels[wire.taskName]?.takeIf(String::isNotBlank)
                ?: wire.taskName
            taskLabel = resolvedLabel
            taskIndex = wire.index
            taskInstanceId = wire.taskInstanceId

            val result = wire.toTaskResult()
            val wireStopOrigin = StopOrigin.fromWire(wire.stopOrigin)
            updateOwn { execution ->
                val results = execution.taskResults + result
                execution.copy(
                    currentTaskName = wire.taskName,
                    currentTaskInstanceId = wire.taskInstanceId.ifBlank { execution.currentTaskInstanceId },
                    completedTaskCount = results.size,
                    taskResults = results,
                    stopOrigin = if (execution.primaryCauseEventId == null && wireStopOrigin != StopOrigin.NONE) {
                        wireStopOrigin
                    } else {
                        execution.stopOrigin
                    },
                    primaryErrorCode = execution.primaryErrorCode ?: wire.errorCode?.takeIf { !wire.success && !wire.cancelled },
                    primaryCauseEventId = execution.primaryCauseEventId ?: wire.causeEventId?.takeIf { !wire.success && !wire.cancelled },
                )
            }
            if (wire.success && !wire.cancelled && wire.taskName.isNotBlank()) {
                runCatching { DailyTodoBus.syncTaskCompletion(wire.taskName) }
                    .onFailure { Timber.w(it, "DailyTodoBus.syncTaskCompletion failed for %s", wire.taskName) }
            }
            emit(
                RunnerEvent.TaskFinished(
                    index = wire.index,
                    success = wire.success,
                    cancelled = wire.cancelled,
                    taskInstanceId = wire.taskInstanceId,
                    taskAttempt = wire.taskAttempt,
                    outcome = outcomeEnum,
                    errorCode = wire.errorCode,
                    causeEventId = wire.causeEventId,
                    eventId = wire.eventId,
                    sourceSeq = wire.sourceSeq,
                    late = false,
                    lastStage = wire.lastStage,
                    message = wire.message,
                    evidence = wire.evidence,
                ),
            )
        }

        fun onRunSummaryJson(callbackExecutionId: String?, summaryJson: String?) {
            if (callbackExecutionId != executionId || summaryJson.isNullOrBlank()) return
            val summary = runCatching {
                runPlanWireJson.decodeFromString<RunSummaryWire>(summaryJson)
            }.getOrNull() ?: return
            if (summary.executionId.isNotBlank() && summary.executionId != executionId) return
            if (!terminalCommitted.compareAndSet(false, true)) return

            val execution = _state.value.activeExecution?.takeIf { it.executionId == executionId } ?: return
            val result = buildExecutionResultFromSummary(summary, execution.taskResults)
            emit(RunnerEvent.ExecutionFinished(result))
            _state.update { current ->
                if (current.activeExecution?.executionId != executionId) return@update current
                RunnerState(phase = RunnerPhase.Idle, latestResult = result)
            }
        }

        private inline fun updateOwn(crossinline transform: (ActiveExecution) -> ActiveExecution) {
            _state.update { current ->
                val execution = current.activeExecution
                if (execution?.executionId != executionId) return@update current
                current.copy(activeExecution = transform(execution))
            }
        }

        private fun emit(event: RunnerEvent) {
            _events.tryEmit(RunnerEventEnvelope(executionId, taskLabel, event))
        }
    }

    override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
        if (_state.value.phase.isBusy) {
            return RunnerCommandResult.Rejected(uiTextOf(R.string.msg_reject_already_running))
        }
        pendingFailureStop.set(null)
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

        return withContext(MaaDispatchers.IO) {
            try {
                connectFailure()?.let { (reason, error) ->
                    return@withContext failPreparation(reason, executionId, error)
                }
                val rejection = launchOnService(plan, executionId)
                if (rejection != null) return@withContext failPreparation(rejection, executionId)
                // Stop 可能在 Preparing 窗口里已经把 phase 打成 Stopping，甚至 onFinished 已收回 Idle
                // 无条件写成 Running 会把停止意图丢掉，任务继续跑到结束
                val accepted = _state.updateAndGet { current ->
                    if (current.phase == RunnerPhase.Preparing && current.activeExecution?.executionId == executionId) {
                        current.copy(phase = RunnerPhase.Running)
                    } else {
                        current
                    }
                }
                if (accepted.phase == RunnerPhase.Idle) {
                    RunnerCommandResult.Rejected(
                        accepted.latestResult.let { result ->
                            (result as? ExecutionResult.Failed)?.reason
                                ?: uiTextOf(R.string.msg_fail_default)
                        },
                    )
                } else {
                    RunnerCommandResult.Accepted
                }
            } catch (cancellation: CancellationException) {
                failPreparation(uiTextOf(R.string.msg_fail_default), executionId)
                throw cancellation
            } catch (stuck: RemoteCallStuckException) {
                Timber.e(stuck, "Privileged process stuck during start")
                failPreparation(uiTextOf(R.string.msg_fail_privileged_stuck), executionId, error = stuck)
            } catch (throwable: Throwable) {
                Timber.e(throwable, "Failed to start run")
                failPreparation(
                    throwable.remoteAccessMessageOrNull()
                        ?: uiTextFromFramework(throwable.message ?: throwable.javaClass.simpleName),
                    executionId,
                    error = throwable,
                )
            }
        }
    }

    override suspend fun stop(): RunnerCommandResult {
        // 判断与改写必须同一次原子更新：onFinished 插在中间会留下没有 activeExecution 的 Stopping，对账与死讯都收不回
        val next = _state.updateAndGet { current ->
            if (current.phase.isBusy) current.copy(phase = RunnerPhase.Stopping) else current
        }
        // 幂等：没在跑也算受理，UI 不必先查状态
        if (!next.phase.isBusy) return RunnerCommandResult.Accepted
        return withContext(MaaDispatchers.IO) {
            runCatching { servicePort.serviceOrNull()?.stopRun() }
                .fold(
                    onSuccess = { RunnerCommandResult.Accepted },
                    onFailure = {
                        Timber.w(it, "Failed to stop run")
                        RunnerCommandResult.Rejected(if (it.message.isNullOrBlank()) uiTextOf(R.string.msg_reject_stop_failed) else uiTextFromFramework(it.message))
                    },
                )
        }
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
        val snapshot = _state.value
        if (!snapshot.phase.isBusy) {
            return RunnerCommandResult.Accepted
        }
        val activeId = snapshot.activeExecution?.executionId
        if (expectedExecutionId != null && activeId != expectedExecutionId) {
            Timber.d(
                "MaaFrameworkRunnerPort: ignoring stale stopForFailure for %s (active=%s)",
                expectedExecutionId,
                activeId,
            )
            return RunnerCommandResult.Accepted
        }
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedOrigin = if (stopOrigin == StopOrigin.NONE || stopOrigin == StopOrigin.USER_CANCEL) {
            StopOrigin.BUSINESS_FAILURE
        } else {
            stopOrigin
        }
        if (activeId != null) {
            pendingFailureStop.compareAndSet(
                null,
                PendingFailureStop(
                    executionId = activeId,
                    errorCode = normalizedCode,
                    reason = reason.trim(),
                    stopOrigin = normalizedOrigin,
                ),
            )
        }
        var transitioned = false
        _state.update { current ->
            val currentId = current.activeExecution?.executionId
            if (!current.phase.isBusy || (expectedExecutionId != null && currentId != expectedExecutionId)) {
                return@update current
            }
            transitioned = true
            current.copy(phase = RunnerPhase.Stopping)
        }
        if (!transitioned) {
            return RunnerCommandResult.Accepted
        }
        return withContext(MaaDispatchers.IO) {
            if (expectedExecutionId != null && _state.value.activeExecution?.executionId != expectedExecutionId) {
                return@withContext RunnerCommandResult.Accepted
            }
            runCatching {
                val service = servicePort.serviceOrNull() ?: return@runCatching true
                try {
                    service.stopRunWithFailure(normalizedCode, reason)
                } catch (compat: Throwable) {
                    // 兼容升级窗口中尚未重启的旧特权进程（不支持 AIDL 109）：安全降级到 stopRun()，
                    // 终态已由 pendingFailureStop 守住，不会改记为 USER_CANCEL。
                    Timber.w(compat, "stopRunWithFailure unavailable on remote service, falling back to stopRun")
                    service.stopRun()
                }
            }.fold(
                onSuccess = { RunnerCommandResult.Accepted },
                onFailure = {
                    Timber.w(it, "Failed to stop run for failure [%s]", normalizedCode)
                    RunnerCommandResult.Rejected(
                        if (it.message.isNullOrBlank()) uiTextOf(R.string.msg_reject_stop_failed) else uiTextFromFramework(it.message),
                    )
                },
            )
        }
    }

    /**
     * 先连上再投递：连不上时 useService 抛出来的只剩一句英文 message，当不了文案
     * connect 会先刷新授权、必要时发起授权请求，后端换了也会重新绑定
     */
    private suspend fun connectFailure(): Pair<UiText, Throwable?>? = when (val result = servicePort.connect()) {
        ServiceConnectResult.Connected -> null
        is ServiceConnectResult.NotReady -> remoteAccessMessage(result.backend, result.failure) to null
        is ServiceConnectResult.Failed -> result.message() to result.error
    }

    /**
     * 返回 null 表示已受理，否则返回拒绝原因
     * 前面已经 connect 过，这里的 useService 只是取现成连接；中途断了照常抛
     */
    private suspend fun launchOnService(plan: RunPlan, executionId: String): UiText? {
        val piRoot = installer.installedDir()
        return servicePort.useService { service -> prepareAndStart(plan, piRoot, service, executionId) }
    }

    private suspend fun prepareAndStart(
        plan: RunPlan,
        piRoot: File,
        service: RemoteService,
        executionId: String,
    ): UiText? {
        // 调试模式：把 app + 特权进程的 logcat 抓到 external/debug/logcat（对齐 MaaMeow）。
        // 跟主服务同后端；bind 只在首次生效，startCapture 对已抓的 pid 是空操作。
        // 排在 setup 之前：它不依赖 setup，而 setup 失败正是最需要现场的时候
        if (debugMode()) {
            scope.launch(MaaDispatchers.IO) {
                runCatching {
                    val backend = servicePort.currentBackend ?: return@runCatching
                    LogcatServiceManager.bind(backend)
                    LogcatServiceManager.startCapture(
                        appPid = Process.myPid(),
                        servicePid = service.pid(),
                        userDir = AppPaths.LOG_DIR.parentFile!!.absolutePath,
                    )
                }.onFailure { Timber.w(it, "LogcatService startCapture failed") }
            }
        }
        grantSelfBatteryExemption(service)
        var effectivePiRoot = piRoot
        val saltSynced = PetitAgentEnv.syncAccountSaltToPiRoot(
            piRoot = piRoot,
            sourceSaltFile = AccountScopedStatsBus.ensureSaltFile(),
        )
        val initialSetupOk = service.setup(piRoot.absolutePath, AppPaths.LOG_DIR.absolutePath, debugMode())
        // A-01 / PI-01：拉取远端脱敏 stat 诊断并与主应用本地视图对照记录；旧远端不支持时安全降级
        val initialComparison = runCatching {
            val remoteRaw = runCatching { service.getLastSetupDiagnosis() }.getOrNull()
            val remoteReport = PathDiagnosis.parseSetupDiagnosis(remoteRaw)
            val appReport = PathDiagnosis.probeLocal(piRoot, AppPaths.LOG_DIR)
            PathDiagnosis.compare(appReport, remoteReport).also { comparison ->
                ServiceBootLogger.recordPiSetupComparison(comparison, executionId = executionId)
            }
        }.onFailure { Timber.w(it, "PI setup diagnosis comparison failed") }.getOrNull()

        val setupOk = if (initialSetupOk) {
            true
        } else if (initialComparison?.divergence == PathDiagnosis.DIVERGENCE_REMOTE_ONLY_PI_UNAVAILABLE) {
            // 严格仅当本地 PI 就绪而远端不可达（如 sdcardfs EACCES）时触发受控镜像兜底，绝不影响真机热路径
            when (val syncResult = withContext(MaaDispatchers.IO) { piMirrorSyncer.sync(piRoot, service) }) {
                is PiMirrorSyncResult.Success -> {
                    ServiceBootLogger.record(
                        source = "pi_setup",
                        stage = "pi_setup",
                        event = "pi_mirror_staged",
                        executionId = executionId,
                        outcome = "SUCCEEDED",
                        evidence = mapOf(
                            "reused" to syncResult.reused.toString(),
                            "mirrorPathCategory" to PathDiagnosis.pathCategoryOf(syncResult.effectivePiRoot.absolutePath),
                        ),
                    )
                    val retryOk = service.setup(
                        syncResult.effectivePiRoot.absolutePath,
                        AppPaths.LOG_DIR.absolutePath,
                        debugMode(),
                    )
                    runCatching {
                        val retryRemoteRaw = runCatching { service.getLastSetupDiagnosis() }.getOrNull()
                        val retryRemoteReport = PathDiagnosis.parseSetupDiagnosis(retryRemoteRaw)
                        val retryAppReport = initialComparison.appSide
                        val retryComparison = PathDiagnosis.compare(retryAppReport, retryRemoteReport)
                        ServiceBootLogger.recordPiSetupComparison(retryComparison, executionId = executionId)
                    }.onFailure { Timber.w(it, "PI mirror retry diagnosis comparison failed") }
                    if (retryOk) {
                        effectivePiRoot = syncResult.effectivePiRoot
                    }
                    retryOk
                }

                is PiMirrorSyncResult.Failed -> {
                    Timber.w(syncResult.error, "PI mirror fallback failed: %s", syncResult.reason)
                    ServiceBootLogger.record(
                        source = "pi_setup",
                        stage = "pi_setup",
                        event = "pi_mirror_staged",
                        executionId = executionId,
                        outcome = "FAILED",
                        errorCode = PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE,
                        evidence = mapOf("reason" to syncResult.reason),
                        critical = true,
                    )
                    false
                }
            }
        } else {
            false
        }
        if (!setupOk) {
            return uiTextOf(R.string.msg_reject_setup_failed)
        }
        // 环境性开关，不作为拒跑理由：设不上只是不存图，下一轮再试
        runCatching { service.setSaveOnError(saveOnError()) }
            .onFailure { Timber.w(it, "setSaveOnError failed") }
        runCatching { service.setTextInputSink(textInputSink()) }
            .onFailure { Timber.w(it, "setTextInputSink failed") }
        val mode = runMode()
        if (!service.bounded("setVirtualDisplayMode") { it.setVirtualDisplayMode(mode.displayMode) }) {
            return uiTextOf(R.string.msg_reject_switch_display_mode, mode)
        }
        // 主屏模式不建屏也不设分辨率：尺寸是设备当下的物理尺寸，由特权进程侧的采集器供数
        val displayBackend = if (mode == RunMode.BACKGROUND) virtualDisplayBackend() else VirtualDisplayBackend.LEGACY
        var requestedDpi = 0
        val (width, height) = if (mode == RunMode.BACKGROUND) {
            if (!switchVirtualDisplayBackend(service, displayBackend)) {
                return uiTextOf(R.string.msg_reject_display_backend_switch_blocked)
            }
            val preset = resolutionPreset()
            requestedDpi = preset.dpi
            preset.resolution.also { (w, h) ->
                // 屏还在时改分辨率会重建采集，同样可能卡在 native 收尾
                service.bounded("setVirtualDisplayResolution") { it.setVirtualDisplayResolution(w, h, preset.dpi) }
            }
        } else {
            DisplayResolution(0, 0)
        }
        if (service.bounded("startVirtualDisplay", START_DISPLAY_TIMEOUT_MS) { it.startVirtualDisplay() } == DefaultDisplayConfig.DISPLAY_NONE) {
            return when {
                mode == RunMode.FOREGROUND -> uiTextOf(R.string.msg_reject_primary_capture)
                displayBackend == VirtualDisplayBackend.VDM -> uiTextOf(R.string.msg_reject_vdm_display_failed)
                else -> uiTextOf(R.string.msg_reject_virtual_display)
            }
        }

        // 后台模式在建屏确认后立即冻结本轮 displayGeneration，并同步读取实际确认的虚拟屏 DPI 与物理短边
        val virtualDisplayInfoJson = if (mode == RunMode.BACKGROUND) {
            runCatching { service.getVirtualDisplayInfo() }.getOrNull()
        } else {
            null
        }
        if (mode == RunMode.BACKGROUND) {
            runCatching {
                val diagJson = if (virtualDisplayInfoJson.isNullOrBlank()) {
                    runCatching { service.getDisplayDiagnosticsJson(executionId, null) }.getOrNull()
                } else {
                    null
                }
                val fallbackTier = runCatching { service.virtualDisplayFlagTier }.getOrNull()
                parseDisplaySnapshotSummary(
                    virtualDisplayInfoJson = virtualDisplayInfoJson,
                    diagnosticsJson = diagJson,
                    fallbackFlagTier = fallbackTier,
                )?.let { summary -> onDisplaySummaryCaptured?.invoke(summary) }
            }.onFailure { Timber.w(it, "capture display summary after startVirtualDisplay failed") }
        }
        val frozenDisplayGeneration = parseDisplayGeneration(virtualDisplayInfoJson)
        val effectiveDisplayDpi = if (mode == RunMode.BACKGROUND) {
            parseVirtualDisplayDpi(virtualDisplayInfoJson, requestedDpi)
        } else {
            foregroundDisplayDpi().coerceAtLeast(0)
        }
        val effectiveDisplayShortSide = if (mode == RunMode.BACKGROUND) {
            parseVirtualDisplayShortSide(virtualDisplayInfoJson, width, height)
        } else {
            foregroundDisplayShortSide()
        }
        if (frozenDisplayGeneration > 0L) {
            _state.update { current ->
                val exec = current.activeExecution
                if (exec?.executionId == executionId) {
                    current.copy(activeExecution = exec.copy(displayGeneration = frozenDisplayGeneration))
                } else {
                    current
                }
            }
        }

        bindRunnerCallback(
            service,
            ExecutionCallback(
                executionId = executionId,
                taskLabels = plan.taskLabelMap(),
                taskInstanceLabels = plan.taskInstanceLabelMap(),
                taskInstanceIdsByIndex = plan.tasks.map { it.taskInstanceId },
                taskAttemptsByIndex = plan.tasks.map { it.taskAttempt.coerceAtLeast(1) },
            ),
        )

        val payload = RunPlanPayload(
            resourcePaths = resolveEffectiveResourcePaths(
                localPiRoot = piRoot,
                effectivePiRoot = effectivePiRoot,
                planBundlePaths = plan.resourceBundlePaths(),
            ),
            screenWidth = width,
            screenHeight = height,
            displayMode = mode.displayMode,
            tasks = plan.tasks.mapIndexed { idx, it ->
                RuntimeTaskPayload(
                    taskName = it.taskName,
                    entry = it.entry,
                    pipelineOverrides = it.pipelineOverrides,
                    taskInstanceId = it.taskInstanceId.ifBlank { "$executionId:$idx:${it.taskName}" },
                    taskAttempt = it.taskAttempt.coerceAtLeast(1),
                    providesWorldReady = it.providesWorldReady,
                    requiresWorldReady = it.requiresWorldReady,
                    taskCategory = it.taskCategory.wireName,
                )
            },
            agents = plan.agents.map { AgentPayload(it.childExec, it.childArgs) },
            apkPath = apkPath,
            nativeLibraryDir = nativeLibraryDir,
            // 便携式布局下补齐 PI_USER_DATA_DIR 及 PetitMeow 共享环境变量（含 PETIT_DISPLAY_DPI / PETIT_DISPLAY_SHORT_SIDE；镜像模式指向 effectivePiRoot）
            piEnv = resolveEffectivePiEnv(
                plan = plan,
                backend = backendProvider(),
                runMode = mode,
                localPiRoot = piRoot,
                effectivePiRoot = effectivePiRoot,
                foregroundSafeInsets = foregroundSafeInsets(),
                inferenceThreads = inferenceThreadsProvider(),
                inferenceEp = inferenceEpProvider(),
                aiCpuAffinity = aiCpuAffinityProvider(),
                aiNcnnFp16 = aiNcnnFp16Provider(),
                experimentalMobileModels = experimentalMobileModelsProvider(),
                modelPrecisions = modelPrecisionsProvider(),
                displayDpi = effectiveDisplayDpi,
                displayShortSide = effectiveDisplayShortSide,
                accountSaltFile = if (saltSynced) PetitAgentEnv.accountSaltFile(effectivePiRoot).absolutePath else null,
                multiAccountStatsEnabled = AccountScopedStatsBus.registryState.value.multiAccountEnabled,
                fishDetLut = fishDetLutProvider(),
                debugMode = debugMode(),
                traceId = TraceContext.sanitizeTraceId(plan.traceId) ?: TraceContext.generateTraceId(),
                spanId = TraceContext.sanitizeSpanId(plan.spanId) ?: TraceContext.generateSpanId(),
                runId = executionId,
                visionTelemetryCaptureEnabled = visionTelemetryCaptureEnabled(),
            ),
            executionId = executionId,
            displayGeneration = frozenDisplayGeneration,
            requestedDpi = requestedDpi,
            continueOnFailure = plan.continueOnFailure,
            maxConsecutiveFailures = plan.maxConsecutiveFailures,
            autoRelaunchEnabled = plan.autoRelaunchEnabled,
            autoRelaunchMaxAttempts = AppRecoveryPolicyConfig.clampMaxAttempts(plan.autoRelaunchMaxAttempts),
            skipStartAppWhenInWorld = plan.skipStartAppWhenInWorld,
            autoRelaunchOnUnexpectedTaskFailure = plan.autoRelaunchOnUnexpectedTaskFailure,
            autoRelaunchResetAttemptsOnRecovery = plan.autoRelaunchResetAttemptsOnRecovery,
        )
        if (!service.startRun(runPlanWireJson.encodeToString(payload))) {
            return uiTextOf(R.string.msg_reject_service_rejected)
        }
        if (shouldRetryStop(executionId)) {
            runCatching { service.stopRun() }
                .onFailure { Timber.w(it, "Failed to retry stop after run start") }
        }
        return null
    }

    /**
     * 首次切换被拒通常是上一轮遗留的虚拟屏仍在运行：先关掉旧屏再试一次；
     * 仍被拒则由外层明确拒跑，不静默回退到旧后端
     */
    private suspend fun switchVirtualDisplayBackend(
        service: RemoteService,
        backend: VirtualDisplayBackend,
    ): Boolean {
        val mode = backend.aidlMode
        if (service.bounded("setVirtualDisplayBackend") { it.setVirtualDisplayBackend(mode) }) {
            return true
        }
        Timber.i("setVirtualDisplayBackend(%s) rejected while old display active, stopping display and retrying", backend)
        service.bounded("stopVirtualDisplay") { it.stopVirtualDisplay() }
        return service.bounded("setVirtualDisplayBackend") { it.setVirtualDisplayBackend(mode) }
    }

    /** 开跑前经 15s bounded 刷新本应用省电白名单与后台不受限，避免长时间跑任务被 ROM 杀后台 */
    private suspend fun grantSelfBatteryExemption(service: RemoteService) {
        if (packageName.isEmpty() || appUid <= 0) return
        try {
            service.bounded("grantSelfBatteryExemption", PERMISSION_GRANT_TIMEOUT_MS) {
                it.grantPermissions(packageName, appUid, PrivilegedGrant.BATTERY or PrivilegedGrant.BACKGROUND)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: RemoteCallStuckException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "Failed to refresh battery exemption for self")
        }
    }

    private suspend fun <R> RemoteService.bounded(
        call: String,
        timeoutMs: Long = DISPLAY_CALL_TIMEOUT_MS,
        block: (RemoteService) -> R,
    ): R = servicePort.callOrRestart(this, call, timeoutMs, block)

    private fun shouldRetryStop(executionId: String): Boolean {
        val current = _state.value
        return current.phase == RunnerPhase.Stopping &&
            current.activeExecution?.executionId == executionId
    }

    /**
     * 准备失败才把 phase 收回 Idle；onFinished / abort 已经写过终态的不要盖掉
     */
    private fun failPreparation(reason: UiText, executionId: String, error: Throwable? = null): RunnerCommandResult {
        val next = _state.updateAndGet { current ->
            if (current.phase == RunnerPhase.Preparing && current.activeExecution?.executionId == executionId) {
                RunnerState(phase = RunnerPhase.Idle, latestResult = ExecutionResult.Failed(reason))
            } else if (current.phase == RunnerPhase.Stopping &&
                current.activeExecution?.executionId == executionId
            ) {
                RunnerState(phase = RunnerPhase.Idle, latestResult = ExecutionResult.Cancelled(emptyList()))
            } else {
                current
            }
        }
        val rejected = (next.latestResult as? ExecutionResult.Failed)?.reason ?: reason
        return RunnerCommandResult.Rejected(rejected, error)
    }

    /**
     * 原样转成事件，两段分开带；按前缀分类是消费方的事，这里不预先拼串也不丢字段
     *
     * PI 声明了模板就只投递模板：那句话是作者写给用户的，同一条回调再刷一份原始转储只是噪音
     */
    private fun toRunnerEvent(message: String, detailsJson: String): RunnerEvent {
        if (message.isEmpty()) return RunnerEvent.MalformedCallback(detailsJson)
        FocusParser.parse(message, detailsJson)?.let { return RunnerEvent.Focus(it, detailsJson) }
        return RunnerEvent.Callback(message, detailsJson)
    }

    private fun parseDisplayGeneration(infoJson: String?): Long {
        if (infoJson.isNullOrBlank()) return 0L
        return runCatching {
            val obj = Json.parseToJsonElement(infoJson).jsonObject
            obj["displayGeneration"]?.jsonPrimitive?.longOrNull ?: 0L
        }.getOrDefault(0L)
    }

    private fun parseVirtualDisplayDpi(infoJson: String?, fallbackDpi: Int): Int {
        val parsed = if (!infoJson.isNullOrBlank()) {
            runCatching {
                val obj = Json.parseToJsonElement(infoJson).jsonObject
                val actual = obj["actualDpi"]?.jsonPrimitive?.intOrNull ?: 0
                val configured = obj["dpi"]?.jsonPrimitive?.intOrNull ?: 0
                when {
                    actual > 0 -> actual
                    configured > 0 -> configured
                    else -> 0
                }
            }.getOrDefault(0)
        } else {
            0
        }
        return if (parsed > 0) parsed else fallbackDpi.coerceAtLeast(0)
    }

    /**
     * 解析后台虚拟屏真实物理短边像素：
     * 优先建屏确认的 `min(actualWidth, actualHeight)`，回退 `min(width, height)`、
     * `min(requestedWidth, requestedHeight)` 以及本轮请求预设 `min(fallbackWidth, fallbackHeight)`。
     */
    internal fun parseVirtualDisplayShortSide(
        infoJson: String?,
        fallbackWidth: Int,
        fallbackHeight: Int,
    ): Int? {
        val parsed = if (!infoJson.isNullOrBlank()) {
            runCatching {
                val obj = Json.parseToJsonElement(infoJson).jsonObject
                val actualW = obj["actualWidth"]?.jsonPrimitive?.intOrNull ?: 0
                val actualH = obj["actualHeight"]?.jsonPrimitive?.intOrNull ?: 0
                val cfgW = obj["width"]?.jsonPrimitive?.intOrNull ?: 0
                val cfgH = obj["height"]?.jsonPrimitive?.intOrNull ?: 0
                val reqW = obj["requestedWidth"]?.jsonPrimitive?.intOrNull ?: 0
                val reqH = obj["requestedHeight"]?.jsonPrimitive?.intOrNull ?: 0
                PetitAgentEnv.resolveDisplayShortSide(actualW, actualH)
                    ?: PetitAgentEnv.resolveDisplayShortSide(cfgW, cfgH)
                    ?: PetitAgentEnv.resolveDisplayShortSide(reqW, reqH)
            }.getOrNull()
        } else {
            null
        }
        return parsed ?: PetitAgentEnv.resolveDisplayShortSide(fallbackWidth, fallbackHeight)
    }

    private companion object {
        /** 对账间隔：Running / Stopping 期问，问一次是一次 binder 往返，不必更密 */
        const val RECONCILE_INTERVAL_MS = 5_000L

        /**
         * 一次否定读数之后的宽限
         *
         * 特权进程收尾时先收回 running 再发 onFinished，中间那一瞬问到的就是
         * 「没在跑」。onFinished 是 oneway 调用，微秒级就该落地，等这么久足够分辨
         */
        const val RECONCILE_GRACE_MS = 2_000L

        /** 采集截帧的单次期限：一帧写盘就几毫秒，拖到 2s 已属特权进程出事，丢掉这一张就是 */
        val FRAME_SAVE_TIMEOUT = 2.seconds

        /** 开跑前刷新省电与后台权限上限：后台权限最多串行两条 5s shell，15s 留足正常慢机余量 */
        const val PERMISSION_GRANT_TIMEOUT_MS = 15_000L
    }
}

/**
 * 特权进程是不是「已经没了」
 *
 * [PrivilegedServiceState.Error] 必须算进来：授权失效时 bind() 会不经
 * Connecting/Disconnected 直接把状态置 Error（`RemoteServiceManager.kt:237-245`），
 * 漏掉它 phase 会永久停在 Running，UI 全灰且前台服务不退。
 *
 * Preparing 期间不算：那时 start 自己在连，换后端会先 unbind 再重绑，
 * 冒出来的 Disconnected/Connecting 是正常过程，提前收回执行态会投出孤儿轮。
 */
internal fun remoteGoneDuring(serviceState: PrivilegedServiceState, phase: RunnerPhase): Boolean =
    when (serviceState) {
        PrivilegedServiceState.Died -> true
        PrivilegedServiceState.Disconnected,
        PrivilegedServiceState.Connecting,
        PrivilegedServiceState.Error,
        -> phase == RunnerPhase.Running || phase == RunnerPhase.Stopping

        else -> false
    }
