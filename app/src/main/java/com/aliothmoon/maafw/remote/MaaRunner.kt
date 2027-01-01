package com.aliothmoon.maafw.remote

import android.os.SystemClock
import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaAgentClientLibrary
import com.aliothmoon.maafw.maa.MaaAgentClientLoader
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.maa.MaaGlobalOption
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.maa.PetitInProcAgentLoader
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.maa.ResolvedInProcLibrary
import com.aliothmoon.maafw.remote.internal.ActivityUtils
import com.aliothmoon.maafw.remote.internal.AppWatchdog
import com.aliothmoon.maafw.remote.internal.BackgroundDisplay
import com.aliothmoon.maafw.remote.internal.GameCachePathResolver
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager
import com.aliothmoon.maafw.remote.internal.PrivilegedCoroutineGuard
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.runner.AppRelaunchRecoveryGuard
import com.aliothmoon.maafw.runner.CallbackFilter
import com.aliothmoon.maafw.runner.DispatchTaskSpec
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.runner.InputRecoveryDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.L4RelaunchResult
import com.aliothmoon.maafw.runner.MaaNativeHelpers
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.PrepareFailureCode
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.RecoveryRuntimeSnapshot
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunOutcome
import com.aliothmoon.maafw.runner.RunOutcomeMapper
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RunSummaryWire
import com.aliothmoon.maafw.runner.SharedTaskQueueExecutor
import com.aliothmoon.maafw.runner.SharedTaskQueueHooks
import com.aliothmoon.maafw.runner.SharedTaskQueueItem
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskCategory
import com.aliothmoon.maafw.runner.TaskOutcomeWire
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.aliothmoon.maafw.third.Ln
import com.sun.jna.Pointer
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.put
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

/**
 * 特权进程内的 MaaFramework 执行器
 *
 * native handle 全部只存在于这里；app 侧只经 binder 拿事件与结果
 * 单工作线程串行：MaaFramework 的一个 Tasker 同时只跑一轮
 */
