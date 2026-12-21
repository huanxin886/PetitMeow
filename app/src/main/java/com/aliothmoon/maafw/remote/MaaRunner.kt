package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaAgentClientLibrary
import com.aliothmoon.maafw.maa.MaaAgentClientLoader
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaFrameworkLoader
import com.aliothmoon.maafw.maa.MaaGlobalOption
import com.aliothmoon.maafw.maa.MaaLoggingLevel
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.maa.PetitInProcAgentLoader
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.DispatchDecision
import com.aliothmoon.maafw.runner.DispatchTaskSpec
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.PetitTaskDependencyRegistry
import com.aliothmoon.maafw.runner.PrepareFailureCode
import com.aliothmoon.maafw.runner.QueueResilienceAction
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.QueueResilienceTracker
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunOutcome
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RunSummaryWire
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskCategory
import com.aliothmoon.maafw.runner.TaskOutcomeWire
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.aliothmoon.maafw.third.Ln
import com.sun.jna.Memory
import com.sun.jna.Pointer
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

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
) {

    // agent child 由这条线程 fork，PDEATHSIG 认线程：线程被换掉时 child 一并收走，下一轮判不可复用重拉
    private val worker = Executors.newSingleThreadExecutor { r ->
        Thread(r, "maa-runner").apply { isDaemon = true }
    }

    /** Binder stop can arrive while the worker is still preparing native handles. */
    private val lifecycleLock = Any()
    private var running = false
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

    // native handle
    private var resource: Pointer? = null
    private var controller: Pointer? = null
    private var tasker: Pointer? = null

    /** 已构建的 resource 对应的路径；变了就重建 */
    private var loadedResourcePaths: List<String> = emptyList()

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
     * 另外每个 client 还登记着当前的 resource / controller / tasker（见 [registerAgentSinks]）
     */
    private var agents: List<ActiveAgent> = emptyList()
    private var loadedAgents: List<AgentPayload> = emptyList()
    /**
     * 已启动 agent 子进程继承的环境变量快照；同进程热切「后台虚拟屏 <-> 前台主屏」或更新
     * `PETIT_SAFE_INSETS` / `PETIT_DISPLAY_MODE` 时必须重拉子进程，禁止复用旧环境进程。
     */
    private var loadedPiEnv: Map<String, String>? = null

    /** app 侧经 binder 现读设置后设置；不设时框架核心默认 false，出错不存现场图 */
    @Volatile
    private var saveOnError = true

    private class InProcOutputRelay(
        private val onImmediateLine: (line: String, fromStderr: Boolean) -> Unit,
        private val onBatchedOutput: (batch: String, fromStderr: Boolean) -> Unit,
    ) : AutoCloseable {
        private val flusher = Executors.newSingleThreadScheduledExecutor { target ->
            Thread(target, "inproc-agent-out-flush").apply { isDaemon = true }
        }
        private val stdoutBatcher = AgentOutputBatcher(false, flusher, onBatchedOutput)
        private val stderrBatcher = AgentOutputBatcher(true, flusher, onBatchedOutput)

        fun accept(line: String, fromStderr: Boolean) {
            val tag = if (fromStderr) "agent!" else "agent|"
            Ln.i("$tag ${line.stripAnsiEscapes()}")
            onImmediateLine(line, fromStderr)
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

    private class ActiveAgent(
        val client: Pointer? = null,
        val session: AgentSession? = null,
        val inProc: PetitInProcAgentSession? = null,
        val inProcOutput: InProcOutputRelay? = null,
    ) {
        /** 这个 client 当前登记着的对象；null 表示还没登记（进程内直连不走 client sink） */
        var sinks: SinkTargets? = null

        val executable: String
            get() = inProc?.executable ?: session?.executable.orEmpty()

        fun isAlive(agentLib: MaaAgentClientLibrary?): Boolean =
            inProc?.isAlive()
                ?: (session?.isAlive() == true &&
                    client != null &&
                    agentLib != null &&
                    agentLib.MaaAgentClientAlive(client).toInt() != 0)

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
    }

    /** JNA Pointer 按地址判等 */
    private data class SinkTargets(val resource: Pointer, val controller: Pointer, val tasker: Pointer)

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
            callbackRef.get()?.onEvent(message.orEmpty(), detailsJson.orEmpty())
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
    }

    /**
     * 把 controller 手里那张缓存帧落到 [path]，供 focus 模板的 `{image}` 用
     *
     * 走文件而不是把字节回传：一张 720p PNG 动辄几百 KB，binder 事务缓冲总共才 1MB，
     * 直接传是在赌。落点由 app 侧给，它挑的是双方都读得到的外部私有目录
     */
    fun saveCachedImage(path: String): Boolean {
        val lib = MaaFrameworkLoader.library ?: return false
        val ctrl = controller ?: return false
        val buffer = lib.MaaImageBufferCreate() ?: return false
        return try {
            if (lib.MaaControllerCachedImage(ctrl, buffer).toInt() == 0) return false
            if (lib.MaaImageBufferIsEmpty(buffer).toInt() != 0) return false
            val size = lib.MaaImageBufferGetEncodedSize(buffer)
            if (size <= 0) return false
            val data = lib.MaaImageBufferGetEncoded(buffer) ?: return false
            val bytes = data.getByteArray(0, size.toInt())
            val file = File(path)
            file.parentFile?.mkdirs()
            file.writeBytes(bytes)
            true
        } catch (e: Throwable) {
            Ln.w("MaaRunner: saveCachedImage failed: ${e.message}")
            false
        } finally {
            lib.MaaImageBufferDestroy(buffer)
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
        if (!setStringOption(lib, MaaGlobalOption.LOG_DIR, logDir)) {
            Ln.w("MaaRunner: set LOG_DIR failed: $logDir")
        }
        setIntOption(
            lib,
            MaaGlobalOption.STDOUT_LEVEL,
            if (debug) MaaLoggingLevel.INFO else MaaLoggingLevel.ERROR,
        )
        // 节点出错时自动存一张现场图，比事后复现便宜；SAVE_DRAW 会每次识别都写盘，暂不开
        setBoolOption(lib, MaaGlobalOption.SAVE_ON_ERROR, saveOnError)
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
        MaaFrameworkLoader.library?.let { setBoolOption(it, MaaGlobalOption.SAVE_ON_ERROR, enabled) }
        Ln.i("MaaRunner: saveOnError=$enabled")
    }

    private fun setStringOption(lib: MaaFrameworkLibrary, key: Int, value: String): Boolean {
        val bytes = value.toByteArray(Charsets.UTF_8)
        // MaaFramework 按 val_size 截取，不看结尾 NUL；Memory 不能申请 0 字节
        val memory = Memory(bytes.size.coerceAtLeast(1).toLong())
        memory.write(0, bytes, 0, bytes.size)
        return lib.MaaGlobalSetOption(key, memory, bytes.size.toLong()).toInt() != 0
    }

    private fun setIntOption(lib: MaaFrameworkLibrary, key: Int, value: Int): Boolean {
        val memory = Memory(Int.SIZE_BYTES.toLong())
        memory.setInt(0, value)
        return lib.MaaGlobalSetOption(key, memory, Int.SIZE_BYTES.toLong()).toInt() != 0
    }

    private fun setBoolOption(lib: MaaFrameworkLibrary, key: Int, value: Boolean): Boolean {
        val memory = Memory(1)
        memory.setByte(0, if (value) 1 else 0)
        return lib.MaaGlobalSetOption(key, memory, 1).toInt() != 0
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
    fun start(payloadJson: String): Boolean {
        synchronized(lifecycleLock) {
            if (running) {
                Ln.w("MaaRunner: already running")
                return false
            }
            running = true
            userStopRequested = false
            failureStopRequested = false
            failureStopCode = null
            failureStopReason = null
        }
        val payload = runCatching { runPlanWireJson.decodeFromString<RunPlanPayload>(payloadJson) }
            .getOrElse {
                synchronized(lifecycleLock) { running = false }
                Ln.e("MaaRunner: bad payload: ${it.message}")
                return false
            }
        worker.execute { runPlan(payload) }
        return true
    }

    /** 幂等：未在跑时也返回 true，避免 app 侧为了停止先查状态 */
    fun stop(): Boolean {
        val lib = MaaFrameworkLoader.library ?: return false
        return stopWithLibrary(lib)
    }

    internal fun stopWithLibrary(lib: MaaFrameworkLibrary): Boolean {
        synchronized(lifecycleLock) {
            if (!running) return true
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
            agents.forEach { it.requestStop() }
            tasker?.let(lib::MaaTaskerPostStop)
        }
        return true
    }

    /**
     * 业务/配置硬拒收熔断停机：锁定 BUSINESS_FAILURE 与首因错误码，严禁调用 markUserStopRequested()。
     */
    fun stopForFailure(errorCode: String, reason: String = ""): Boolean {
        val lib = MaaFrameworkLoader.library ?: return false
        return stopForFailureWithLibrary(lib, errorCode, reason)
    }

    internal fun stopForFailureWithLibrary(
        lib: MaaFrameworkLibrary,
        errorCode: String,
        reason: String = "",
    ): Boolean {
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedReason = reason.trim()
        synchronized(lifecycleLock) {
            if (!running) return true
            failureStopRequested = true
            if (failureStopCode.isNullOrBlank()) {
                failureStopCode = normalizedCode
            }
            if (failureStopReason.isNullOrBlank() && normalizedReason.isNotEmpty()) {
                failureStopReason = normalizedReason
            }
            val effectiveCode = failureStopCode ?: normalizedCode
            val effectiveReason = failureStopReason.orEmpty()
            activeCoordinator?.markBusinessFailureStopRequested(
                errorCode = effectiveCode,
                reason = effectiveReason,
                origin = StopOrigin.BUSINESS_FAILURE,
            )
            val execId = activeCoordinator?.executionId.orEmpty()
            activeResultChannel.get()?.writeStopSignal(
                executionId = execId,
                stopOrigin = StopOrigin.BUSINESS_FAILURE.name,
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

    fun destroy() {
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

    private fun runPlan(payload: RunPlanPayload) {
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
            val lib = MaaFrameworkLoader.library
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
            synchronized(lifecycleLock) {
                running = false
                userStopRequested = false
                failureStopRequested = false
                failureStopCode = null
                failureStopReason = null
                activeCoordinator = null
            }
            runCatching(onRunFinished)
                .onFailure { Ln.w("MaaRunner: onRunFinished failed: ${it.message}") }
            // agent 输出按窗口攒批，晚于终局到 app 就进不了这一轮的日志；同一线程先交，顺序不会乱
            agents.forEach { runCatching { it.flushOutput() } }
            notify { onRunSummaryJson(executionId, summaryJson) }
            notify { onFinished(finalSummary.runOutcome, finalSummary.reason) }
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
    ): RunSummaryWire {
        val executionId = coordinator.executionId
        var userCancelledLoop = false
        var activeTasker = currentTasker
        val resilience = QueueResilienceTracker(
            QueueResilienceConfig(
                continueOnFailure = payload.continueOnFailure,
                maxConsecutiveFailures = payload.maxConsecutiveFailures,
            ),
        )

        for ((index, task) in payload.tasks.withIndex()) {
            if (userCancelledLoop) break
            syncStopStateToCoordinator(coordinator)
            if (refreshTaskerBeforeTask != null) {
                val refreshed = refreshTaskerBeforeTask(activeTasker)
                if (refreshed == null) {
                    return coordinator.buildRunSummary(
                        fatalOutcome = RunOutcome.PREPARE_FAILED,
                        fatalReason = PrepareFailureCode.CONTROLLER_CREATE,
                        currentDisplayGeneration = effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration),
                    )
                }
                activeTasker = refreshed
            }
            val fallbackDep = PetitTaskDependencyRegistry.resolve(task.taskName, task.entry)
            val spec = DispatchTaskSpec(
                index = index,
                taskName = task.taskName,
                entry = task.entry,
                taskInstanceId = coordinator.resolveTaskInstanceId(index, task.taskInstanceId, task.taskName),
                taskAttempt = task.taskAttempt.coerceAtLeast(1),
                providesWorldReady = task.providesWorldReady || fallbackDep.providesWorldReady,
                requiresWorldReady = task.requiresWorldReady || fallbackDep.requiresWorldReady,
                taskCategory = if (task.taskCategory != "business") {
                    TaskCategory.fromWire(task.taskCategory)
                } else {
                    fallbackDep.category
                },
            )

            val activeGen = effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration)
            var decision = coordinator.evaluateBeforeDispatch(spec, activeGen)
            if (decision is DispatchDecision.RequireLiveWorldProbe) {
                decision = runLiveWorldProbe(
                    lib = lib,
                    currentTasker = activeTasker,
                    spec = spec,
                    coordinator = coordinator,
                    resultChannel = resultChannel,
                    resolveCurrentDisplayGeneration = {
                        effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration)
                    },
                    hasAgents = hasAgents,
                    flushAgents = flushAgents,
                    receiptWaitMs = receiptWaitMs,
                )
            }

            when (decision) {
                DispatchDecision.CancelRun -> {
                    releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                    lib.MaaTaskerPostStop(activeTasker)
                    userCancelledLoop = true
                    break
                }

                is DispatchDecision.BlockTask -> {
                    if (decision.needTouchCleanup) {
                        releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                    }
                    // 零 MaaTaskerPostTask、零业务触控：直接回报 BLOCKED 与首因 causeEventId
                    emitTaskOutcome(executionId, decision.outcome)
                    continue
                }

                DispatchDecision.ExecuteTask -> Unit
                DispatchDecision.RequireLiveWorldProbe -> Unit
            }

            // Re-read live displayGeneration right before MaaTaskerPostTask in strict mode
            // so any display loss/recreation during probe or dispatch setup fails closed via coordinator.
            val dispatchGen = effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration)
            if (coordinator.strictDisplayGeneration && dispatchGen != activeGen) {
                when (val recheck = coordinator.evaluateBeforeDispatch(spec, dispatchGen)) {
                    DispatchDecision.CancelRun -> {
                        releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                        lib.MaaTaskerPostStop(activeTasker)
                        userCancelledLoop = true
                        break
                    }

                    is DispatchDecision.BlockTask -> {
                        if (recheck.needTouchCleanup) {
                            releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                        }
                        emitTaskOutcome(executionId, recheck.outcome)
                        continue
                    }

                    DispatchDecision.ExecuteTask,
                    DispatchDecision.RequireLiveWorldProbe,
                    -> Unit
                }
            }

            notify { onTaskStarted(task.taskName, index, payload.tasks.size) }

            val resultFile = resultChannel.prepareForTask(
                executionId = executionId,
                taskInstanceId = spec.taskInstanceId,
                taskAttempt = spec.taskAttempt,
                displayGeneration = dispatchGen,
                taskName = spec.taskName,
                entry = spec.entry,
            )

            val overrides = JsonArray(task.pipelineOverrides).toString()
            activeColdStartTask = spec.providesWorldReady ||
                spec.taskName in COLD_START_TASK_NAMES ||
                spec.entry in COLD_START_TASK_NAMES
            val taskId = lib.MaaTaskerPostTask(activeTasker, task.entry, overrides)
            if (taskId == INVALID_ID) {
                activeColdStartTask = false
                syncStopStateToCoordinator(coordinator)
                val settled = coordinator.settlePostTaskRejected(
                    spec,
                    effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration),
                )
                if (settled.needTouchCleanup) releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
                emitTaskOutcome(executionId, settled.outcome)
                if (settled.haltRemainingTasks || lib.MaaTaskerStopping(activeTasker).toInt() != 0) {
                    if (settled.haltRemainingTasks) userCancelledLoop = true
                    break
                }
                continue
            }
            // v6.0 停机竞态防护（#1660 / 66ba63ed）：叫停若落在前置检查与 PostTask 之间，空闲 Tasker 已跑完旧停机请求，补发 PostStop
            if (isStopRequested() || coordinator.isUserStopRequested() || coordinator.isFailureStopRequested()) {
                lib.MaaTaskerPostStop(activeTasker)
            }

            val status = try {
                lib.MaaTaskerWait(activeTasker, taskId)
            } finally {
                activeColdStartTask = false
            }
            flushAgents()
            syncStopStateToCoordinator(coordinator)
            val receipt = resultChannel.readReceipt(
                executionId = executionId,
                taskInstanceId = spec.taskInstanceId,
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
                currentDisplayGeneration = effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration),
            )
            if (settled.needTouchCleanup) {
                releaseTouchesSafely(coordinator, resolveCleanupDisplayId(payload))
            }
            emitTaskOutcome(executionId, settled.outcome)

            val resilienceAction = resilience.onTaskSettled(
                outcome = settled.outcome,
                userCancelled = coordinator.isUserStopRequested(),
                displayInvalid = coordinator.stopOrigin == StopOrigin.DISPLAY_INVALID,
            )
            when (resilienceAction) {
                is QueueResilienceAction.TripCircuitBreaker -> {
                    Ln.w(
                        "MaaRunner: queue circuit breaker tripped after " +
                            "${resilienceAction.consecutiveFailures}/${resilienceAction.maxConsecutiveFailures} " +
                            "consecutive failures (${resilienceAction.failedTasks.joinToString(", ")})",
                    )
                    userCancelledLoop = true
                    break
                }

                is QueueResilienceAction.ContinueAfterFailure -> {
                    Ln.w(
                        "MaaRunner: task ${resilienceAction.taskName} failed " +
                            "(${resilienceAction.consecutiveFailures}/${resilienceAction.maxConsecutiveFailures} consecutive), " +
                            "continuing queue due to continueOnFailure",
                    )
                }

                QueueResilienceAction.ResetAndContinue,
                QueueResilienceAction.DefaultPolicy,
                -> {
                    if (settled.haltRemainingTasks) {
                        userCancelledLoop = true
                        break
                    }
                }
            }

            // 业务失败引起的 PostStop（如 PetitStartGame 超时）不改记为用户取消：
            // 等待本次 Tasker 退出停止态后继续遍历，让所有后继 requiresWorldReady 任务明确标 BLOCKED 并引用首因。
            if (status == MaaStatus.CANCELLED || lib.MaaTaskerStopping(activeTasker).toInt() != 0) {
                awaitTaskerStoppedHandle(lib, activeTasker)
                if (coordinator.isUserStopRequested() && coordinator.primaryCauseEventId == null) {
                    userCancelledLoop = true
                    break
                }
            }
        }

        return coordinator.buildRunSummary(
            currentDisplayGeneration = effectiveDisplayGeneration(payload, coordinator.strictDisplayGeneration),
        )
    }

    private fun runLiveWorldProbe(
        lib: MaaFrameworkLibrary,
        currentTasker: Pointer,
        spec: DispatchTaskSpec,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        resolveCurrentDisplayGeneration: () -> Long,
        hasAgents: Boolean,
        flushAgents: () -> Unit,
        receiptWaitMs: Long,
    ): DispatchDecision {
        val probeInstanceId = "${coordinator.executionId}:world_probe:${spec.index}"
        val preProbeGen = resolveCurrentDisplayGeneration()
        val resultFile = resultChannel.prepareForTask(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            displayGeneration = preProbeGen,
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
        )
        val taskId = lib.MaaTaskerPostTask(currentTasker, WORLD_PROBE_ENTRY, WORLD_PROBE_OVERRIDE_JSON)
        if (taskId == INVALID_ID) {
            return coordinator.recordLiveWorldProbeResult(
                task = spec,
                probeTaskInstanceId = probeInstanceId,
                frameworkStatus = MaaStatus.FAILED,
                receipt = null,
                currentDisplayGeneration = resolveCurrentDisplayGeneration(),
            )
        }
        if (isStopRequested() || coordinator.isUserStopRequested() || coordinator.isFailureStopRequested()) {
            lib.MaaTaskerPostStop(currentTasker)
        }
        val status = lib.MaaTaskerWait(currentTasker, taskId)
        flushAgents()
        syncStopStateToCoordinator(coordinator)
        val receipt = resultChannel.readReceipt(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            resultFile = resultFile,
            awaitIfMissing = hasAgents,
            maxWaitMs = receiptWaitMs,
        )
        return coordinator.recordLiveWorldProbeResult(
            task = spec,
            probeTaskInstanceId = probeInstanceId,
            frameworkStatus = status,
            receipt = receipt,
            currentDisplayGeneration = resolveCurrentDisplayGeneration(),
        )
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
            VirtualDisplayManager.getDisplayId().takeIf { it > PrimaryDisplayManager.DISPLAY_ID }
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
        val lib = MaaFrameworkLoader.library ?: return
        val handle = synchronized(lifecycleLock) { tasker } ?: return
        awaitTaskerStoppedHandle(lib, handle)
    }

    private fun awaitTaskerStoppedHandle(lib: MaaFrameworkLibrary, handle: Pointer) {
        if (lib.MaaTaskerStopping(handle).toInt() == 0) return
        val since = System.currentTimeMillis()
        Ln.i("MaaRunner: tasker still stopping, waiting for the running task to exit")
        while (lib.MaaTaskerStopping(handle).toInt() != 0) Thread.sleep(TASKER_STOP_POLL_MILLIS)
        Ln.i("MaaRunner: tasker stopped after ${System.currentTimeMillis() - since}ms")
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

            else -> VirtualDisplayManager.getDisplayId().takeIf {
                it != DefaultDisplayConfig.DISPLAY_NONE
            } ?: return PrepareFailure.of(PrepareFailureCode.DISPLAY_NOT_STARTED, "virtual display not started")
        }

        val effectiveResourcePaths = projectRoot
            ?.let { PetitAgentEnv.appendOverridesLayer(File(it), payload.resourcePaths) }
            ?: payload.resourcePaths
        if (resource == null || loadedResourcePaths != effectiveResourcePaths) {
            releaseResource(lib)
            val res = lib.MaaResourceCreate()
                ?: return PrepareFailure.of(PrepareFailureCode.RESOURCE_CREATE, "MaaResourceCreate failed")
            lib.MaaResourceAddSink(res, eventSink, null)
            effectiveResourcePaths.forEach { path ->
                val id = lib.MaaResourcePostBundle(res, path)
                if (id == INVALID_ID || lib.MaaResourceWait(res, id) != MaaStatus.SUCCEEDED) {
                    lib.MaaResourceDestroy(res)
                    return PrepareFailure.of(PrepareFailureCode.RESOURCE_LOAD, "resource load failed: $path")
                }
            }
            resource = res
            loadedResourcePaths = effectiveResourcePaths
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
    internal fun ensureControllerAndTasker(
        lib: MaaFrameworkLibrary,
        payload: RunPlanPayload,
        displayId: Int,
        primaryCaptureSizeProvider: () -> Pair<Int, Int>? = PrimaryDisplayManager::getCaptureSize,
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
            )
        ) {
            if (controller != null &&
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
            // Tasker 手里是旧 controller 的裸指针，跟着一起退
            retired = RetiredHandles(controller, takeTasker())
            controller = ctrl
            boundDisplayId = displayId
            boundResolution = if (payload.displayMode == DisplayMode.PRIMARY) currentPrimaryResolution else null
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
                it.controller?.let { handle -> destroyController(lib, handle) }
            }
        }
    }

    /** PRIMARY 模式任务派发前复查主屏分辨率：竖屏拉起游戏转横屏后立即重建，防止下个任务沿用错位坐标空间 */
    private fun refreshPrimaryTaskerIfResolutionChanged(
        lib: MaaFrameworkLibrary,
        payload: RunPlanPayload,
        activeTasker: Pointer,
    ): Pointer? {
        val currentPrimaryResolution = PrimaryDisplayManager.getCaptureSize()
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
    private fun prepareAgents(lib: MaaFrameworkLibrary, payload: RunPlanPayload): PrepareFailure? {
        if (payload.agents.isEmpty()) {
            if (agents.isNotEmpty()) releaseTasker(lib)
            releaseAgents()
            return null
        }
        val inProcLib = PetitInProcAgentLoader.library
        val agentLib = MaaAgentClientLoader.library
        val allCanUseInProc = inProcLib != null && payload.agents.all {
            PetitInProcAgentSession.isPetitAgentExecutable(it.childExec, it.childArgs)
        }
        if (agentLib == null && !allCanUseInProc) {
            return agentLaunchFailed("libMaaAgentClient.so not loaded, cannot launch agents")
        }

        val resultDir = resolveWritableResultDir()
        val reusable = canReuseLoadedAgents(
            loadedAgents = loadedAgents,
            requestedAgents = payload.agents,
            loadedResultDir = loadedResultDir,
            requestedResultDir = resultDir,
            loadedPiEnv = loadedPiEnv,
            requestedPiEnv = payload.piEnv,
            activeCount = agents.size,
            allAlive = {
                agents.all { it.isAlive(agentLib) }
            },
        )
        if (reusable) {
            agents.forEach { it.resetStop() }
            notifyAgentsConnected()
            return null
        }
        if (agents.isNotEmpty() && loadedPiEnv != payload.piEnv) {
            Ln.i("MaaRunner: agent piEnv changed, restarting live agents to apply updated display/insets env")
        }

        // agent 注册的 custom 节点挂在 resource 上，绑定关系要重来；上一轮的任务可能还在调 agent，先等它退
        releaseTasker(lib)
        releaseAgents()

        val res = resource ?: return agentLaunchFailed("MaaResource not ready for agent registration")
        val workingDir = projectRoot ?: return agentLaunchFailed("PI root not ready, agent has no working directory")
        val agentPiEnv = payload.piEnv + (AgentResultChannel.ENV_RESULT_DIR to resultDir.absolutePath)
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
                )
                if (inProc != null) {
                    Ln.i("MaaRunner: agent[$index] registered in-process (zero TCP loopback)")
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

        agents = started
        loadedAgents = payload.agents
        loadedResultDir = resultDir
        loadedPiEnv = payload.piEnv.toMap()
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

    /** identifier 走 MaaStringBuffer 出参；buffer 由调用方负责销毁 */
    private fun readIdentifier(
        lib: MaaFrameworkLibrary,
        agentLib: MaaAgentClientLibrary,
        client: Pointer,
    ): String? {
        val buffer = lib.MaaStringBufferCreate() ?: return null
        return try {
            if (agentLib.MaaAgentClientIdentifier(client, buffer).toInt() == 0) null
            else lib.MaaStringBufferGet(buffer)?.takeIf(String::isNotEmpty)
        } finally {
            lib.MaaStringBufferDestroy(buffer)
        }
    }

    private fun failAgents(started: List<ActiveAgent>, index: Int, detail: String): PrepareFailure {
        started.forEach { releaseAgent(it) }
        return agentLaunchFailed("agent[$index]: $detail", index)
    }

    private fun agentLaunchFailed(detail: String, index: Int? = null) =
        PrepareFailure(detail, RunOutcome.AGENT_LAUNCH_FAILED, index?.toString().orEmpty())

    private fun releaseAgents() {
        agents.forEach { releaseAgent(it) }
        agents = emptyList()
        loadedAgents = emptyList()
        loadedResultDir = null
        loadedPiEnv = null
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
        if (client != null) {
            runCatching { agentLib?.MaaAgentClientDestroy(client) }
        }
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
                val vd = VirtualDisplayManager.getConfig()
                resolveBackgroundControllerResolution(
                    payloadWidth = payload.screenWidth,
                    payloadHeight = payload.screenHeight,
                    configuredWidth = vd.width,
                    configuredHeight = vd.height,
                    confirmation = VirtualDisplayManager.getLastConfirmation(),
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

    private fun releaseNative() {
        val lib = MaaFrameworkLoader.library ?: return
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

    /** Tasker 手里是 controller 的裸指针，停止时还要用，必须先于它拆 */
    private fun releaseController(lib: MaaFrameworkLibrary) {
        releaseTasker(lib)
        controller?.let { destroyController(lib, it) }
        controller = null
        boundDisplayId = null
        boundResolution = null
    }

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
        const val WORLD_PROBE_ENTRY = "PetitStartGame"
        private val COLD_START_TASK_NAMES = setOf("PetitStartApp", "PetitStartGame")
        const val WORLD_PROBE_OVERRIDE_JSON =
            """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":3.0,"hud_confirm_frames":1}}}]"""
    }
}

internal enum class AgentConnectOutcome {
    CONNECTED,
    EXITED_EARLY,
    CANCELLED,
    TIMED_OUT,
}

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
): Boolean {
    if (!hasController || !isConnected || boundDisplayId != targetDisplayId) return true
    if (displayMode == DisplayMode.PRIMARY && currentPrimaryResolution != null) {
        return boundResolution != currentPrimaryResolution
    }
    return false
}

/**
 * 校验当前存活的 agent 子进程批次能否安全复用于本轮 [RunPlanPayload]。
 * 除声明清单、结果目录与进程存活外，必须逐键核对 `piEnv`（含 `PETIT_DISPLAY_MODE` 与 `PETIT_SAFE_INSETS`），
 * 确保同进程热切「后台虚拟屏 <-> 前台主屏」时触发重拉而非沿用旧环境变量。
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
): Boolean =
    loadedAgents == requestedAgents &&
        loadedResultDir == requestedResultDir &&
        loadedPiEnv == requestedPiEnv &&
        activeCount == requestedAgents.size &&
        allAlive()

/**
 * 先轮询 [MaaAgentClientLibrary.MaaAgentClientAlive] 等 ZMQ 对端连上，再进阻塞的 `Connect` 走握手
 *
 * 直接调 `MaaAgentClientConnect(30s)` 的话，child 启动即退（退出码 1）或用户点停止都要白等满 30 秒，
 * 期间 `tasker` 还没建，`PostStop` 打断不了它；`Alive` 只是 0ms 的 `ZMQ_POLLOUT` 探针，不动已 bind 的端口
 */
internal fun awaitAgentConnect(
    agentLib: MaaAgentClientLibrary,
    client: Pointer,
    session: AgentSession,
    timeoutMillis: Long,
    stopRequested: () -> Boolean,
    pollMillis: Long = AGENT_CONNECT_POLL_MILLIS,
): AgentConnectOutcome {
    val deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMillis)
    while (true) {
        if (stopRequested()) return AgentConnectOutcome.CANCELLED
        if (agentLib.MaaAgentClientAlive(client).toInt() != 0) {
            val remainingMs = TimeUnit.NANOSECONDS.toMillis(deadline - System.nanoTime())
                .coerceAtLeast(MIN_HANDSHAKE_TIMEOUT_MILLIS)
            agentLib.MaaAgentClientSetTimeout(client, remainingMs)
            return if (agentLib.MaaAgentClientConnect(client).toInt() != 0) {
                AgentConnectOutcome.CONNECTED
            } else {
                AgentConnectOutcome.TIMED_OUT
            }
        }
        if (!session.isAlive()) {
            // 兜住「最后一拍刚连上就退出」的极窄窗口；仍没连上就先等退出报告发完再返回，免得 close 截断 stderr
            if (agentLib.MaaAgentClientAlive(client).toInt() != 0) continue
            session.awaitExitReport()
            return AgentConnectOutcome.EXITED_EARLY
        }
        val remainingNs = deadline - System.nanoTime()
        if (remainingNs <= 0L) return AgentConnectOutcome.TIMED_OUT
        val sleepMs = minOf(pollMillis, TimeUnit.NANOSECONDS.toMillis(remainingNs).coerceAtLeast(1L))
        try {
            Thread.sleep(sleepMs)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            return AgentConnectOutcome.CANCELLED
        }
    }
}

private const val AGENT_CONNECT_POLL_MILLIS = 50L
private const val MIN_HANDSHAKE_TIMEOUT_MILLIS = 1_000L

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
