package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import kotlinx.serialization.json.JsonObject

/** Start 时冻结的执行输入；Runner 不再观察用户配置 */
data class RunPlan(
    val projectName: String,
    val projectVersion: String?,
    val controller: ControllerDefinition,
    val resource: ResourceDefinition,
    val runConfigurationId: RunConfigurationId,
    val tasks: List<RuntimeTask>,
    /** PI 声明的 agent，按声明顺序；Runner 逐个建 client 并拉起 child */
    val agents: List<AgentDefinition> = emptyList(),
    /** 注入 agent 子进程的 `PI_*`，见 [PiAgentEnv]；无 agent 的 PI 用不上 */
    val piEnv: Map<String, String> = emptyMap(),
    /** 勾着但这一轮跑不了、被跳过的任务，只进运行日志 */
    val skippedTasks: List<SkippedTask> = emptyList(),
    /** 单任务失败时是否继续调度后续任务（默认关闭，保持严格中断语义；见 Issue #20）。 */
    val continueOnFailure: Boolean = false,
    /** 开启失败继续时的连续失败熔断上限（1..10，默认 3）。 */
    val maxConsecutiveFailures: Int = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES,
    /** 后台虚拟屏触控失效/游戏异常重启时 L4 自动恢复总开关（默认关闭，用户手动开启）。 */
    val autoRelaunchEnabled: Boolean = false,
    /** L4 受控重启单次运行最大次数（1..5，默认 1）。 */
    val autoRelaunchMaxAttempts: Int = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS,
    /** 目标游戏已在后台虚拟屏主世界就绪时是否跳过重复 StartApp（默认开启）。 */
    val skipStartAppWhenInWorld: Boolean = true,
    /** 非手动停止导致的任务意外失败时是否也尝试 L4 受控重启恢复（默认关闭，仅对安全可重入任务生效）。 */
    val autoRelaunchOnUnexpectedTaskFailure: Boolean = false,
    /** L4 重启进服并恢复稳定运行满 60 秒或完成任务后是否自动重置已用重启次数（默认关闭）。 */
    val autoRelaunchResetAttemptsOnRecovery: Boolean = false,
    /** 本轮跨端关联 Trace ID（32 位小写 hex，纯本地生成，零联网）。 */
    val traceId: String? = null,
    /** 本轮跨端关联 Span ID（16 位小写 hex，纯本地生成，零联网）。 */
    val spanId: String? = null,
    /** 来源内置预设 ID（仅匹配 `interface.json` `preset[].name`，严禁透传自定义中文方案名）。 */
    val presetName: String? = null,
    /** 本轮所跑配置单独设置的运行时长上限（分钟）；Start 时冻结，null 表示跟随全局 */
    val runDurationLimitMinutes: Int? = null,
)

data class SkippedTask(val label: String, val reason: UiText)

/** 任务类别：区分主世界业务任务、进游提供者、诊断与纯系统清理，避免一刀切阻断。 */
enum class TaskCategory(val wireName: String) {
    BUSINESS("business"),
    WORLD_PROVIDER("world_provider"),
    DIAGNOSTIC("diagnostic"),
    SYSTEM_CLEANUP("system_cleanup"),
    ;

    companion object {
        fun fromWire(value: String?): TaskCategory =
            entries.firstOrNull { it.wireName.equals(value, ignoreCase = true) } ?: BUSINESS
    }
}

data class RuntimeTask(
    val taskName: String,
    val entry: String,
    /** 有序 patch；Runner 按序传给 MaaFramework，不得提前合并 */
    val pipelineOverrides: List<JsonObject>,
    /** 加载期已物化的展示名；缺省回落 [taskName] */
    val label: String = taskName,
    /** 任务级选项的遥测摘要（[com.aliothmoon.maafw.telemetry.TelemetrySummary]），只进 Span，不下发特权进程 */
    val telemetryOptions: Map<String, String> = emptyMap(),
    /** 配置实例稳定标识（来自 ConfiguredTask.instanceId）；不以 taskName 判重 */
    val taskInstanceId: String = "",
    /** 同一实例的重试代次（首次执行为 1，未启动阻断为 0） */
    val taskAttempt: Int = 1,
    /** 是否产出本轮同显示代次的主世界就绪证据（如 PetitStartApp） */
    val providesWorldReady: Boolean = false,
    /** 是否依赖同轮同显示代次的主世界就绪证据；未就绪时在派发端直接阻断标 BLOCKED */
    val requiresWorldReady: Boolean = false,
    /** 任务类别：诊断与纯系统清理不因主世界未就绪一刀切阻断 */
    val taskCategory: TaskCategory = TaskCategory.BUSINESS,
)

/** 交给 MaaResourcePostBundle 的顺序：先 `resource.path[]`，再当前 controller 的 `attach_resource_path` */
fun RunPlan.resourceBundlePaths(): List<String> = resource.paths + controller.attachResourcePaths

fun RunPlan.taskLabelMap(): Map<String, String> =
    tasks.associate { it.taskName to it.label.ifBlank { it.taskName } }

/** 按稳定 taskInstanceId 索引展示名，避免同名多任务实例互相覆盖。 */
fun RunPlan.taskInstanceLabelMap(): Map<String, String> =
    tasks.mapNotNull { task ->
        val id = task.taskInstanceId.takeIf(String::isNotBlank) ?: return@mapNotNull null
        id to task.label.ifBlank { task.taskName }
    }.toMap()