class MaaRunner(
    private val agentHost: AgentHost,
    private val onRunFinished: () -> Unit = {},
    private val onReleaseTouches: (runId: String, displayId: Int) -> Boolean = { _, _ -> true },
    private val currentDisplayGeneration: () -> Long = { 0L },
    idleAgentReleaseDelayMs: Long = MaaRunnerIdleMemoryReaper.DEFAULT_IDLE_TTL_MS,
    private val frameworkLibraryProvider: () -> MaaFrameworkLibrary? = { MaaFrameworkLoader.library },
    private val onRunFinishedForSession: (Long) -> Unit = {},
    isAppStrictlyOnVirtualDisplay: (packageName: String) -> Boolean = ::defaultIsAppStrictlyOnVirtualDisplay,
    getInputRecoveryDiagnosticsJson: () -> String = { "" },
    relaunchTargetAppForRecovery: (packageName: String, recreateVd: Boolean, reason: String) -> String =
        ::defaultRelaunchTargetAppForRecovery,
    private val watchdogStateProvider: () -> Int = {
        runCatching { AppWatchdog.state.value }.getOrDefault(AppWatchdog.STATE_IDLE)
    },
    private val activeBackgroundDisplayId: () -> Int = {
        runCatching { BackgroundDisplay.displayId() }.getOrDefault(DefaultDisplayConfig.DISPLAY_NONE)
    },
    private val nowElapsedMs: () -> Long = ::defaultMonotonicElapsedMs,
) {

    @Volatile
    private var strictOnVirtualDisplayCallback: (packageName: String) -> Boolean = isAppStrictlyOnVirtualDisplay

    @Volatile
    private var inputRecoveryDiagnosticsCallback: () -> String = getInputRecoveryDiagnosticsJson

    @Volatile
    private var relaunchTargetAppCallback: (packageName: String, recreateVd: Boolean, reason: String) -> String =
        relaunchTargetAppForRecovery

    /** 供 [RemoteServiceImpl] 挂载 AIDL #132/#133/#134 实时恢复实现，无需破坏旧构造签名。 */
    fun bindRecoveryCallbacks(
        isAppStrictlyOnVirtualDisplay: (packageName: String) -> Boolean,
        getInputRecoveryDiagnosticsJson: () -> String,
        relaunchTargetAppForRecovery: (packageName: String, recreateVd: Boolean, reason: String) -> String,
    ) {
        strictOnVirtualDisplayCallback = isAppStrictlyOnVirtualDisplay
        inputRecoveryDiagnosticsCallback = getInputRecoveryDiagnosticsJson
        relaunchTargetAppCallback = relaunchTargetAppForRecovery
    }

    // agent child 由这条线程 fork，PDEATHSIG 认线程：线程被换掉时 child 一并收走，下一轮判不可复用重拉
    private val worker = Executors.newSingleThreadExecutor { r ->
        Thread(r, "maa-runner").apply { isDaemon = true }
    }

    /** Binder stop can arrive while the worker is still preparing native handles. */
    private val lifecycleLock = Any()
    private val shuttingDown = AtomicBoolean(false)
    internal val idleReaper = MaaRunnerIdleMemoryReaper(idleTtlMs = idleAgentReleaseDelayMs)
    private var running = false
    private var activeSessionSeq = 0L
    private var userStopRequested = false
    private var failureStopRequested = false
    private var failureStopCode: String? = null
    private var failureStopReason: String? = null
    private var activeCoordinator: RunDispatchCoordinator? = null
    @Volatile
    private var activeColdStartTask: Boolean = false
    private val callbackRef = AtomicReference<IMaaRunnerCallback?>()

    /**
     * 当前运行轮与在线 Agent 共享的原子结果目录；复用 live agent 时严格校验与启动目录一致，
     * 防止写到新目录而旧进程仍写旧目录导致误判 RESULT_MISSING。
     */
    @Volatile
    private var preferredResultDir: File = File(DEFAULT_RESULT_DIR)
    private var loadedResultDir: File? = null
    private val activeResultChannel = AtomicReference<AgentResultChannel?>()

    /** 按 executionId 保留最近数轮权威终态摘要 JSON，供 AIDL 107 兜底 oneway 回调丢失。 */
    private val lastRunSummaries = ConcurrentHashMap<String, String>()
    private val summaryOrder = ArrayDeque<String>()

    // native handle（controller 句柄读写受 controllerLock 保护，防止并发 saveCachedImage 与销毁产生 UAF）
    private val controllerLock = ReentrantReadWriteLock()
    private var resource: Pointer? = null
    private var controller: Pointer? = null
    private var tasker: Pointer? = null

    /** 已构建的 resource 对应的路径；变了就重建 */
    private var loadedResourcePaths: List<String> = emptyList()

    /** 已构建的 resource 对应的热更包指纹（archiveSha256）；同路径热更从 v1 升 v2 时强制重建 */
    private var loadedHotfixFingerprint: String? = null

    /**
     * 已建 controller 绑定的 display_id；变了必须重建
     *
     * 光判 `MaaControllerConnected` 不够：切运行模式后旧 controller 仍报 connected，
     * 但它的 display_id 指向的屏已经销毁了，`start_app` 会拿着废 id 去 launchDisplayId
     * 而被系统拒（`SecurityException: Permission Denial ... with launchDisplayId=<旧 id>`）
     */
    private var boundDisplayId: Int? = null

    /**
     * 已建 controller 绑定的主屏采集分辨率（仅 DisplayMode.PRIMARY 追踪）；
     * 物理主屏竖→横旋转后 PrimaryDisplayManager 会重建采集器，若继续沿用旧 controller，
     * screen_resolution 会与帧缓冲/触摸空间错位，必须销毁重建。
     */
    private var boundResolution: Pair<Int, Int>? = null

    /** agent child 的 cwd，对齐上游 MaaPiCli 的 `agent.cwd = resource_dir_` */
    private var projectRoot: String? = null

    /**
     * 与 resource 同生命周期：client 绑在 resource 上，resource 重建则整批重来
     * 另外每个 client 还登记着当前的 resource / controller / tasker（见 [registerAgentSinks]）；
     * 所有变更均在 [lifecycleLock] 下提交不可变快照，杜绝 Binder 线程 stop 与 worker 线程 release 产生 TOCTOU UAF。
     */
    @Volatile
    private var agents: List<ActiveAgent> = emptyList()
    private var loadedAgents: List<AgentPayload> = emptyList()
    /**
     * 已启动 agent 子进程继承的环境变量快照；同进程热切「后台虚拟屏 <-> 前台主屏」或更新
     * `PETIT_SAFE_INSETS` / `PETIT_DISPLAY_MODE` 时必须重拉子进程，禁止复用旧环境进程。
     */
    private var loadedPiEnv: Map<String, String>? = null
    private var loadedInProcTag: String? = null

    /** 允许纯 JVM 单测注入伪进程内 Agent 库，默认直接解析内置/热补丁 `.so`。 */
    internal var inProcLibraryProvider: () -> ResolvedInProcLibrary? = { PetitInProcAgentLoader.resolveForRun() }

    /** app 侧经 binder 现读设置后设置；不设时框架核心默认 false，出错不存现场图 */
    @Volatile
    private var saveOnError = true

    internal class InProcOutputRelay(
        private val onImmediateLine: (line: String, fromStderr: Boolean) -> Unit,
        private val onBatchedOutput: (batch: String, fromStderr: Boolean) -> Unit,
    ) : AutoCloseable {
        private val flusher = Executors.newSingleThreadScheduledExecutor { target ->
            Thread(target, "inproc-agent-out-flush").apply {
                isDaemon = true
                uncaughtExceptionHandler =
                    PrivilegedCoroutineGuard.workerThreadExceptionHandler("MaaRunner.inprocOutputFlush")
            }
        }
        private val stdoutBatcher = AgentOutputBatcher(false, flusher, onBatchedOutput)
        private val stderrBatcher = AgentOutputBatcher(true, flusher, onBatchedOutput)

        fun accept(line: String, fromStderr: Boolean) {
            PrivilegedCoroutineGuard.runGuardedStep("MaaRunner.inprocOutputAccept") {
                val tag = if (fromStderr) "agent!" else "agent|"
                Ln.i("$tag ${line.stripAnsiEscapes()}")
                onImmediateLine(line, fromStderr)
                if (fromStderr) stderrBatcher.add(line) else stdoutBatcher.add(line)
            }
        }

        fun flush() {
            PrivilegedCoroutineGuard.runGuardedStep("MaaRunner.inprocOutputFlush") {
                stdoutBatcher.flush()
                stderrBatcher.flush()
            }
        }

        override fun close() {
            flush()
            flusher.shutdownNow()
        }
    }

    internal class ActiveAgent(
        val client: Pointer? = null,
        val session: AgentSession? = null,
        val inProc: PetitInProcAgentSession? = null,
        val inProcOutput: InProcOutputRelay? = null,
    ) {
        /** 这个 client 当前登记着的对象；null 表示还没登记（进程内直连不走 client sink） */
        var sinks: SinkTargets? = null
        private var destroyed = false

        val executable: String
            get() = inProc?.executable ?: session?.executable.orEmpty()

        fun isAlive(agentLib: MaaAgentClientLibrary?): Boolean =
            inProc?.isAlive()
                ?: (session?.isAlive() == true &&
                    client != null &&
                    agentLib != null &&
                    agentLib.MaaAgentClientAlive(client).toInt() != 0)

        /**
         * 上游 40b8be11：TCP 子进程退出后立即将挂起的 RPC 超时缩至 1ms，防止 stop 挂死 10 分钟；
         * 进程内直连（inProc != null）、仍存活或已销毁句柄一律跳过，与 [destroy] 互斥杜绝 UAF。
         */
        @Synchronized
        fun failPendingCalls(agentLib: MaaAgentClientLibrary?) {
            if (destroyed || inProc != null || client == null || session == null || session.isAlive()) return
            runCatching { agentLib?.MaaAgentClientSetTimeout(client, AGENT_GONE_TIMEOUT_MILLIS) }
        }

        @Synchronized
        fun destroy(agentLib: MaaAgentClientLibrary?) {
            if (destroyed) return
            destroyed = true
            if (client != null) {
                runCatching { agentLib?.MaaAgentClientDestroy(client) }
            }
        }

        fun flushOutput() {
            session?.flushOutput()
            inProcOutput?.flush()
        }

        fun requestStop() {
            inProc?.requestStop()
        }

        fun resetStop() {
            inProc?.resetStop()
        }

        fun updateRunEnv(runEnv: Map<String, String>) {
            inProc?.updateRunEnv(runEnv)
        }

        fun setTaskAudioDemand(needed: Boolean) {
            inProc?.setTaskAudioDemand(needed)
        }
    }

    /** JNA Pointer 按地址判等 */
    internal data class SinkTargets(val resource: Pointer, val controller: Pointer, val tasker: Pointer)

    /** 换 controller 时退下来的旧对象，等 agent 改登记到新对象上之后再拆 */
    private class RetiredHandles(val controller: Pointer?, val tasker: Pointer?)

    /** [detail] 只进 logcat，过 binder 的是 [outcome] 与 [reason] */
    internal class PrepareFailure(val detail: String, val outcome: Int, val reason: String) {
        companion object {
            fun of(code: String, detail: String = code) = PrepareFailure(detail, RunOutcome.PREPARE_FAILED, code)
        }
    }

    fun setProjectRoot(path: String) {
        projectRoot = path
    }

    /** JNA 回调必须被强引用住，否则会被 GC，native 回调时踩空 */
    private val eventSink = MaaFrameworkLibrary.MaaEventCallback { _, message, detailsJson, _ ->
        Ln.i("MaaEventCallback on $message")
        runCatching {
            val msg = message.orEmpty()
            val details = detailsJson.orEmpty()
            if (CallbackFilter.isConsumed(msg, details)) callbackRef.get()?.onEvent(msg, details)
        }.onFailure {
            // 回调穿回 native 会直接崩进程
            Ln.w("MaaRunner: event dispatch failed: ${it.message}")
        }
    }

    fun setCallback(callback: IMaaRunnerCallback?) {
        callbackRef.set(callback)
    }

    /** agent child 的一行输出；由 [AgentHost] 的泵线程调用，app 侧不在时静默丢弃 */
    fun onAgentLine(line: String, fromStderr: Boolean) {
        if (!fromStderr) {
            // 直接在输出泵线程截获 @@PETIT:TASK_RESULT@@ 兜底回执，绝不经 DROP_OLDEST 事件流
            activeResultChannel.get()?.onDirectAgentOutput(line)
        }
        notify { onAgentOutput(line, fromStderr) }
    }

    /** 由 [AgentHost] 等 child 退出的那条线程调用；不在这里重拉，下一轮 [prepareAgents] 见它死了自会整批重来 */
    fun onAgentExited(exit: AgentExit) {
        notify { onAgentExited(exit.index, exit.executable, exit.exitCode, exit.crashReport) }
        agents.getOrNull(exit.index)?.failPendingCalls(MaaAgentClientLoader.library)
    }

    /**
     * 把 controller 手里那张缓存帧落到 [path]，供 focus 模板的 `{image}` 用
     *
     * 走文件而不是把字节回传：一张 720p PNG 动辄几百 KB，binder 事务缓冲总共才 1MB，
     * 直接传是在赌。落点由 app 侧给，它挑的是双方都读得到的外部私有目录
     */
    fun saveCachedImage(path: String): Boolean = controllerLock.read {
        val lib = frameworkLibraryProvider() ?: return false
        val ctrl = controller ?: return false
        MaaNativeHelpers.saveCachedImage(lib, ctrl, path) { e ->
            Ln.w("MaaRunner: saveCachedImage failed: ${e.message}")
        }
    }

    /**
     * 全局选项是进程级单例，setup 时设一次即可
     *
     * 不设 LOG_DIR 时 MaaFramework 按进程 CWD 解析 `maa.log` 与 Screencap 动作的落点，
     * 特权进程的 CWD 不可写，Screencap 会直接失败
     */
    fun applyGlobalOptions(logDir: String, debug: Boolean) {
        val lib = MaaFrameworkLoader.library ?: return
        MaaNativeHelpers.applyGlobalOptions(
            lib = lib,
            logDir = logDir,
            debug = debug,
            saveOnError = saveOnError,
            applyDebugModeFlag = false,
            onLogDirFailed = { Ln.w("MaaRunner: set LOG_DIR failed: $it") },
        )
        // 日志目录确认可写时，将原子结果目录就近落于其子目录，避开部分设备 /data/local/tmp 清理策略
        val candidate = File(logDir, ".run-results")
        if ((candidate.isDirectory || candidate.mkdirs()) && candidate.canWrite()) {
            preferredResultDir = candidate
        }
        Ln.i("MaaRunner: global options applied, logDir=$logDir debug=$debug")
    }

    /** binder 途径独立更新；立即生效，PipelineTask 每次出错时现读这个进程级单例 */
    fun setSaveOnError(enabled: Boolean) {
        saveOnError = enabled
        MaaFrameworkLoader.library?.let { MaaNativeHelpers.setBoolOption(it, MaaGlobalOption.SAVE_ON_ERROR, enabled) }
        Ln.i("MaaRunner: saveOnError=$enabled")
    }

    fun isRunning(): Boolean = synchronized(lifecycleLock) { running }

    /** 当前是否正在执行冷启动进游阶段任务（供 StaleFrameGuard 放宽 Unity 开屏白屏宽限期）。 */
    fun isColdStartTaskActive(): Boolean = activeColdStartTask

    /** 供 RemoteService.getLastRunResultJson(107) 同步拉取权威收口结果，兜底 oneway 回调丢失。 */
    fun getLastRunResultJson(executionId: String): String {
        if (executionId.isBlank()) return ""
        return lastRunSummaries[executionId].orEmpty()
    }

    private fun storeRunSummary(executionId: String, summaryJson: String) {
        if (executionId.isBlank()) return
        synchronized(summaryOrder) {
            lastRunSummaries[executionId] = summaryJson
            summaryOrder.remove(executionId)
            summaryOrder.addLast(executionId)
            while (summaryOrder.size > MAX_CACHED_SUMMARIES) {
                val evicted = summaryOrder.removeFirst()
                lastRunSummaries.remove(evicted)
            }
        }
    }

    /** 立即返回；执行进度与结果走 [IMaaRunnerCallback] */
    fun start(payloadJson: String, runSessionSeq: Long = 0L): Boolean {
        val runGen: Long
        synchronized(lifecycleLock) {
            if (shuttingDown.get()) {
                Ln.w("MaaRunner: ignoring start while shutting down")
                return false
            }
            if (running) {
                Ln.w("MaaRunner: already running")
                return false
            }
            running = true
            activeSessionSeq = runSessionSeq
            userStopRequested = false
            failureStopRequested = false
            failureStopCode = null
            failureStopReason = null
            runGen = idleReaper.onRunStarted()
        }
        val payload = runCatching { runPlanWireJson.decodeFromString<RunPlanPayload>(payloadJson) }
            .getOrElse {
                synchronized(lifecycleLock) {
                    running = false
                    activeSessionSeq = 0L
                }
                if (!shuttingDown.get()) scheduleIdleAgentRelease(runGen)
                Ln.e("MaaRunner: bad payload: ${it.message}")
                return false
            }
        runCatching { worker.execute { runPlan(payload, runGen, runSessionSeq) } }
            .onFailure { err ->
                synchronized(lifecycleLock) {
                    running = false
                    activeSessionSeq = 0L
                }
                Ln.w("MaaRunner: worker rejected start: ${err.message}")
                return false
            }
        return true
    }

    /** 幂等：未在跑时也返回 true，避免 app 侧为了停止先查状态 */
    fun stop(expectedSessionSeq: Long? = null): Boolean {
        val lib = frameworkLibraryProvider() ?: return false
        return stopWithLibrary(lib, expectedSessionSeq)
    }

    internal fun stopWithLibrary(
        lib: MaaFrameworkLibrary,
        expectedSessionSeq: Long? = null,
    ): Boolean {
        val agentsSnapshot: List<ActiveAgent>
        val taskerHandle: Pointer?
        synchronized(lifecycleLock) {
            if (!running) return true
            if (expectedSessionSeq != null && activeSessionSeq != 0L && activeSessionSeq != expectedSessionSeq) {
                Ln.i("MaaRunner: ignoring stale stop for session=$expectedSessionSeq (active=$activeSessionSeq)")
                return true
            }
            userStopRequested = true
            activeCoordinator?.markUserStopRequested()
            // 首因已锁定 BUSINESS_FAILURE 时，迟到的用户 stop() 绝不覆写 stop_signal.json，防止 Agent 误报为用户取消
            if (!failureStopRequested) {
                val execId = activeCoordinator?.executionId.orEmpty()
                activeResultChannel.get()?.writeStopSignal(
                    executionId = execId,
                    stopOrigin = StopOrigin.USER_CANCEL.name,
                    errorCode = "TASK_CANCELLED",
                    reason = "",
                )
            }
            agentsSnapshot = agents
            taskerHandle = tasker
            agentsSnapshot.forEach { it.requestStop() }
            taskerHandle?.let(lib::MaaTaskerPostStop)
        }
        return true
    }

    /**
     * 业务/配置硬拒收熔断停机：锁定 BUSINESS_FAILURE 与首因错误码，严禁调用 markUserStopRequested()。
     */
    fun stopForFailure(
        errorCode: String,
        reason: String = "",
        expectedSessionSeq: Long? = null,
    ): Boolean {
        val lib = MaaFrameworkLoader.library ?: return false
        return stopForFailureWithLibrary(lib, errorCode, reason, expectedSessionSeq)
    }

    internal fun stopForFailureWithLibrary(
        lib: MaaFrameworkLibrary,
        errorCode: String,
        reason: String = "",
        expectedSessionSeq: Long? = null,
    ): Boolean {
        val normalized = RunOutcomeMapper.normalizeFailureStop(errorCode, reason, StopOrigin.BUSINESS_FAILURE)
        synchronized(lifecycleLock) {
            if (!running) return true
            if (expectedSessionSeq != null && activeSessionSeq != 0L && activeSessionSeq != expectedSessionSeq) {
                Ln.i("MaaRunner: ignoring stale stopForFailure for session=$expectedSessionSeq (active=$activeSessionSeq)")
                return true
            }
            failureStopRequested = true
            if (failureStopCode.isNullOrBlank()) {
                failureStopCode = normalized.errorCode
            }
            if (failureStopReason.isNullOrBlank() && normalized.reason.isNotEmpty()) {
                failureStopReason = normalized.reason
            }
            val effectiveCode = failureStopCode ?: normalized.errorCode
            val effectiveReason = failureStopReason.orEmpty()
            activeCoordinator?.markBusinessFailureStopRequested(
                errorCode = effectiveCode,
                reason = effectiveReason,
                origin = normalized.stopOrigin,
            )
            val execId = activeCoordinator?.executionId.orEmpty()
            activeResultChannel.get()?.writeStopSignal(
                executionId = execId,
                stopOrigin = normalized.stopOrigin.name,
                errorCode = effectiveCode,
                reason = effectiveReason,
            )
            agents.forEach { it.requestStop() }
            tasker?.let(lib::MaaTaskerPostStop)
        }
        return true
    }

    internal fun attachRunningContextForTest(
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        taskerHandle: Pointer? = null,
    ) {
        synchronized(lifecycleLock) {
            running = true
            userStopRequested = false
            failureStopRequested = false
            failureStopCode = null
            failureStopReason = null
            activeCoordinator = coordinator
            tasker = taskerHandle
            activeResultChannel.set(resultChannel)
        }
    }

    /**
     * 响应跨进程 `onTrimMemory`：运行中严格忽略不打断任务，空闲时按分级释放 ORT 会话或全量原生句柄。
     */
    fun trimMemory(level: Int) {
        val action: RemoteTrimAction
        val snapshotGen: Long
        synchronized(lifecycleLock) {
            if (shuttingDown.get()) return
            if (running) {
                Ln.d("MaaRunner: trimMemory(level=$level) skipped while running")
                return
            }
            action = classifyRemoteTrimAction(level = level, isRunning = false)
            if (action == RemoteTrimAction.NONE) return
            // 与 running 检查在同一把 lifecycleLock 内原子抓取代次快照，杜绝 TOCTOU 竞态
            snapshotGen = idleReaper.currentGeneration()
        }
        runCatching {
            worker.execute {
                // worker 内二次核对空闲与代次，确认未跨轮后再代次敏感取消 pending 定时器并释放
                if (shuttingDown.get() || isRunning() || !idleReaper.isCurrentGeneration(snapshotGen)) return@execute
                if (!idleReaper.cancelPendingIfGeneration(snapshotGen)) return@execute
                executeMemoryRelease(action = action, reason = "trimMemory(level=$level)")
            }
        }.onFailure { err ->
            if (!shuttingDown.get()) Ln.w("MaaRunner: trimMemory dispatch failed: ${err.message}")
        }
    }

    fun destroy() {
        shuttingDown.set(true)
        idleReaper.close()
        // 跑着的那轮先叫停，worker 才腾得出手来拆
        stop()
        // 拆 native 排到 worker 上：handle 只归它管，而且它一退 child 就被 PDEATHSIG 收走，得拆完再停
        runCatching {
            worker.submit { releaseNative() }.get(DESTROY_TIMEOUT_MILLIS, TimeUnit.MILLISECONDS)
        }.onFailure {
            // 那一轮停不下来就不拆了：进程随后就退，child 跟着 PDEATHSIG 走
            Ln.w("MaaRunner: native release skipped on destroy: $it")
        }
        worker.shutdownNow()
    }

    internal fun isStrictDisplayVerification(payload: RunPlanPayload): Boolean =
        payload.displayMode == DisplayMode.BACKGROUND && payload.strictDisplayVerification

    private fun runPlan(payload: RunPlanPayload, runGen: Long, runSessionSeq: Long) {
        val executionId = payload.executionId.ifBlank { "remote-${System.nanoTime()}" }
        // Fail-closed: strict background mode stays enabled even if payload.displayGeneration <= 0L
        // so RunDispatchCoordinator blocks business tasks with DISPLAY_NOT_READY instead of fail-open.
        val strictDisplay = isStrictDisplayVerification(payload)
        val coordinator = RunDispatchCoordinator(
            executionId = executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = strictDisplay,
        )
        synchronized(lifecycleLock) {
            activeCoordinator = coordinator
            applyStopStateLocked(coordinator)
        }

        var summary: RunSummaryWire? = null
        try {
            val lib = frameworkLibraryProvider()
            if (lib == null) {
                Ln.e("MaaRunner: libMaaFramework.so not loaded")
                summary = coordinator.buildRunSummary(
                    fatalOutcome = RunOutcome.PREPARE_FAILED,
                    fatalReason = PrepareFailureCode.FRAMEWORK_NOT_LOADED,
                    currentDisplayGeneration = currentDisplayGeneration(),
                )
                return
            }
            val prepared = prepare(lib, payload)
            if (prepared != null) {
                summary = when {
                    isFailureStopRequested() -> {
                        val failCode = synchronized(lifecycleLock) {
                            applyStopStateLocked(coordinator)
                            failureStopCode ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        }
                        coordinator.buildRunSummary(
                            fatalOutcome = RunOutcome.COMPLETED_WITH_FAILURES,
                            fatalReason = failCode,
                            currentDisplayGeneration = currentDisplayGeneration(),
                        )
                    }
                    isUserStopRequested() -> {
                        coordinator.markUserStopRequested()
                        coordinator.buildRunSummary(
                            fatalOutcome = RunOutcome.CANCELLED,
                            fatalReason = "",
                            currentDisplayGeneration = currentDisplayGeneration(),
                        )
                    }
                    else -> {
                        Ln.e("MaaRunner: prepare failed: ${prepared.detail}")
                        coordinator.buildRunSummary(
                            fatalOutcome = prepared.outcome,
                            fatalReason = prepared.reason,
                            currentDisplayGeneration = currentDisplayGeneration(),
                        )
                    }
                }
                return
            }

            val currentTasker = synchronized(lifecycleLock) { tasker }
                ?: run {
                    summary = coordinator.buildRunSummary(
                        fatalOutcome = RunOutcome.PREPARE_FAILED,
                        fatalReason = PrepareFailureCode.TASKER_CREATE,
                        currentDisplayGeneration = currentDisplayGeneration(),
                    )
                    return
                }
            val resultDir = loadedResultDir ?: resolveWritableResultDir()
            val channel = AgentResultChannel(resultDir).also { it.ensureReadyAndPrune() }
            activeResultChannel.set(channel)

            summary = executeTaskQueue(
                lib = lib,
                currentTasker = currentTasker,
                payload = payload,
                coordinator = coordinator,
                resultChannel = channel,
                hasAgents = agents.isNotEmpty(),
                flushAgents = { agents.forEach { runCatching { it.flushOutput() } } },
                refreshTaskerBeforeTask = if (payload.displayMode == DisplayMode.PRIMARY) {
                    { activeTasker -> refreshPrimaryTaskerIfResolutionChanged(lib, payload, activeTasker) }
                } else {
                    null
                },
            )
        } catch (e: Throwable) {
            val reason = "${e.javaClass.simpleName}: ${e.message}"
            Ln.e("MaaRunner: run failed: $reason")
            summary = coordinator.buildRunSummary(
                fatalOutcome = RunOutcome.FAILED,
                fatalReason = reason,
                currentDisplayGeneration = currentDisplayGeneration(),
            )
        } finally {
            // 无论任务正常结束还是异常中断，立刻关闭按需音频采集并解除 C++ 上膛门控
            agents.forEach { runCatching { it.setTaskAudioDemand(false) } }
            runCatching { awaitTaskerStopped() }
                .onFailure { Ln.w("MaaRunner: waiting for tasker to stop aborted: $it") }
            // 自动任务收尾兜底：无论正常结束、异常中断还是停控，释放归属本次自动化的触控槽，并将 false/异常传播进终态摘要
            val finalSummary = finalizeRunCleanupAndSummary(
                payload = payload,
                coordinator = coordinator,
                summary = summary,
                currentDisplayGen = currentDisplayGeneration(),
            )
            val summaryJson = runPlanWireJson.encodeToString(finalSummary)
            storeRunSummary(executionId, summaryJson)
            activeResultChannel.getAndSet(null)?.clearStopSignal()
            activeColdStartTask = false
            // agent 输出按窗口攒批，晚于终局到 app 就进不了这一轮的日志；在释放 running 锁前同一线程先交，顺序不会乱
            agents.forEach { runCatching { it.flushOutput() } }
            // 必须在释放 running=false 之前完成本轮收尾回调（onRunFinished），
            // 阻止下一轮 startRun 在旧轮收尾前抢入并被旧轮收尾误杀守护与在途触控。
            runCatching { onRunFinishedForSession(runSessionSeq) }
                .onFailure { Ln.w("MaaRunner: onRunFinishedForSession failed: ${it.message}") }
            runCatching(onRunFinished)
                .onFailure { Ln.w("MaaRunner: onRunFinished failed: ${it.message}") }
            synchronized(lifecycleLock) {
                running = false
                activeSessionSeq = 0L
                userStopRequested = false
                failureStopRequested = false
                failureStopCode = null
                failureStopReason = null
                activeCoordinator = null
            }
            notify { onRunSummaryJson(executionId, summaryJson) }
            notify { onFinished(finalSummary.runOutcome, finalSummary.reason) }
            if (!shuttingDown.get()) {
                scheduleIdleAgentRelease(runGen)
            }
        }
    }

    /**
     * 特权执行端的权威任务派发循环（由 [runPlan] 直接调用，亦供 JVM 回归单测注入伪 [MaaFrameworkLibrary] 验证）。
     *
     * 所有依赖放行、业务终态、缺回执 `RESULT_MISSING`、迟到/取消区分均在派发下一任务之前同步完成，
     * 严禁依赖 stdout 文本、静默 sleep 或瞬时 `MaaTaskerStopping`。
     */
    internal fun executeTaskQueue(
        lib: MaaFrameworkLibrary,
        currentTasker: Pointer,
        payload: RunPlanPayload,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        flushAgents: () -> Unit = {},
        receiptWaitMs: Long = AgentResultChannel.DEFAULT_RECEIPT_WAIT_MS,
        refreshTaskerBeforeTask: ((Pointer) -> Pointer?)? = null,
        recoveryGuard: AppRelaunchRecoveryGuard = AppRelaunchRecoveryGuard(),
    ): RunSummaryWire {
        val executionId = coordinator.executionId
        val queueItems = payload.tasks.map { task ->
            SharedTaskQueueItem(
                taskName = task.taskName,
                entry = task.entry,
                pipelineOverrides = task.pipelineOverrides,
                taskInstanceId = task.taskInstanceId,
                taskAttempt = task.taskAttempt,
                providesWorldReady = task.providesWorldReady,
                requiresWorldReady = task.requiresWorldReady,
                taskCategory = if (task.taskCategory != "business") {
                    TaskCategory.fromWire(task.taskCategory)
                } else {
                    TaskCategory.BUSINESS
                },
            )
        }
        val recoveryPolicy = AppRecoveryPolicyConfig(
            autoRelaunchEnabled = payload.autoRelaunchEnabled,
            autoRelaunchMaxAttempts = payload.autoRelaunchMaxAttempts,
            skipStartAppWhenInWorld = payload.skipStartAppWhenInWorld,
            autoRelaunchOnUnexpectedTaskFailure = payload.autoRelaunchOnUnexpectedTaskFailure,
            autoRelaunchResetAttemptsOnRecovery = payload.autoRelaunchResetAttemptsOnRecovery,
        )

        return SharedTaskQueueExecutor.execute(
            lib = lib,
            initialTasker = currentTasker,
            tasks = queueItems,
            resilienceConfig = QueueResilienceConfig(
                continueOnFailure = payload.continueOnFailure,
                maxConsecutiveFailures = payload.maxConsecutiveFailures,
            ),
            coordinator = coordinator,
            resultChannel = resultChannel,
            hasAgents = hasAgents,
            receiptWaitMs = receiptWaitMs,
            logTag = "MaaRunner",
            recoveryPolicy = recoveryPolicy,
            recoveryGuard = recoveryGuard,
            hooks = object : SharedTaskQueueHooks {
                override fun syncStopState(coordinator: RunDispatchCoordinator) {
                    syncStopStateToCoordinator(coordinator)
                }

                override fun isAnyStopRequested(coordinator: RunDispatchCoordinator): Boolean =
                    isStopRequested() ||
                        coordinator.isUserStopRequested() ||
                        coordinator.isFailureStopRequested()

                override fun resolveDisplayGeneration(): Long =
                    effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration)

                override fun refreshTaskerBeforeTask(currentTasker: Pointer): Pointer? =
                    refreshTaskerBeforeTask?.invoke(currentTasker) ?: currentTasker

                override fun onTaskStarting(spec: DispatchTaskSpec, item: SharedTaskQueueItem, totalTasks: Int) {
                    notify { onTaskStarted(spec.taskName, spec.index, totalTasks) }
                }

                override fun onBeforeTaskPost(spec: DispatchTaskSpec, item: SharedTaskQueueItem) {
                    activeColdStartTask = spec.providesWorldReady ||
                        spec.taskName in COLD_START_TASK_NAMES ||
                        spec.entry in COLD_START_TASK_NAMES
                    // 仅对钓鱼/节拍/探索辅助等音频任务开启旁路 AudioRecord，非音频任务保持零录音唤醒
                    val needsAudio = PetitInProcAgentSession.isAudioTask(
                        taskName = spec.taskName,
                        entry = spec.entry,
                        pipelineOverrides = item.pipelineOverrides,
                    )
                    agents.forEach { it.setTaskAudioDemand(needsAudio) }
                }

                override fun onAfterTaskWait(spec: DispatchTaskSpec) {
                    activeColdStartTask = false
                    agents.forEach { it.setTaskAudioDemand(false) }
                }

                override fun onTaskSettled(spec: DispatchTaskSpec, item: SharedTaskQueueItem, outcome: TaskOutcomeWire) {
                    emitTaskOutcome(executionId, outcome)
                }

                override fun releaseTouchesSafely(coordinator: RunDispatchCoordinator) {
                    releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                }

                override fun flushAgents() {
                    flushAgents.invoke()
                }

                override fun logWarn(message: String) {
                    Ln.w(message)
                }

                override fun logInfo(message: String) {
                    Ln.i(message)
                }

                override fun resolveTargetPackage(item: SharedTaskQueueItem): String? =
                    resolveTargetPackageForItem(item, payload)

                override fun isAppStrictlyOnVirtualDisplay(packageName: String): Boolean {
                    if (payload.displayMode != DisplayMode.BACKGROUND) return false
                    return runCatching { strictOnVirtualDisplayCallback(packageName) }.getOrDefault(false)
                }

                override fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem): RecoveryRuntimeSnapshot {
                    val isBackground = payload.displayMode == DisplayMode.BACKGROUND
                    val displayId = if (isBackground) {
                        runCatching { activeBackgroundDisplayId() }.getOrDefault(DefaultDisplayConfig.DISPLAY_NONE)
                    } else {
                        PrimaryDisplayManager.DISPLAY_ID
                    }
                    val watchdogDied = isBackground &&
                        runCatching { watchdogStateProvider() == AppWatchdog.STATE_APP_DIED }.getOrDefault(false)
                    val diagnostics = InputRecoveryDiagnosticsSnapshot.parseJson(
                        runCatching { inputRecoveryDiagnosticsCallback() }.getOrDefault(""),
                    )
                    val staleVerdictBlocked = isBackground &&
                        runCatching { StaleFrameGuard.latestVerdict()?.allowBusinessInput == false }.getOrDefault(false)
                    val coldStartByGuard = isBackground &&
                        runCatching { StaleFrameGuard.isWithinColdStartAppLaunchWindow(nowElapsedMs()) }.getOrDefault(false)
                    val (failCode, failReason, userCancelledNow) = synchronized(lifecycleLock) {
                        Triple(failureStopCode, failureStopReason, userStopRequested && !failureStopRequested)
                    }
                    val staleByCode = failCode in STALE_FRAME_FAILURE_CODES
                    return RecoveryRuntimeSnapshot(
                        displayId = displayId,
                        watchdogAppDied = watchdogDied,
                        diagnostics = diagnostics,
                        inColdStartWindow = diagnostics.inColdStartWindow || coldStartByGuard,
                        staleFrameBlocked = staleVerdictBlocked || staleByCode,
                        userCancelled = userCancelledNow,
                        failureStopCode = failCode,
                        failureStopReason = failReason,
                    )
                }

                override fun nowElapsedMs(): Long = this@MaaRunner.nowElapsedMs()

                override fun relaunchTargetAppForRecovery(
                    packageName: String,
                    recreateVd: Boolean,
                    reason: String,
                ): L4RelaunchResult {
                    val raw = runCatching {
                        relaunchTargetAppCallback(packageName, recreateVd, reason)
                    }.getOrElse { err ->
                        Ln.w("MaaRunner: relaunchTargetAppForRecovery threw: ${err.message}")
                        return L4RelaunchResult(
                            ok = false,
                            errorCode = RunErrorCode.APP_LAUNCH_FAILED,
                            detail = err.message ?: err.javaClass.simpleName,
                        )
                    }
                    return L4RelaunchResult.parseJson(raw)
                }

                override fun prepareTaskerAfterL4Relaunch(
                    currentTasker: Pointer,
                    relaunchResult: L4RelaunchResult,
                ): Pointer? {
                    val cancelled = synchronized(lifecycleLock) {
                        if (userStopRequested) {
                            true
                        } else {
                            failureStopRequested = false
                            failureStopCode = null
                            failureStopReason = null
                            false
                        }
                    }
                    if (cancelled) return null
                    activeResultChannel.get()?.clearStopSignal()
                    agents.forEach { runCatching { it.resetStop() } }

                    val nextDisplayId = relaunchResult.displayId
                    val hasNativeHandles = controller != null || boundDisplayId != null || resource != null
                    if (hasNativeHandles &&
                        nextDisplayId > PrimaryDisplayManager.DISPLAY_ID &&
                        (relaunchResult.recreatedVd || boundDisplayId != nextDisplayId || controller == null)
                    ) {
                        val failure = ensureControllerAndTasker(
                            lib = lib,
                            payload = payload,
                            displayId = nextDisplayId,
                            forceRebuild = relaunchResult.recreatedVd,
                        )
                        if (failure != null) {
                            Ln.e("MaaRunner: failed to rebuild controller/tasker after L4 relaunch: ${failure.detail}")
                            return null
                        }
                        return synchronized(lifecycleLock) { tasker }
                    }
                    return currentTasker
                }
            },
        )
    }

    private fun resolveTargetPackageForItem(
        item: SharedTaskQueueItem,
        payload: RunPlanPayload,
    ): String? {
        extractPackageFromOverrides(item.pipelineOverrides)?.let { return it }
        normalizePackageCandidate(payload.piEnv[PetitAgentEnv.KEY_GAME_PACKAGE])?.let { return it }
        runCatching { AppWatchdog.targetPackage }
            .getOrNull()
            ?.let(::normalizePackageCandidate)
            ?.let { return it }
        return GameCachePathResolver.extractConfiguredPackage(payload.piEnv, payload.tasks)
    }

    private fun extractPackageFromOverrides(overrides: List<JsonObject>): String? {
        for (overrideObj in overrides) {
            for ((_, value) in overrideObj) {
                val node = value as? JsonObject ?: continue
                val direct = (node["package"] as? JsonPrimitive)?.contentOrNull
                normalizePackageCandidate(direct)?.let { return it }
                val customParam = node["custom_action_param"] as? JsonObject
                val nested = (customParam?.get("package") as? JsonPrimitive)?.contentOrNull
                normalizePackageCandidate(nested)?.let { return it }
            }
        }
        return null
    }

    private fun normalizePackageCandidate(raw: String?): String? {
        val candidate = raw?.trim()?.substringBefore('/')?.trim().orEmpty()
        return candidate.takeIf(GameCachePathResolver::isValidPackageName)
    }

    private fun emitTaskOutcome(executionId: String, outcome: TaskOutcomeWire) {
        val json = runPlanWireJson.encodeToString(outcome)
        notify { onTaskOutcomeJson(executionId, json) }
        notify { onTaskFinished(outcome.taskName, outcome.success, outcome.message, outcome.cancelled) }
    }

    private fun resolveCleanupDisplayId(payload: RunPlanPayload): Int =
        if (payload.displayMode == DisplayMode.PRIMARY) {
            PrimaryDisplayManager.DISPLAY_ID
        } else {
            BackgroundDisplay.displayId().takeIf { it > PrimaryDisplayManager.DISPLAY_ID }
                ?: boundDisplayId?.takeIf { it > PrimaryDisplayManager.DISPLAY_ID }
                ?: DefaultDisplayConfig.DISPLAY_NONE
        }

    internal fun finalizeRunCleanupAndSummary(
        payload: RunPlanPayload,
        coordinator: RunDispatchCoordinator,
        summary: RunSummaryWire?,
        currentDisplayGen: Long,
    ): RunSummaryWire {
        val cleanupError = releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
        val baseSummary = summary ?: coordinator.buildRunSummary(
            fatalOutcome = RunOutcome.FAILED,
            fatalReason = "run-summary-missing",
            currentDisplayGeneration = currentDisplayGen,
        )
        return attachFinalCleanupError(baseSummary, cleanupError)
    }

    internal fun attachFinalCleanupError(
        summary: RunSummaryWire,
        cleanupError: String?,
    ): RunSummaryWire {
        val detail = cleanupError?.trim()?.takeIf(String::isNotEmpty) ?: return summary
        if (summary.taskOutcomes.isNotEmpty()) {
            val last = summary.taskOutcomes.last()
            val existing = last.evidence["cleanupErrors"].orEmpty()
            val merged = when {
                existing.isBlank() -> detail
                existing.contains(detail) -> existing
                else -> "$existing; $detail"
            }
            val updatedLast = last.copy(
                evidence = last.evidence + ("cleanupErrors" to merged),
            )
            return summary.copy(
                taskOutcomes = summary.taskOutcomes.dropLast(1) + updatedLast,
            )
        }
        // prepare 失败或无 taskOutcomes 时作为次要诊断附入 summary.reason，不覆盖首因
        val mergedReason = when {
            summary.reason.isBlank() -> detail
            summary.reason.contains(detail) -> summary.reason
            else -> "${summary.reason}; $detail"
        }
        return summary.copy(reason = mergedReason)
    }

    private fun releaseTouchesSafely(coordinator: RunDispatchCoordinator, displayId: Int): String? {
        var recordedError: String? = null
        runCatching { onReleaseTouches(coordinator.executionId, displayId) }
            .onSuccess { released ->
                if (!released) {
                    val detail = "touchCleanup: returned false (displayId=$displayId)"
                    Ln.w("MaaRunner: touch cleanup returned false (runId=${coordinator.executionId}, displayId=$displayId)")
                    coordinator.recordCleanupError(detail)
                    recordedError = detail
                }
            }
            .onFailure { err ->
                val detail = "touchCleanup: ${err.message ?: err.javaClass.simpleName}"
                Ln.w("MaaRunner: touch cleanup failed: ${err.message}")
                coordinator.recordCleanupError(detail)
                recordedError = detail
            }
        return recordedError
    }

    private fun effectiveDisplayGeneration(payload: RunPlanPayload, strictDisplay: Boolean): Long {
        val live = currentDisplayGeneration()
        if (strictDisplay) {
            return live
        }
        return if (live > 0L) live else payload.displayGeneration
    }

    private fun resolveWritableResultDir(): File {
        val preferred = preferredResultDir
        if (runCatching { (preferred.isDirectory || preferred.mkdirs()) && preferred.canWrite() }.getOrDefault(false)) {
            return preferred
        }
        return File(DEFAULT_RESULT_DIR).also { runCatching { it.mkdirs() } }
    }

    private fun awaitTaskerStopped() {
        val lib = frameworkLibraryProvider() ?: return
        val handle = synchronized(lifecycleLock) { tasker } ?: return
        MaaNativeHelpers.awaitTaskerStopped(
            lib = lib,
            handle = handle,
            pollMillis = TASKER_STOP_POLL_MILLIS,
            onWaiting = { Ln.i("MaaRunner: tasker still stopping, waiting for the running task to exit") },
            onStopped = { elapsed -> Ln.i("MaaRunner: tasker stopped after ${elapsed}ms") },
        )
    }

    private fun applyStopStateLocked(coordinator: RunDispatchCoordinator) {
        if (failureStopRequested) {
            coordinator.markBusinessFailureStopRequested(
                errorCode = failureStopCode ?: RunErrorCode.FRAMEWORK_TASK_FAILED,
                reason = failureStopReason.orEmpty(),
                origin = StopOrigin.BUSINESS_FAILURE,
            )
        } else if (userStopRequested) {
            coordinator.markUserStopRequested()
        }
    }

    private fun syncStopStateToCoordinator(coordinator: RunDispatchCoordinator) {
        synchronized(lifecycleLock) {
            if (running) applyStopStateLocked(coordinator)
        }
    }

    private fun isFailureStopRequested(): Boolean = synchronized(lifecycleLock) {
        running && failureStopRequested
    }

    private fun isUserStopRequested(): Boolean = synchronized(lifecycleLock) {
        running && userStopRequested && !failureStopRequested
    }

    private fun isStopRequested(): Boolean = synchronized(lifecycleLock) {
        running && (userStopRequested || failureStopRequested)
    }

    private fun stopRequested(lib: MaaFrameworkLibrary): Boolean {
        val handle = synchronized(lifecycleLock) {
            if (!running || (!userStopRequested && !failureStopRequested)) return false
            tasker
        }
        if (handle != null) lib.MaaTaskerPostStop(handle)
        return true
    }

    /** 返回 null 表示就绪，否则返回失败原因 */
    private fun prepare(lib: MaaFrameworkLibrary, payload: RunPlanPayload): PrepareFailure? {
        // bridge 必须先 System.loadLibrary 进本进程，控制单元按名 dlopen 才能命中同一份
        if (!NativeBridgeLib.LOADED) {
            return PrepareFailure.of(PrepareFailureCode.BRIDGE_NOT_LOADED, "libbridge.so not loaded, cannot create the native controller")
        }

        val displayId = when (payload.displayMode) {
            DisplayMode.PRIMARY ->
                if (PrimaryDisplayManager.getCaptureSize() == null) {
                    return PrepareFailure.of(PrepareFailureCode.CAPTURE_NOT_STARTED, "primary display capture not started")
                } else {
                    PrimaryDisplayManager.DISPLAY_ID
                }

            else -> BackgroundDisplay.displayId().takeIf {
                it != DefaultDisplayConfig.DISPLAY_NONE
            } ?: return PrepareFailure.of(PrepareFailureCode.DISPLAY_NOT_STARTED, "virtual display not started")
        }

        val piRootFile = projectRoot?.let(::File)
        val effectiveResourcePaths = piRootFile
            ?.let { PetitAgentEnv.appendOverridesLayer(it, payload.resourcePaths) }
            ?: payload.resourcePaths
        val currentHotfixFingerprint = piRootFile?.let(HotfixOverlayManager::combinedOverlayFingerprint)
        com.aliothmoon.maafw.maa.MaaResourceInferenceConfig.pinOpenMpRuntimeIfNcnn { Ln.w("MaaRunner: $it") }
        if (shouldRebuildMaaResource(
                hasResource = resource != null,
                loadedResourcePaths = loadedResourcePaths,
                effectiveResourcePaths = effectiveResourcePaths,
                loadedHotfixFingerprint = loadedHotfixFingerprint,
                currentHotfixFingerprint = currentHotfixFingerprint,
            )
        ) {
            releaseResource(lib)
            val res = lib.MaaResourceCreate()
                ?: return PrepareFailure.of(PrepareFailureCode.RESOURCE_CREATE, "MaaResourceCreate failed")
            lib.MaaResourceAddSink(res, eventSink, null)
            if (!com.aliothmoon.maafw.maa.MaaResourceInferenceConfig.configure(lib, res)) {
                lib.MaaResourceDestroy(res)
                return PrepareFailure.of(PrepareFailureCode.RESOURCE_OPTION, "MaaResourceSetOption rejected NCNN")
            }
            effectiveResourcePaths.forEach { path ->
                val id = lib.MaaResourcePostBundle(res, path)
                if (id == INVALID_ID || lib.MaaResourceWait(res, id) != MaaStatus.SUCCEEDED) {
                    lib.MaaResourceDestroy(res)
                    return PrepareFailure.of(PrepareFailureCode.RESOURCE_LOAD, "resource load failed: $path")
                }
            }
            resource = res
            loadedResourcePaths = effectiveResourcePaths
            loadedHotfixFingerprint = currentHotfixFingerprint
        }

        prepareAgents(lib, payload)?.let { return it }

        return ensureControllerAndTasker(lib, payload, displayId)
    }

    /**
     * 确保 controller 与 tasker 就绪并在需要时安全替换：
     * - DisplayMode.PRIMARY 下对比 [boundResolution] 与当下主屏采集尺寸，竖转横宽高变化时立即重建，
     *   确保 screen_resolution 与帧缓冲、触摸空间一致；
     * - DisplayMode.BACKGROUND 路径仅检查连接状态与 displayId，保持零回归。
     *
     * 换 controller 时先建新的、把 agent 改登记过去，再拆旧的 controller 与 tasker：
     * agent client 断开与销毁时还要对登记过的对象 remove_sink，旧对象先拆就成了野指针；
     * 这样换屏或旋转时活着的 agent 照常复用，不必重拉 child。
     */
    internal fun attachNativeHandlesForTest(
        res: Pointer,
        ctrl: Pointer,
        tsk: Pointer,
        displayId: Int,
    ) {
        controllerLock.write {
            resource = res
            controller = ctrl
            boundDisplayId = displayId
        }
        synchronized(lifecycleLock) {
            tasker = tsk
        }
    }

    internal fun ensureControllerAndTasker(
        lib: MaaFrameworkLibrary,
        payload: RunPlanPayload,
        displayId: Int,
        forceRebuild: Boolean = false,
        primaryCaptureSizeProvider: () -> Pair<Int, Int>? = PrimaryDisplayManager::refreshIfDisplayChanged,
    ): PrepareFailure? {
        val currentPrimaryResolution = if (payload.displayMode == DisplayMode.PRIMARY) {
            primaryCaptureSizeProvider()
                ?: return PrepareFailure.of(PrepareFailureCode.CAPTURE_NOT_STARTED, "primary display capture not started")
        } else {
            null
        }

        var retired: RetiredHandles? = null
        val isConnected = controller != null && lib.MaaControllerConnected(controller).toInt() != 0
        if (shouldRebuildController(
                hasController = controller != null,
                isConnected = isConnected,
                boundDisplayId = boundDisplayId,
                targetDisplayId = displayId,
                displayMode = payload.displayMode,
                boundResolution = boundResolution,
                currentPrimaryResolution = currentPrimaryResolution,
                forceRebuild = forceRebuild,
            )
        ) {
            if (forceRebuild && controller != null) {
                Ln.i("MaaRunner: force-rebuilding controller/tasker for displayId=$displayId after virtual display recreate")
            } else if (controller != null &&
                payload.displayMode == DisplayMode.PRIMARY &&
                boundResolution != null &&
                boundResolution != currentPrimaryResolution
            ) {
                Ln.i("MaaRunner: primary display resolution changed $boundResolution -> $currentPrimaryResolution, rebuilding controller")
            }
            val config = buildControllerConfig(payload, displayId, currentPrimaryResolution)
            val ctrl = lib.MaaAndroidNativeControllerCreate(config)
                ?: return PrepareFailure.of(PrepareFailureCode.CONTROLLER_CREATE, "MaaAndroidNativeControllerCreate failed: $config")
            lib.MaaControllerAddSink(ctrl, eventSink, null)
            val ctrlId = lib.MaaControllerPostConnection(ctrl)
            if (ctrlId == INVALID_ID || lib.MaaControllerWait(
                    ctrl,
                    ctrlId
                ) != MaaStatus.SUCCEEDED
            ) {
                lib.MaaControllerDestroy(ctrl)
                return PrepareFailure.of(PrepareFailureCode.CONTROLLER_CONNECT, "controller connection failed")
            }
            // Tasker 手里是旧 controller 的裸指针，跟着一起退；写锁下切换句柄避免并发 saveCachedImage 读到已销毁对象
            retired = controllerLock.write {
                val oldController = controller
                controller = ctrl
                boundDisplayId = displayId
                boundResolution = if (payload.displayMode == DisplayMode.PRIMARY) currentPrimaryResolution else null
                RetiredHandles(oldController, takeTasker())
            }
        }

        try {
            val needsTasker = synchronized(lifecycleLock) { tasker == null }
            if (needsTasker) {
                val tsk = lib.MaaTaskerCreate()
                    ?: return PrepareFailure.of(PrepareFailureCode.TASKER_CREATE, "MaaTaskerCreate failed")
                lib.MaaTaskerAddSink(tsk, eventSink, null)
                // tasker sink 只收 Tasker.Task.*；Node.* 连同 focus 模板都走 context sink
                lib.MaaTaskerAddContextSink(tsk, eventSink, null)
                if (lib.MaaTaskerBindResource(tsk, resource).toInt() == 0 ||
                    lib.MaaTaskerBindController(tsk, controller).toInt() == 0 ||
                    lib.MaaTaskerInited(tsk).toInt() == 0
                ) {
                    lib.MaaTaskerDestroy(tsk)
                    return PrepareFailure.of(PrepareFailureCode.TASKER_BIND, "tasker binding failed")
                }
                synchronized(lifecycleLock) { tasker = tsk }
            }
            return registerAgentSinks()?.let { PrepareFailure.of(PrepareFailureCode.AGENT_SINKS, it) }
        } finally {
            // 没能改登记过去的（建 tasker 或登记失败），由 destroyTasker / destroyController 先收掉 agent
            retired?.let {
                it.tasker?.let { handle -> destroyTasker(lib, handle) }
                it.controller?.let { handle ->
                    controllerLock.write { destroyController(lib, handle) }
                }
            }
        }
    }

    /** PRIMARY 模式任务派发前复查主屏分辨率：竖屏拉起游戏转横屏后立即重建，防止下个任务沿用错位坐标空间 */
    private fun refreshPrimaryTaskerIfResolutionChanged(
        lib: MaaFrameworkLibrary,
        payload: RunPlanPayload,
        activeTasker: Pointer,
    ): Pointer? {
        val currentPrimaryResolution = PrimaryDisplayManager.refreshIfDisplayChanged()
        val isConnected = controller != null && lib.MaaControllerConnected(controller).toInt() != 0
        if (!shouldRebuildController(
                hasController = controller != null,
                isConnected = isConnected,
                boundDisplayId = boundDisplayId,
                targetDisplayId = PrimaryDisplayManager.DISPLAY_ID,
                displayMode = DisplayMode.PRIMARY,
                boundResolution = boundResolution,
                currentPrimaryResolution = currentPrimaryResolution,
            )
        ) {
            return activeTasker
        }
        val failure = ensureControllerAndTasker(lib, payload, PrimaryDisplayManager.DISPLAY_ID)
        if (failure != null) {
            Ln.e("MaaRunner: failed to rebuild PRIMARY controller after rotation: ${failure.detail}")
            return null
        }
        return synchronized(lifecycleLock) { tasker }
    }

    /**
     * 每个 agent 都登记当前这套 resource / controller / tasker，agent 侧 `AgentServerAdd*Sink` 的监听器
     * （比如 MaaEnd go-service 在任务开始前查分辨率）才收得到事件；对齐 MXU 在 connect 之后的 register_sinks
     *
     * client 只记裸指针，再次登记、Disconnect、Destroy 都会对上一次登记的对象 remove_sink，
     * 所以登记过的对象必须活得比登记久：换对象时先改登记到新的上再拆旧的，
     * 拆的时候还没改过去的，由 [releaseAgentsRegisteredOn] 连 agent 一起收掉
     */
    private fun registerAgentSinks(): String? {
        val remoteAgents = agents.filter { it.client != null }
        if (remoteAgents.isEmpty()) return null
        val agentLib = MaaAgentClientLoader.library
            ?: return "libMaaAgentClient.so not loaded, cannot register agent sinks"
        val res = resource
        val ctrl = controller
        val tsk = synchronized(lifecycleLock) { tasker }
        if (res == null || ctrl == null || tsk == null) {
            return "resource / controller / tasker not ready when registering agent sinks"
        }
        val targets = SinkTargets(res, ctrl, tsk)
        agents.forEachIndexed { index, agent ->
            val client = agent.client ?: return@forEachIndexed
            if (agent.sinks == targets) return@forEachIndexed
            val registered = agentLib.MaaAgentClientRegisterResourceSink(client, res).toInt() != 0 &&
                agentLib.MaaAgentClientRegisterControllerSink(client, ctrl).toInt() != 0 &&
                agentLib.MaaAgentClientRegisterTaskerSink(client, tsk).toInt() != 0
            if (!registered) {
                // 可能只登记了一半，agent.sinks 已经对不上，整批收掉下一轮重拉
                releaseAgents()
                return "agent[$index] sink registration failed"
            }
            agent.sinks = targets
            Ln.i("MaaRunner: agent[$index] sinks registered, resource=$res controller=$ctrl tasker=$tsk")
        }
        return null
    }

    /**
     * PI 声明的 agent：建 client → 绑 resource → 读回 identifier → 拉起 child → connect
     * 返回 null 表示就绪（含「本次无 agent」），否则返回失败原因
     *
     * client 绑在 resource 上，所以整批与 resource 同生命周期；child 死了也要连 client 一起重来，
     * 光重起 child 连不回已经 bind 在旧 socket 上的 client
     */
    internal fun configureForAgentReuseTest(res: Pointer, resultDir: File, projectRootPath: String) {
        resource = res
        preferredResultDir = resultDir
        projectRoot = projectRootPath
    }

    internal fun prepareAgents(lib: MaaFrameworkLibrary, payload: RunPlanPayload): PrepareFailure? {
        if (payload.agents.isEmpty()) {
            if (agents.isNotEmpty()) releaseTasker(lib)
            releaseAgents()
            return null
        }
        val resolvedInProc = inProcLibraryProvider()
        val inProcLib = resolvedInProc?.lib
        val requestedInProcTag = resolvedInProc?.sourceTag
        val agentLib = MaaAgentClientLoader.library
        val allCanUseInProc = inProcLib != null && payload.agents.all {
            PetitInProcAgentSession.isPetitAgentExecutable(it.childExec, it.childArgs)
        }
        if (agentLib == null && !allCanUseInProc) {
            return agentLaunchFailed("libMaaAgentClient.so not loaded, cannot launch agents")
        }

        val resultDir = resolveWritableResultDir()
        val activeSnapshot = agents
        val reusable = canReuseLoadedAgents(
            loadedAgents = loadedAgents,
            requestedAgents = payload.agents,
            loadedResultDir = loadedResultDir,
            requestedResultDir = resultDir,
            loadedPiEnv = loadedPiEnv,
            requestedPiEnv = payload.piEnv,
            activeCount = activeSnapshot.size,
            allAlive = {
                activeSnapshot.all { it.isAlive(agentLib) }
            },
            loadedInProcTag = loadedInProcTag,
            requestedInProcTag = requestedInProcTag,
        )
        if (reusable) {
            val volatileRunEnv = extractVolatileRunPiEnv(payload.piEnv)
            activeSnapshot.forEach {
                it.resetStop()
                it.updateRunEnv(volatileRunEnv)
            }
            loadedPiEnv = payload.piEnv.toMap()
            notifyAgentsConnected()
            return null
        }
        if (activeSnapshot.isNotEmpty() &&
            (loadedPiEnv == null || filterCompatibilityPiEnv(loadedPiEnv!!) != filterCompatibilityPiEnv(payload.piEnv))
        ) {
            Ln.i("MaaRunner: agent piEnv changed, restarting live agents to apply updated display/insets env")
        }

        // agent 注册的 custom 节点挂在 resource 上，绑定关系要重来；上一轮的任务可能还在调 agent，先等它退
        releaseTasker(lib)
        releaseAgents()

        val res = resource ?: return agentLaunchFailed("MaaResource not ready for agent registration")
        val workingDir = projectRoot ?: return agentLaunchFailed("PI root not ready, agent has no working directory")
        val agentPiEnv = buildMap {
            putAll(payload.piEnv)
            put(AgentResultChannel.ENV_RESULT_DIR, resultDir.absolutePath)
            // Shizuku/Root 特权进程侧动态解析 (packageName, userId, storageRoot) 三元组，
            // 避免 C++ 侧依赖硬编码 user 0 或静态路径；显式外部覆写优先级高于动态探测。
            val resolvedCache = runCatching {
                GameCachePathResolver.resolve(
                    watchdogPackage = com.aliothmoon.maafw.remote.internal.AppWatchdog.targetPackage,
                    configuredPackage = GameCachePathResolver.extractConfiguredPackage(payload.piEnv, payload.tasks),
                )
            }.onFailure {
                Ln.w("MaaRunner: GameCachePathResolver degraded safely: ${it.message}")
            }.getOrNull()
            if (resolvedCache != null) {
                if (resolvedCache.cacheRoots.isNotEmpty() && get(PetitAgentEnv.KEY_BPP_CACHE_ROOT).isNullOrBlank()) {
                    put(
                        PetitAgentEnv.KEY_BPP_CACHE_ROOT,
                        resolvedCache.cacheRoots.joinToString(GameCachePathResolver.CACHE_ROOT_SEPARATOR),
                    )
                }
                if (!resolvedCache.packageName.isNullOrBlank() && get(PetitAgentEnv.KEY_GAME_PACKAGE).isNullOrBlank()) {
                    put(PetitAgentEnv.KEY_GAME_PACKAGE, resolvedCache.packageName)
                }
                if (resolvedCache.userId >= 0 && get(PetitAgentEnv.KEY_GAME_USER_ID).isNullOrBlank()) {
                    put(PetitAgentEnv.KEY_GAME_USER_ID, resolvedCache.userId.toString())
                }
                Ln.i(
                    "MaaRunner: resolved game cache env pkg=${resolvedCache.packageName ?: "none"} " +
                        "userId=${resolvedCache.userId} roots=${resolvedCache.cacheRoots.size}",
                )
                if (resolvedCache.cacheRoots.isNotEmpty()) {
                    GameCachePathResolver.syncLatestUblkSnapshot(resolvedCache.cacheRoots, workingDir)
                }
            }
        }
        val started = mutableListOf<ActiveAgent>()
        payload.agents.forEachIndexed { index, agent ->
            if (inProcLib != null &&
                PetitInProcAgentSession.isPetitAgentExecutable(agent.childExec, agent.childArgs)
            ) {
                val outputRelay = InProcOutputRelay(
                    onImmediateLine = { line, fromStderr ->
                        if (!fromStderr) {
                            activeResultChannel.get()?.onDirectAgentOutput(line)
                        }
                    },
                    onBatchedOutput = { batch, fromStderr ->
                        notify { onAgentOutput(batch, fromStderr) }
                    },
                )
                val inProc = PetitInProcAgentSession.register(
                    lib = inProcLib,
                    resource = res,
                    workingDir = workingDir,
                    piEnv = agentPiEnv,
                    onOutputLine = outputRelay::accept,
                    targetPackage = com.aliothmoon.maafw.remote.internal.AppWatchdog.targetPackage,
                    executableLabel = resolvedInProc.executableLabel,
                )
                if (inProc != null) {
                    Ln.i("MaaRunner: agent[$index] registered in-process (zero TCP loopback, exec=${inProc.executable})")
                    notify { onAgentConnected(index, payload.agents.size, inProc.executable) }
                    started += ActiveAgent(inProc = inProc, inProcOutput = outputRelay)
                    return@forEachIndexed
                }
                outputRelay.close()
                Ln.w("MaaRunner: agent[$index] in-process register failed, falling back to MaaAgentClient TCP")
            }

            val rpcLib = agentLib
                ?: return failAgents(started, index, "libMaaAgentClient.so not loaded for fallback")
            val client = rpcLib.MaaAgentClientCreateTcp(AUTO_PORT)
                ?: return failAgents(started, index, "MaaAgentClientCreateTcp failed")
            if (rpcLib.MaaAgentClientBindResource(client, res).toInt() == 0) {
                rpcLib.MaaAgentClientDestroy(client)
                return failAgents(started, index, "agent resource binding failed")
            }
            val identifier = readIdentifier(lib, rpcLib, client)
                ?: run {
                    rpcLib.MaaAgentClientDestroy(client)
                    return failAgents(started, index, "reading agent identifier failed")
                }
            val session = try {
                agentHost.launch(
                    AgentLaunchRequest(
                        index = index,
                        agent = agent,
                        identifier = identifier,
                        apkPath = payload.apkPath,
                        nativeLibraryDir = payload.nativeLibraryDir,
                        workingDir = workingDir,
                        piEnv = agentPiEnv,
                    ),
                )
            } catch (e: AgentLaunchException) {
                rpcLib.MaaAgentClientDestroy(client)
                return failAgents(started, index, e.message.orEmpty())
            }

            when (awaitAgentConnect(rpcLib, client, session, AGENT_CONNECT_TIMEOUT_MILLIS, ::isStopRequested)) {
                AgentConnectOutcome.CONNECTED -> Unit
                AgentConnectOutcome.EXITED_EARLY -> {
                    session.close()
                    rpcLib.MaaAgentClientDestroy(client)
                    return failAgents(started, index, "agent exited before connecting: ${agent.childExec}")
                }
                AgentConnectOutcome.CANCELLED -> {
                    session.close()
                    rpcLib.MaaAgentClientDestroy(client)
                    return failAgents(started, index, "agent connect cancelled: ${agent.childExec}")
                }
                AgentConnectOutcome.TIMED_OUT -> {
                    session.close()
                    rpcLib.MaaAgentClientDestroy(client)
                    return failAgents(started, index, "agent connection timed out: ${agent.childExec}")
                }
            }
            // 上面的超时只给连接用。留着它会卡住每次 custom 调用：识别算过 30s 就被判超时，
            // 而 agent 算完仍会回包，这个迟到的回包会被下一次同类请求当成自己的（框架不核对 req_id），
            // 之后请求与回包整体错位，agent 拿着已销毁的 context 反调时特权进程直接崩
            rpcLib.MaaAgentClientSetTimeout(client, AGENT_REQUEST_TIMEOUT_MILLIS)
            Ln.i("MaaRunner: agent[$index] connected, identifier=$identifier")
            notify { onAgentConnected(index, payload.agents.size, session.executable) }
            started += ActiveAgent(client = client, session = session)
        }

        val shouldStopImmediately = synchronized(lifecycleLock) {
            agents = started.toList()
            running && (userStopRequested || failureStopRequested)
        }
        // 兜底连上后、登记进 agents 前 child 已退出的竞态（放 lifecycleLock 外避免锁环）
        started.forEach { it.failPendingCalls(MaaAgentClientLoader.library) }
        if (shouldStopImmediately) {
            started.forEach { it.requestStop() }
        }
        loadedAgents = payload.agents
        loadedResultDir = resultDir
        loadedPiEnv = payload.piEnv.toMap()
        loadedInProcTag = if (started.isNotEmpty() && started.all { it.inProc != null }) requestedInProcTag else null
        return null
    }

    /** 复用还活着的 child 时也回投：新一轮会话日志不能因为没重新 connect 就缺这行 */
    private fun notifyAgentsConnected() {
        val alive = agents
        alive.forEachIndexed { index, active ->
            Ln.i("MaaRunner: agent[$index] reused, exec=${active.executable}")
            notify { onAgentConnected(index, alive.size, active.executable) }
        }
    }

    /** identifier 走 MaaStringBuffer 出参；委托 [MaaNativeHelpers.readIdentifier] 安全销毁 buffer */
    private fun readIdentifier(
        lib: MaaFrameworkLibrary,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
    ): String? = MaaNativeHelpers.readIdentifier(lib, agentLib, client)

    private fun failAgents(started: List<ActiveAgent>, index: Int, detail: String): PrepareFailure {
        started.forEach { releaseAgent(it) }
        return agentLaunchFailed("agent[$index]: $detail", index)
    }

    private fun agentLaunchFailed(detail: String, index: Int? = null) =
        PrepareFailure(detail, RunOutcome.AGENT_LAUNCH_FAILED, index?.toString().orEmpty())

    private fun releaseAgents() {
        // 先在 lifecycleLock 下原子摘除 agents 引用再在锁外释放，既防止 Binder stop 线程拿到待拆句柄，又避免与 handleLock 形成锁环。
        val toRelease = synchronized(lifecycleLock) {
            val current = agents
            agents = emptyList()
            current
        }
        toRelease.forEach { releaseAgent(it) }
        loadedAgents = emptyList()
        loadedResultDir = null
        loadedPiEnv = null
        loadedInProcTag = null
    }

    private fun releaseAgent(agent: ActiveAgent) {
        if (agent.inProc != null) {
            runCatching { agent.inProc.close() }
            runCatching { agent.inProcOutput?.close() }
            return
        }
        val agentLib = MaaAgentClientLoader.library
        val session = agent.session
        val client = agent.client
        session?.expectExit()
        // Disconnect 要等 child 回 ShutDown。child 已经没了就不发：ZMQ 未必察觉对端断开，会按请求超时等满，
        // 这期间下一轮起不来、destroy 也退不掉。还活着却不回的，超时后交给 close 去杀
        if (session?.isAlive() == true && client != null) {
            runCatching {
                agentLib?.MaaAgentClientSetTimeout(client, AGENT_SHUTDOWN_TIMEOUT_MILLIS)
                agentLib?.MaaAgentClientDisconnect(client)
            }
        }
        runCatching { session?.close() }
        agent.destroy(agentLib)
    }

    /**
     * screen_resolution 必须与帧缓冲、触摸坐标空间三者一致，不一致时 screencap 立即失败
     * library_path 用裸名：bridge 已在本进程加载，控制单元 dlopen 同名即命中同一份
     *
     * 虚拟屏模式下 force_stop 必须为 true：目标应用若已在主屏上跑着，startActivity 会复用它在主屏的
     * 既有 task，虚拟屏上拿不到画面。先杀掉再拉起，进程才会落到虚拟屏上
     * 主屏模式反过来——目标就在主屏，杀掉只会把用户已经摆好的现场清空
     */
    private fun buildControllerConfig(
        payload: RunPlanPayload,
        displayId: Int,
        resolvedPrimarySize: Pair<Int, Int>? = null,
    ): String {
        val (width, height) = when (payload.displayMode) {
            // 主屏尺寸跟着旋转变，app 侧发 payload 时算的值可能已经过期，只认采集器当下这一份
            DisplayMode.PRIMARY -> resolvedPrimarySize
                ?: PrimaryDisplayManager.getCaptureSize()
                ?: (DefaultDisplayConfig.WIDTH to DefaultDisplayConfig.HEIGHT)

            else -> {
                val vd = BackgroundDisplay.config()
                resolveBackgroundControllerResolution(
                    payloadWidth = payload.screenWidth,
                    payloadHeight = payload.screenHeight,
                    configuredWidth = vd.width,
                    configuredHeight = vd.height,
                    confirmation = BackgroundDisplay.lastConfirmation(),
                )
            }
        }
        return buildJsonObject {
            put("library_path", BRIDGE_LIBRARY_NAME)
            put("screen_resolution", buildJsonObject {
                put("width", width)
                put("height", height)
            })
            put("display_id", displayId)
            put("force_stop", payload.displayMode != DisplayMode.PRIMARY)
        }.toString()
    }

    private fun scheduleIdleAgentRelease(runGen: Long) {
        idleReaper.onRunFinished(runGen) { expiredGen ->
            if (shuttingDown.get() || isRunning() || !idleReaper.isCurrentGeneration(expiredGen)) return@onRunFinished
            runCatching {
                worker.execute {
                    if (shuttingDown.get() || isRunning() || !idleReaper.isCurrentGeneration(expiredGen)) return@execute
                    executeMemoryRelease(action = RemoteTrimAction.RELEASE_AGENTS, reason = "idle_ttl")
                }
            }.onFailure { err ->
                if (!shuttingDown.get()) Ln.w("MaaRunner: idle agent release dispatch failed: ${err.message}")
            }
        }
    }

    private fun executeMemoryRelease(action: RemoteTrimAction, reason: String) {
        val hadTasker = synchronized(lifecycleLock) { tasker != null }
        val hadAgents = agents.isNotEmpty()
        val hadController = controller != null
        val hadResource = resource != null
        val shouldRelease = when (action) {
            RemoteTrimAction.NONE -> false
            RemoteTrimAction.RELEASE_AGENTS -> hadTasker || hadAgents
            RemoteTrimAction.RELEASE_ALL -> hadTasker || hadAgents || hadController || hadResource
        }
        if (!shouldRelease) return

        Ln.i(
            "MaaRunner: releasing native memory ($reason, action=$action, " +
                "tasker=$hadTasker, agents=${agents.size}, controller=$hadController, resource=$hadResource)",
        )
        val lib = frameworkLibraryProvider()
        if (lib != null) {
            runCatching { releaseTasker(lib) }
                .onFailure { Ln.w("MaaRunner: $reason releaseTasker failed: ${it.message}") }
        }
        runCatching { releaseAgents() }
            .onFailure { Ln.w("MaaRunner: $reason releaseAgents failed: ${it.message}") }
        if (action == RemoteTrimAction.RELEASE_ALL && lib != null) {
            runCatching { releaseController(lib) }
                .onFailure { Ln.w("MaaRunner: $reason releaseController failed: ${it.message}") }
            runCatching { releaseResource(lib) }
                .onFailure { Ln.w("MaaRunner: $reason releaseResource failed: ${it.message}") }
        }
    }

    private fun releaseNative() {
        val lib = frameworkLibraryProvider()
        if (lib == null) {
            releaseAgents()
            return
        }
        releaseTasker(lib)
        releaseController(lib)
        releaseResource(lib)
    }


    private fun takeTasker(): Pointer? = synchronized(lifecycleLock) {
        val current = tasker
        tasker = null
        current
    }

    private fun releaseTasker(lib: MaaFrameworkLibrary) {
        takeTasker()?.let { destroyTasker(lib, it) }
    }

    /**
     * 销毁前必须等任务线程真的退出：框架析构 Tasker 时先拆缓存再 join 线程，还在跑的任务会踩到已析构的锁
     * 不能靠 MaaTaskerWait：PostStop 一发，在跑的任务就被标成已结束，Wait 立刻返回
     *
     * 登记在它上面的 agent 排在等完之后、销毁之前收：退出前的任务可能还在调 agent
     */
    private fun destroyTasker(lib: MaaFrameworkLibrary, handle: Pointer) {
        lib.MaaTaskerPostStop(handle)
        while (lib.MaaTaskerRunning(handle).toInt() != 0) Thread.sleep(TASKER_STOP_POLL_MILLIS)
        releaseAgentsRegisteredOn { it.tasker == handle }
        lib.MaaTaskerDestroy(handle)
    }

    /** Tasker 手里是 controller 的裸指针，停止时还要用，必须先于它拆；写锁保护下先置空再销毁防并发 saveCachedImage UAF */
    private fun releaseController(lib: MaaFrameworkLibrary) {
        releaseTasker(lib)
        controllerLock.write {
            val current = controller
            controller = null
            boundDisplayId = null
            boundResolution = null
            current?.let { destroyController(lib, it) }
        }
    }

    internal fun releaseControllerForTest(lib: MaaFrameworkLibrary) = releaseController(lib)

    private fun destroyController(lib: MaaFrameworkLibrary, handle: Pointer) {
        releaseAgentsRegisteredOn { it.controller == handle }
        lib.MaaControllerDestroy(handle)
    }

    /** 拆对象前还有 agent 登记在它上面，又没法改登记到别处时，只能连 agent 整批收掉，下一轮重拉 */
    private fun releaseAgentsRegisteredOn(match: (SinkTargets) -> Boolean) {
        if (agents.none { agent -> agent.sinks?.let(match) == true }) return
        Ln.i("MaaRunner: releasing agents registered on a handle about to be destroyed")
        releaseAgents()
    }

    /**
     * agent client 绑在 resource 上，销毁 resource 前必须先把 client 与 child 收掉；
     * Tasker 同样握着 resource 的裸指针，排在最前
     */
    private fun releaseResource(lib: MaaFrameworkLibrary) {
        releaseTasker(lib)
        releaseAgents()
        resource?.let(lib::MaaResourceDestroy)
        resource = null
        loadedResourcePaths = emptyList()
        loadedHotfixFingerprint = null
    }

    private inline fun notify(block: IMaaRunnerCallback.() -> Unit) {
        val callback = callbackRef.get() ?: return
        runCatching { callback.block() }
            .onFailure { Ln.w("MaaRunner: callback failed: ${it.message}") }
    }

    private fun statusText(status: Int): String = when (status) {
        MaaStatus.SUCCEEDED -> "succeeded"
        MaaStatus.FAILED -> "failed"
        MaaStatus.CANCELLED -> "cancelled"
        MaaStatus.RUNNING -> "running"
        MaaStatus.PENDING -> "pending"
        else -> "invalid($status)"
    }

    private companion object {
        /** MaaInvalidId */
        const val INVALID_ID = 0L
        const val BRIDGE_LIBRARY_NAME = "libbridge.so"

        /** 解释器这类 child 冷启动要几秒，超时给宽一点；连不上会整批任务失败，宁可多等 */
        const val AGENT_CONNECT_TIMEOUT_MILLIS = 30_000L

        /**
         * 单次 custom 调用里 agent 一声不吭的上限。框架默认不限时，但 agent 中途被杀时 poll 会永远等下去，
         * 停止任务也打断不了；10 分钟远超任何正常识别，寻路这类长动作一路都有控制器往返，不会被它截断
         */
        const val AGENT_REQUEST_TIMEOUT_MILLIS = 10 * 60_000L

        /** agent 子进程意外退出后立即将挂起的 RPC 超时缩为 1ms，避免 stop 挂死 10 分钟 */
        const val AGENT_GONE_TIMEOUT_MILLIS = 1L

        /** 断开握手的上限；Tasker 已先拆掉，child 只是在等请求，正常立刻就回 */
        const val AGENT_SHUTDOWN_TIMEOUT_MILLIS = 5_000L

        const val TASKER_STOP_POLL_MILLIS = 20L

        /** destroy 等在跑的那一轮停下并拆完 native 的上限；正常停止只要几秒，超了多半是 agent 卡死 */
        const val DESTROY_TIMEOUT_MILLIS = 15_000L

        /**
         * 让系统分配回环端口；identifier 随即变成实际端口，原样传给 child
         *
         * 代价是同机任何带 INTERNET 权限的应用都能连上这个端口冒充 agent；
         * 但 unix socket 那条在 shell 域下建不出 sock_file，没有别的选择
         */
        const val AUTO_PORT: Short = 0
        const val DEFAULT_RESULT_DIR = "/data/local/tmp/petit-run-results"
        const val MAX_CACHED_SUMMARIES = 8
        private val COLD_START_TASK_NAMES = setOf("PetitStartApp", "PetitStartGame")
        private val STALE_FRAME_FAILURE_CODES = setOf(
            DisplayErrorCodes.CAPTURE_STALE,
            DisplayErrorCodes.FRAME_WHITE_PERSISTENT,
            DisplayErrorCodes.DISPLAY_TARGET_MISMATCH,
            DisplayErrorCodes.DISPLAY_GENERATION_STALE,
        )

        private fun defaultMonotonicElapsedMs(): Long =
            runCatching { SystemClock.elapsedRealtime() }
                .getOrDefault(0L)
                .takeIf { it > 0L }
                ?: System.currentTimeMillis()

        private fun defaultIsAppStrictlyOnVirtualDisplay(packageName: String): Boolean = runCatching {
            val vdId = BackgroundDisplay.displayId()
            if (vdId <= PrimaryDisplayManager.DISPLAY_ID) return false
            val target = packageName.trim().substringBefore('/').trim()
            if (target.isEmpty()) return false
            val occupied = ActivityUtils.probeDisplay(vdId) as? ActivityUtils.DisplayOccupancy.Occupied
            occupied?.topPackage == target
        }.getOrDefault(false)

        private fun defaultRelaunchTargetAppForRecovery(
            @Suppress("UNUSED_PARAMETER") packageName: String,
            @Suppress("UNUSED_PARAMETER") recreateVd: Boolean,
            @Suppress("UNUSED_PARAMETER") reason: String,
        ): String =
            """{"ok":false,"recreatedVd":false,"displayId":-1,"prevDisplayGeneration":0,"newDisplayGeneration":0,"firstFrameMs":-1,"errorCode":"APP_LAUNCH_FAILED","detail":"recovery_bridge_not_bound"}"""
    }
}

