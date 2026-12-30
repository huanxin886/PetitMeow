package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.StateFlow

/** 与 MaaFramework 的唯一执行边界；隐藏 JNI / handle / callback */
interface RunnerPort {
    val state: StateFlow<RunnerState>
    val events: Flow<RunnerEventEnvelope>

    /** [executionId] 由编排层先生成：会话日志在 start 之前就要按它开文件 */
    suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult
    suspend fun stop(): RunnerCommandResult

    /**
     * 系统/配置硬拒收等业务失败熔断停机：与用户手动取消 [stop] 严格隔离，
     * 必须锁定 [stopOrigin]（默认 [StopOrigin.BUSINESS_FAILURE]）与首因 [errorCode]，
     * 绝不将失败误记为 `USER_CANCEL` / `TASK_CANCELLED`。
     */
    suspend fun stopForFailure(
        errorCode: String,
        reason: String = "",
        stopOrigin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ): RunnerCommandResult = stop()

    /**
     * Execution-scoped failure stop: stops only if the currently active execution matches [expectedExecutionId].
     * Stale async callbacks from an already finished run are ignored instead of killing a newer run.
     */
    suspend fun stopForFailure(
        expectedExecutionId: String,
        errorCode: String,
        reason: String = "",
        stopOrigin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ): RunnerCommandResult {
        val current = state.value
        val activeId = current.activeExecution?.executionId
        if (!current.phase.isBusy || (activeId != null && activeId != expectedExecutionId)) {
            return RunnerCommandResult.Accepted
        }
        return stopForFailure(errorCode = errorCode, reason = reason, stopOrigin = stopOrigin)
    }

    /**
     * 把当前缓存帧按已编码格式写到 [path]（PNG）；拿不到帧或后端不支持时返回 false
     *
     * 走文件而不是回传字节：一帧 720p PNG 几百 KB，binder 事务缓冲总共才 1MB。
     * 训练数据采集（[com.aliothmoon.maafw.dataset.DatasetCaptureBus]）用得上。
     */
    suspend fun saveCurrentFrame(path: String): Boolean = false
}

/** 轮次与任务名在收到回调时冻下：日志异步消费，那时 state 可能已进下一个任务甚至下一轮 */
data class RunnerEventEnvelope(
    val executionId: String,
    val taskLabel: String?,
    val event: RunnerEvent,
)

data class RunnerState(
    val phase: RunnerPhase = RunnerPhase.Idle,
    val activeExecution: ActiveExecution? = null,
    /** 仅内存；进程重启可清空 */
    val latestResult: ExecutionResult? = null,
)

sealed interface RunnerPhase {
    data class Unavailable(val reason: String) : RunnerPhase
    data object Idle : RunnerPhase
    data object Preparing : RunnerPhase
    data object Running : RunnerPhase
    data object Stopping : RunnerPhase
}

/** 配置锁定与启停态共用；新增 phase 时只改此处 */
val RunnerPhase.isBusy: Boolean
    get() = this == RunnerPhase.Preparing || this == RunnerPhase.Running || this == RunnerPhase.Stopping

/** 单任务的权威业务终态（独立于本地化文案，所有展示面与日志统一消费）。 */
enum class TaskOutcome {
    SUCCEEDED,
    FAILED,
    CANCELLED,
    BLOCKED,
    SKIPPED,
    RESULT_MISSING,
    ;

    val isSuccess: Boolean get() = this == SUCCEEDED

    companion object {
        fun fromWire(value: String?): TaskOutcome? =
            entries.firstOrNull { it.name.equals(value, ignoreCase = true) }
    }
}

/** 停止来源：严格区分用户主动取消与业务失败触发的 PostStop，已提交业务首因不被后到取消覆盖。 */
enum class StopOrigin {
    NONE,
    USER_CANCEL,
    BUSINESS_FAILURE,
    DISPLAY_INVALID,
    TIMEOUT,
    WATCHDOG,
    REMOTE_GONE,
    ;

    companion object {
        fun fromWire(value: String?): StopOrigin =
            entries.firstOrNull { it.name.equals(value, ignoreCase = true) } ?: NONE
    }
}

/** 运行执行端稳定错误码（语言无关；与 core/logging 错误码表对齐）。 */
object RunErrorCode {
    const val WORLD_HUD_TIMEOUT = "WORLD_HUD_TIMEOUT"
    const val WORLD_NOT_READY = "WORLD_NOT_READY"
    const val DEPENDENCY_NOT_READY = "DEPENDENCY_NOT_READY"
    const val RESULT_MISSING = "RESULT_MISSING"
    const val FRAMEWORK_TASK_FAILED = "FRAMEWORK_TASK_FAILED"
    const val TASK_CANCELLED = "TASK_CANCELLED"
    const val CAPTURE_FAILED = "CAPTURE_FAILED"
    const val POST_TASK_REJECTED = "POST_TASK_REJECTED"
    const val DISPLAY_GENERATION_STALE = "DISPLAY_GENERATION_STALE"
    const val DISPLAY_NOT_READY = "DISPLAY_NOT_READY"
    const val REMOTE_GONE = "REMOTE_GONE"
    const val RUN_RESULT_MISSING = "RUN_RESULT_MISSING"
    const val APP_LAUNCH_FAILED = "APP_LAUNCH_FAILED"
    const val APP_START_PACKAGE_NOT_FOUND = "APP_START_PACKAGE_NOT_FOUND"
    const val APP_START_ACTIVITY_FAILED = "APP_START_ACTIVITY_FAILED"
    const val APP_START_PIN_FAILED = "APP_START_PIN_FAILED"
    const val APP_START_PROCESS_DEAD = "APP_START_PROCESS_DEAD"
    const val GAME_RESTARTED = "GAME_RESTARTED"
    const val RELAUNCH_RECOVERY_FAILED = "RELAUNCH_RECOVERY_FAILED"

