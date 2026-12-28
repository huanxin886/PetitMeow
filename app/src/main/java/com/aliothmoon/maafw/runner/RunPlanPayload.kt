package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.constant.DisplayMode
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject

/**
 * RunPlan 过 binder 的线格式
 * 两端在同一个 APK 里，直接复用同一组类；binder 上只传这一个 JSON 串，不做逐字段 parcel
 */
@Serializable
data class RunPlanPayload(
    /** PI resource 的绝对路径，按声明顺序逐个 MaaResourcePostBundle */
    val resourcePaths: List<String>,
    /**
     * 必须与显示器的帧缓冲、触摸坐标空间一致，否则 screencap 立即失败
     * 主屏模式下这两个值被忽略：尺寸由特权进程侧的采集器供数，见 [com.aliothmoon.maafw.constant.DisplayMode]
     */
    val screenWidth: Int,
    val screenHeight: Int,
    /** [com.aliothmoon.maafw.constant.DisplayMode] 取值；决定 Runner 找谁要屏幕尺寸 */
    val displayMode: Int = DisplayMode.BACKGROUND,
    val tasks: List<RuntimeTaskPayload>,
    /** PI 声明的 agent，按声明顺序；空表示本次不起 agent */
    val agents: List<AgentPayload> = emptyList(),
    /** 特权进程从这个 APK 里读 agent 运行时的 assets；它自己解析包路径不如 app 侧直接给可靠 */
    val apkPath: String = "",
    /** agent child 的 LD_LIBRARY_PATH 与 MAAFW_BINARY_PATH 落点 */
    val nativeLibraryDir: String = "",
    /**
     * 注入每个 agent child 的 `PI_*`（见 [PiAgentEnv]）；对本轮所有 agent 相同，故放顶层
     * 特权进程侧还会补 `PI_CLIENT_MAAFW_VERSION`
     */
    val piEnv: Map<String, String> = emptyMap(),
    /** 本轮执行唯一 ID，供特权侧隔离迟到回调与关联原子结果文件 */
    val executionId: String = "",
    /** 启动意图 ID（与主进程授权/启动会话串联） */
    val attemptId: String = "",
    /** 冻结的显示代次；0 表示旧端未传或无活跃虚拟屏（后台严格模式拦截 0） */
    val displayGeneration: Long = 0L,
    /** 本轮冻结请求的 DPI；0 表示未指定 */
    val requestedDpi: Int = 0,
    /** 显示分辨率来源：follow_resource | manual */
    val displayPolicySource: String = "follow_resource",
    /** 后台模式下是否严格校验显示代次与有效非零 displayId */
    val strictDisplayVerification: Boolean = true,
    /** 本轮冻结配置摘要哈希 */
    val configHash: String = "",
    /** 可选队列容错开关（Issue #20）：默认 false 保持严格失败中止；开启后单任务失败时允许继续后续任务 */
    val continueOnFailure: Boolean = false,
    /** 开启 [continueOnFailure] 时的最大连续失败熔断上限 */
    val maxConsecutiveFailures: Int = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES,
    /** 后台虚拟屏触控失效/游戏异常重启时 L4 自动恢复开关（默认 false，用户手动开启） */
    val autoRelaunchEnabled: Boolean = false,
    /** L4 受控重启单次运行最大次数（1..5，默认 1） */
    val autoRelaunchMaxAttempts: Int = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS,
    /** 目标游戏已在后台虚拟屏主世界就绪时是否跳过重复 StartApp（默认 true） */
    val skipStartAppWhenInWorld: Boolean = true,
    /** 非手动停止导致的任务意外失败时是否也尝试 L4 受控重启恢复（默认 false） */
    val autoRelaunchOnUnexpectedTaskFailure: Boolean = false,
    /** 恢复稳定正常运行满 60 秒或完成任务后是否自动重置已用重启次数（默认 false） */
    val autoRelaunchResetAttemptsOnRecovery: Boolean = false,
)

@Serializable
data class AgentPayload(
    /** 只留作诊断：Android 上不解释也不执行，见 docs/pi-compatibility.md */
    val childExec: String,
    /** identifier 由 Runner 追加到末位，此处不含 */
    val childArgs: List<String>,
)

@Serializable
data class RuntimeTaskPayload(
    val taskName: String,
    val entry: String,
    /**
     * 有序 patch，原样作为 JSON array 传给 MaaTaskerPostTask
     * MaaFramework 侧按数组顺序合并（Task/Context.cpp 的 is_array 分支），不能在这里提前合并成一个对象
     */
    val pipelineOverrides: List<JsonObject>,
    /** 稳定任务实例 ID，允许同配置内同名多任务隔离 */
    val taskInstanceId: String = "",
    /** 尝试代次（首次执行为 1） */
    val taskAttempt: Int = 1,
    /** 是否产出同轮主世界就绪证据（如 PetitStartApp） */
    val providesWorldReady: Boolean = false,
    /** 是否要求主世界已就绪；未就绪时在派发端直接阻断，零业务触控 */
    val requiresWorldReady: Boolean = false,
    /** 任务类别 wire 名（business | world_provider | diagnostic | system_cleanup） */
    val taskCategory: String = "business",
)