internal typealias AgentConnectOutcome = com.aliothmoon.maafw.runner.AgentConnectOutcome

/**
 * 判定是否需要销毁并重建 `MaaAndroidNativeController`：
 * - 无 controller、连接断开、或绑定的 displayId 变化时必须重建；
 * - 仅在 [DisplayMode.PRIMARY] 下额外核对 [boundResolution] 与当前主屏采集尺寸，
 *   发生竖屏→横屏宽高反转时触发重建；[DisplayMode.BACKGROUND] 路径保持零回归。
 */
internal fun shouldRebuildController(
    hasController: Boolean,
    isConnected: Boolean,
    boundDisplayId: Int?,
    targetDisplayId: Int,
    displayMode: Int,
    boundResolution: Pair<Int, Int>?,
    currentPrimaryResolution: Pair<Int, Int>?,
    forceRebuild: Boolean = false,
): Boolean {
    if (forceRebuild || !hasController || !isConnected || boundDisplayId != targetDisplayId) return true
    if (displayMode == DisplayMode.PRIMARY && currentPrimaryResolution != null) {
        return boundResolution != currentPrimaryResolution
    }
    return false
}

/** 每轮运行必变的链路追踪环境变量键：热复用判兼容时剥离，命中复用后轻量刷入进程内托管环境。 */
internal val VOLATILE_RUN_PI_ENV_KEYS: Set<String> = setOf(
    PetitAgentEnv.KEY_RUN_ID,
    PetitAgentEnv.KEY_TRACE_ID,
    PetitAgentEnv.KEY_SPAN_ID,
)