    /** 将底层 DriverClass.lastAppStartOutcome 映射为稳定运行期错误码；非失败或未知返回 null。 */
    fun fromAppStartOutcome(outcome: String?): String? {
        val normalized = outcome?.trim()?.lowercase().orEmpty()
        if (normalized.isEmpty()) return null
        return when {
            normalized == "package_not_found" -> APP_START_PACKAGE_NOT_FOUND
            normalized == "start_activity_failed" || normalized == "primary_failed" -> APP_START_ACTIVITY_FAILED
            normalized.startsWith("pin_failed_") -> APP_START_PIN_FAILED
            normalized == "first_frame_timeout_process_dead" -> APP_START_PROCESS_DEAD
            else -> null
        }
    }
}

data class ActiveExecution(
    val executionId: String,
    val runConfigurationId: RunConfigurationId,
    val currentTaskName: String?,
    /** 恒等于 [taskResults] 的条数：已结束（含成功/失败/阻断）才算已结算，正在跑的那条不算 */
    val completedTaskCount: Int,
    val totalTaskCount: Int,
    val taskResults: List<TaskResult>,
    /** 本轮冻住的 name → 展示名；缺的回落 [currentTaskName] */
    val taskLabels: Map<String, String> = emptyMap(),
    /** 按 taskInstanceId 索引的展示名，优先于 [taskLabels] 以隔离同名多实例 */
    val taskInstanceLabels: Map<String, String> = emptyMap(),
    val currentTaskInstanceId: String? = null,
    val stopOrigin: StopOrigin = StopOrigin.NONE,
    val primaryErrorCode: String? = null,
    val primaryCauseEventId: String? = null,
    val displayGeneration: Long? = null,
) {
    val currentTaskLabel: String?
        get() = labelFor(currentTaskInstanceId, currentTaskName)

    fun labelFor(taskInstanceId: String?, taskName: String?): String? {
        val byInstance = taskInstanceId?.takeIf(String::isNotBlank)?.let { taskInstanceLabels[it] }
        if (!byInstance.isNullOrBlank()) return byInstance
        return taskName?.let { taskLabels[it]?.takeIf(String::isNotBlank) ?: it }
    }
}

data class TaskResult(
    val taskName: String,
    val success: Boolean,
    val message: String? = null,
    val taskInstanceId: String = "",
    val taskAttempt: Int = 1,
    val outcome: TaskOutcome = if (success) TaskOutcome.SUCCEEDED else TaskOutcome.FAILED,
    val errorCode: String? = null,
    val causeEventId: String? = null,
    val eventId: String? = null,
    val frameworkStatus: String? = null,
    val businessConfirmed: Boolean? = null,
    val displayGeneration: Long? = null,
    val lastStage: String? = null,
    val evidence: Map<String, String> = emptyMap(),
)

sealed interface ExecutionResult {
    val taskResults: List<TaskResult>
    val errorCode: String?
    val causeEventId: String?
    val stopOrigin: StopOrigin

    data class Completed(
        override val taskResults: List<TaskResult>,
        override val errorCode: String? = null,
        override val causeEventId: String? = null,
        override val stopOrigin: StopOrigin = StopOrigin.NONE,
    ) : ExecutionResult

    data class CompletedWithFailures(
        override val taskResults: List<TaskResult>,
        override val errorCode: String? = null,
        override val causeEventId: String? = null,
        override val stopOrigin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ) : ExecutionResult

    data class Cancelled(
        override val taskResults: List<TaskResult>,
        override val errorCode: String? = RunErrorCode.TASK_CANCELLED,
        override val causeEventId: String? = null,
        override val stopOrigin: StopOrigin = StopOrigin.USER_CANCEL,
    ) : ExecutionResult

    data class Failed(
        val reason: UiText,
        override val taskResults: List<TaskResult> = emptyList(),
        override val errorCode: String? = null,
        override val causeEventId: String? = null,
        override val stopOrigin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ) : ExecutionResult
}

/** 旁路观测（日志/进度）；不参与状态机判定 */
sealed interface RunnerEvent {
    /** 只给观察者对账用的节点，本身不成行；日志、屏保这类展示面一律跳过 */
    sealed interface Marker : RunnerEvent

    /**
     * 一轮的最后一个事件，带着这一轮的结局；会话日志等它被消费到再关文件
     *
     * 结局随事件走而不是让消费方回头看 state：marker 先于 phase 收回 Idle 发出，
     * 回头看的那一刻 state 可能还没翻过来，也可能已经是下一轮
     */
    data class ExecutionFinished(val result: ExecutionResult) : Marker