/** Runner 写给 C++ Agent 的当前任务上下文（$PETIT_RESULT_DIR/active_task.json），保证单轮同步关联。 */
@Serializable
data class ActiveTaskDescriptorWire(
    val schemaVersion: Int = 1,
    val executionId: String,
    val taskInstanceId: String,
    val taskAttempt: Int,
    val displayGeneration: Long,
    val taskName: String,
    val entry: String,
    val resultFile: String,
)

/**
 * Runner 在调用 MaaTaskerPostStop 前原子写入的停止归因信号（$PETIT_RESULT_DIR/stop_signal.json），
 * 供 C++ Agent 区分「用户主动停止」与「白屏/守护熔断或业务失败停止」。
 */
@Serializable
data class StopSignalWire(
    val schemaVersion: Int = 1,
    val executionId: String = "",
    val stopOrigin: String = "USER_CANCEL",
    val errorCode: String = "TASK_CANCELLED",
    val reason: String = "",
)

/** C++ Agent 在返回 MaaBool 前原子落盘（及 stdout 兜底）的结构化业务结果。 */
@Serializable
data class AgentTaskResultWire(
    val schemaVersion: Int = 1,
    val executionId: String = "",
    val taskInstanceId: String = "",
    val taskAttempt: Int = 0,
    val displayGeneration: Long = 0L,
    val action: String = "",
    val success: Boolean = false,
    val worldReady: Boolean = false,
    val outcome: String = "",
    val errorCode: String? = null,
    val lastStage: String? = null,
    val stopRequested: Boolean = false,
    val elapsedMs: Long? = null,
    val hudConfirmed: Boolean = false,
    val startClicks: Int = 0,
    val enterClicks: Int = 0,
    val popupsDismissed: Int = 0,
    val message: String = "",
    val domain: String? = null,
    val maturity: String? = null,
    val detail: String? = null,
    val repeatCount: Int? = null,
    val isFallback: Boolean = false,
    val requestedEp: String? = null,
    val actualEp: String? = null,
)

/** 派发端发往 App 侧的单任务权威终态 JSON（IMaaRunnerCallback.onTaskOutcomeJson）。 */
@Serializable
data class TaskOutcomeWire(
    val schemaVersion: Int = 2,
    val executionId: String = "",
    val taskInstanceId: String = "",
    val taskAttempt: Int = 1,
    val index: Int = 0,
    val taskName: String = "",
    val outcome: String = "FAILED",
    val success: Boolean = false,
    val cancelled: Boolean = false,
    val errorCode: String? = null,
    val causeEventId: String? = null,
    val eventId: String? = null,
    val sourceSeq: Long = 0L,
    val frameworkStatus: String? = null,
    val businessConfirmed: Boolean? = null,
    val displayGeneration: Long? = null,
    val lastStage: String? = null,
    val stopOrigin: String = "NONE",
    val message: String? = null,
    val evidence: Map<String, String> = emptyMap(),
)

/** 整轮收口权威摘要 JSON（IMaaRunnerCallback.onRunSummaryJson & RemoteService.getLastRunResultJson）。 */
@Serializable
data class RunSummaryWire(
    val schemaVersion: Int = 2,
    val executionId: String = "",
    val runOutcome: Int = RunOutcome.FAILED,
    val reason: String = "",
    val stopOrigin: String = "NONE",
    val primaryErrorCode: String? = null,
    val primaryCauseEventId: String? = null,
    val displayGeneration: Long? = null,
    val taskOutcomes: List<TaskOutcomeWire> = emptyList(),
)

/** 整轮执行的结果，取值随 IMaaRunnerCallback.onFinished 过 binder */
object RunOutcome {
    const val COMPLETED = 0
    const val COMPLETED_WITH_FAILURES = 1
    const val CANCELLED = 2
    const val FAILED = 3

    /** reason 只带失败 agent 的序号：细节是带设备路径的排障字面量，只进特权进程 logcat，不当用户文案 */
    const val AGENT_LAUNCH_FAILED = 4

    /** 建资源、控制器、Tasker 这一段没成；reason 是 [PrepareFailureCode]，细节同样只进 logcat */
    const val PREPARE_FAILED = 5
}

/** [RunOutcome.PREPARE_FAILED] 的原因码；app 侧按它本地化，认不出的原样显示 */
object PrepareFailureCode {
    const val FRAMEWORK_NOT_LOADED = "framework-not-loaded"
    const val BRIDGE_NOT_LOADED = "bridge-not-loaded"
    const val CAPTURE_NOT_STARTED = "capture-not-started"
    const val DISPLAY_NOT_STARTED = "display-not-started"
    const val RESOURCE_CREATE = "resource-create"
    const val RESOURCE_OPTION = "resource-option"
    const val RESOURCE_LOAD = "resource-load"
    const val CONTROLLER_CREATE = "controller-create"
    const val CONTROLLER_CONNECT = "controller-connect"
    const val TASKER_CREATE = "tasker-create"
    const val TASKER_BIND = "tasker-bind"
    const val AGENT_SINKS = "agent-sinks"
}

/** 线格式的编解码；宽容未知字段，便于 app 与特权进程版本短暂不一致时不至于直接崩 */
val runPlanWireJson: Json = AppJson.DefaultEncoded