/** 过滤每轮必变追踪键，仅保留影响进程/模型初始化的配置型环境变量用于热复用判等。 */
internal fun filterCompatibilityPiEnv(piEnv: Map<String, String>): Map<String, String> =
    piEnv.filterKeys { it !in VOLATILE_RUN_PI_ENV_KEYS }

/** 提取本轮需轻量刷入存活进程内 Agent 的追踪环境变量子集。 */
internal fun extractVolatileRunPiEnv(piEnv: Map<String, String>): Map<String, String> =
    piEnv.filterKeys { it in VOLATILE_RUN_PI_ENV_KEYS }

/**
 * 校验当前存活的 agent 批次能否安全复用于本轮 [RunPlanPayload]。
 * 除声明清单、结果目录与进程存活外，剥离每轮必变的追踪键（`PETIT_RUN_ID`/`PETIT_TRACE_ID`/`PETIT_SPAN_ID`）后
 * 逐键核对剩余配置型 `piEnv`（含 `PETIT_DISPLAY_MODE`、`PETIT_SAFE_INSETS`、`PETIT_LOG_LEVEL`、推理参数等），
 * 确保 90s 热窗内连续启停走热复用，而配置/模式变更仍严格触发重建。
 */
internal fun canReuseLoadedAgents(
    loadedAgents: List<AgentPayload>,
    requestedAgents: List<AgentPayload>,
    loadedResultDir: File?,
    requestedResultDir: File,
    loadedPiEnv: Map<String, String>?,
    requestedPiEnv: Map<String, String>,
    activeCount: Int,
    allAlive: () -> Boolean,
    loadedInProcTag: String? = null,
    requestedInProcTag: String? = null,
): Boolean =
    loadedAgents == requestedAgents &&
        loadedResultDir == requestedResultDir &&
        loadedPiEnv != null &&
        filterCompatibilityPiEnv(loadedPiEnv) == filterCompatibilityPiEnv(requestedPiEnv) &&
        loadedInProcTag == requestedInProcTag &&
        activeCount == requestedAgents.size &&
        allAlive()