    /** 外壳自产的一句话，不是 MaaFramework 的原话 */
    data class Log(val message: String) : RunnerEvent

    data class Progress(
        val taskName: String,
        val completed: Int,
        val total: Int,
        val taskInstanceId: String = "",
        val taskAttempt: Int = 1,
        val sourceSeq: Long = 0L,
    ) : RunnerEvent

    /**
     * 一个任务跑完（或被依赖阻断），[index] 与开跑时那条 [Progress.completed] 相同
     *
     * 与 [Progress]、[ExecutionFinished] 同走这一条有序流：遥测按它收任务 Span，
     * 看 state 里的 taskResults 会与事件乱序，看框架的 `Tasker.Task.*` 又可能晚于整轮终局
     *
     * [cancelled] 为真时任务没成功是因为外壳叫停了这一轮（手动停、抢占、时长上限），不是它自己失败
     */
    data class TaskFinished(
        val index: Int,
        val success: Boolean,
        val cancelled: Boolean = false,
        val taskInstanceId: String = "",
        val taskAttempt: Int = 1,
        val outcome: TaskOutcome? = null,
        val errorCode: String? = null,
        val causeEventId: String? = null,
        val eventId: String? = null,
        val sourceSeq: Long = 0L,
        val late: Boolean = false,
        val lastStage: String? = null,
        val message: String? = null,
        val evidence: Map<String, String> = emptyMap(),
    ) : Marker

    /**
     * MaaFramework 的一条原样通知
     *
     * 两段分开带，不在这里拼串：拼上之后消费方既没法按事件名分类，也没法把
     * [details] 单独折叠起来。识别哪一类看 [message] 前缀，不另设事件类型
     */
    data class Callback(val message: String, val details: String) : RunnerEvent

    /** 事件名为空——协议异常，[raw] 是原样详情 */
    data class MalformedCallback(val raw: String) : RunnerEvent

    /**
     * agent child 的一行输出；与 MaaFramework 的通知不是同一回事，单列一档
     *
     * [fromStderr] 的用处是把「agent 自己 print 的」与「加载器、解释器写的」分开——
     * 链接器的 unused DT entry 警告走 stderr，那不是 agent 在说话
     */
    data class AgentOutput(val line: String, val fromStderr: Boolean) : RunnerEvent {
        /** 特权进程按窗口攒批，[line] 可能是用换行连起来的好几行 */
        val lineCount: Int get() = line.count { it == '\n' } + 1
    }

    /**
     * 一个 agent child 已经 MaaAgentClientConnect 成功（或本轮复用了还活着的）
     *
     * 不是 child 自己 print 的，也不是 MaaFramework 回调——编排层的事实，单独一档才能进进度档
     *
     * [exec] 是特权进程真正 exec 的那条路径（来自 `agent-runtime.json`），不是 PI 的 child_exec：
     * 后者按桌面端整条命令行写，设备上根本没跑那个东西，显示出来只会误导排障
     *
     * [name] 来自配方 `agent.runtimes[].name`，写了就优先显示
     */
    data class AgentConnected(val index: Int, val total: Int, val exec: String, val name: String? = null) : RunnerEvent {
        val label: String get() = agentLabel(name, exec, index)
    }

    /**
     * 一个 agent child 没被要求退出却退了：崩溃、被系统杀掉、或自己提前退出
     *
     * 特权进程等在 child 上得来的事实，不靠 MaaFramework 报——框架要到下一次 custom 调用超时才知道对端没了
     *
     * [crashReport] 是 `log/crash/` 下的现场文件名，只有被 debuggerd 接管的信号（SIGSEGV、SIGABRT 这些）才有
     */
    data class AgentExited(
        val index: Int,
        val exec: String,
        val exitCode: Int,
        val crashReport: String? = null,
        val name: String? = null,
    ) : RunnerEvent {
        val label: String get() = agentLabel(name, exec, index)

        val signal: Int? get() = AgentExitCode.signalOf(exitCode)
    }

    /**
     * PI 声明的消息模板，唯一一条不是原始转储的事件（见 [FocusMessage]）
     *
     * [details] 是同一条回调的原始详情：遥测要从 `node_details` 里分出失败阶段，展示侧不用它
     */
    data class Focus(val focus: FocusMessage, val details: String = "") : RunnerEvent
}

/** 配方 `agent.runtimes[].name` 写了就用它，否则取可执行体的文件名 */
internal fun agentLabel(name: String?, exec: String, index: Int): String =
    name?.takeIf(String::isNotBlank)
        ?: exec.substringAfterLast('/').substringAfterLast('\\').ifBlank { "agent[$index]" }

sealed interface RunnerCommandResult {
    data object Accepted : RunnerCommandResult
    /** [error] 是外壳这一侧接住的异常；特权进程里的失败只回一个 false，现场在调试模式抓的 logcat 里 */
    data class Rejected(val reason: UiText, val error: Throwable? = null) : RunnerCommandResult
}