/**
 * 判定当前 [MaaRunner] 缓存的 `MaaResource` 是否必须销毁重建：
 * 除资源句柄未就绪或路径列表变化外，当 `pi/hotfix` 的内容指纹（`archiveSha256`）从 v1 变更到 v2 或被回滚为 null 时，
 * 即使 `effectiveResourcePaths` 字符串列表完全相同，也必须强制释放并重新加载 `MaaResource`。
 */
internal fun shouldRebuildMaaResource(
    hasResource: Boolean,
    loadedResourcePaths: List<String>,
    effectiveResourcePaths: List<String>,
    loadedHotfixFingerprint: String?,
    currentHotfixFingerprint: String?,
): Boolean = !hasResource ||
    loadedResourcePaths != effectiveResourcePaths ||
    loadedHotfixFingerprint != currentHotfixFingerprint

/** 透传至 [MaaNativeHelpers.awaitAgentConnect]，保持特权端既有包级调用面与回归单测零变动。 */
internal fun awaitAgentConnect(
    agentLib: MaaAgentClientLibrary,
    client: Pointer,
    session: AgentSession,
    timeoutMillis: Long,
    stopRequested: () -> Boolean,
    pollMillis: Long = MaaNativeHelpers.DEFAULT_AGENT_CONNECT_POLL_MILLIS,
): AgentConnectOutcome = MaaNativeHelpers.awaitAgentConnect(
    agentLib = agentLib,
    client = client,
    session = session,
    timeoutMillis = timeoutMillis,
    stopRequested = stopRequested,
    pollMillis = pollMillis,
)

/**
 * 解析后台虚拟屏控制器分辨率：优先使用 [VirtualDisplayManager.ensureConfiguredDisplay] 实测确认尺寸，
 * 避免竖屏云手机容器强制翻转宽高时控制器仍按过期请求尺寸向越界坐标发点击。
 */
internal fun resolveBackgroundControllerResolution(
    payloadWidth: Int,
    payloadHeight: Int,
    configuredWidth: Int,
    configuredHeight: Int,
    confirmation: VirtualDisplayManager.DisplayConfirmationResult?,
    logWarn: (String) -> Unit = Ln::w,
): Pair<Int, Int> {
    val fallbackW = payloadWidth.takeIf { it > 0 } ?: configuredWidth
    val fallbackH = payloadHeight.takeIf { it > 0 } ?: configuredHeight
    if (confirmation != null && confirmation.ok && confirmation.actualWidth > 0 && confirmation.actualHeight > 0) {
        val actual = confirmation.actualWidth to confirmation.actualHeight
        if (actual.first != fallbackW || actual.second != fallbackH) {
            logWarn(
                "MaaRunner: background VD confirmed actual=${actual.first}x${actual.second} " +
                    "(rot=${confirmation.rotation}, mismatch=${confirmation.geometryMismatchReason}) " +
                    "differs from requested=${fallbackW}x${fallbackH}; using confirmed actual size",
            )
        }
        return actual
    }
    return fallbackW to fallbackH
}
