package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.runner.RunLaunchResult
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.runner.WhenBusy
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.sync.Mutex
import timber.log.Timber

/** 面向多渠道 `/菜单`、`/方案` 展示的有序配置方案条目（1-based 编号）。 */
data class BotProfileItem(
    val oneBasedIndex: Int,
    val profileId: String,
    val name: String,
    val isSelected: Boolean,
    val isRunning: Boolean,
    val enabledTaskCount: Int = 0,
    val totalTaskCount: Int = 0,
)

/** 单个任务流中的任务条目（1-based 编号）。 */
data class BotTaskItem(
    val oneBasedIndex: Int,
    val instanceId: String,
    val taskName: String,
    val displayName: String,
    val enabled: Boolean,
    val optionSummary: String = "",
)

/** 指定配置方案的任务流完整快照。 */
data class BotFlowSnapshot(
    val profileIndex: Int,
    val profileId: String,
    val profileName: String,
    val isActive: Boolean,
    val isRunning: Boolean,
    val tasks: List<BotTaskItem>,
)

/** 远程启停与任务流修改指令的结构化执行结果。 */
sealed interface BotControlResult {
    data class Started(
        val profileName: String,
        val oneBasedIndex: Int?,
    ) : BotControlResult

    data class SingleTaskStarted(
        val profileName: String,
        val taskName: String,
        val oneBasedTaskIndex: Int,
    ) : BotControlResult

    data class AlreadyRunning(
        val runningProfileName: String?,
    ) : BotControlResult

    data class BusyCannotModify(
        val runningProfileName: String?,
    ) : BotControlResult

    data class InvalidIndex(
        val requestedIndex: Int,
        val totalProfiles: Int,
    ) : BotControlResult

    data class InvalidTaskIndex(
        val requestedIndex: Int,
        val totalTasks: Int,
    ) : BotControlResult

    data object NoProfiles : BotControlResult

    data class NoTasks(
        val profileName: String,
    ) : BotControlResult

    data class ProfileSwitched(
        val profileName: String,
        val oneBasedIndex: Int,
    ) : BotControlResult

    data class TaskToggled(
        val profileName: String,
        val taskName: String,
        val oneBasedTaskIndex: Int,
        val enabled: Boolean,
    ) : BotControlResult

    data class TaskMoved(
        val profileName: String,
        val taskName: String,
        val fromIndex: Int,
        val toIndex: Int,
    ) : BotControlResult

    data class Rejected(
        val reason: String,
    ) : BotControlResult

    data class Stopped(
        val profileName: String?,
        val phaseSummary: String?,
    ) : BotControlResult

    data object NotRunning : BotControlResult
}

/**
 * 多渠道统一远程控制解耦端口（QQ / WeChat / Telegram / Discord / KOOK 共用）。
 *
 * 将指令层与底层 `RunLauncher` / `RunnerPort` / `UserConfigurationStore` 解耦，
 * 便于纯 JVM 单测断言鉴权阻断与零副作用，同时保证生产实现走权威编排管线。
 */
interface BotControlPort {
    suspend fun listProfiles(): List<BotProfileItem>
    suspend fun startProfile(oneBasedIndex: Int?): BotControlResult
    suspend fun stopCurrentRun(): BotControlResult

    /**
     * PR #1761：按可选 1-based 方案下标停止并在执行停止前二次复核授权。
     * 默认实现向后兼容既有单测替身，仍严格执行停前授权复核。
     */
    suspend fun stopRun(
        oneBasedIndex: Int? = null,
        recheckAuth: (suspend () -> Boolean)? = null,
    ): BotControlResult {
        if (recheckAuth != null && !recheckAuth()) {
            return BotControlResult.Rejected("Control authorization changed; stop cancelled.")
        }
        return stopCurrentRun()
    }
    suspend fun inspectProfileTasks(oneBasedProfileIndex: Int? = null): BotFlowSnapshot? = null
    suspend fun switchActiveProfile(oneBasedProfileIndex: Int): BotControlResult = BotControlResult.NoProfiles
    suspend fun setTaskEnabled(
        oneBasedTaskIndex: Int,
        enabled: Boolean,
        oneBasedProfileIndex: Int? = null,
    ): BotControlResult = BotControlResult.NoProfiles

    suspend fun moveTask(
        fromOneBasedIndex: Int,
        toOneBasedIndex: Int,
        oneBasedProfileIndex: Int? = null,
    ): BotControlResult = BotControlResult.NoProfiles

    suspend fun runSingleTask(
        oneBasedTaskIndex: Int,
        oneBasedProfileIndex: Int? = null,
    ): BotControlResult = BotControlResult.NoProfiles
}

/** 未注入远程控制能力时的安全空实现（供只读测试替身默认使用）。 */
object NoOpBotControlPort : BotControlPort {
    override suspend fun listProfiles(): List<BotProfileItem> = emptyList()
    override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult = BotControlResult.NoProfiles
    override suspend fun stopCurrentRun(): BotControlResult = BotControlResult.NotRunning
}

/**
 * 生产远程控制桥接实现：
 * - 全部启动走权威 [RunLauncher.launch]（`RunTrigger.Overlay` + `WhenBusy.Reject`），
 *   复用全部前置检查、特权服务检查、配置校验与前后台 UI/通知栏/遥测同步，绝不绕过安全门禁；
 * - 使用非阻塞互斥锁 [controlMutex] 防止连续快速点击快捷按钮造成并发重入双发。
 */
class DefaultBotControlPort(
    private val configurationStore: UserConfigurationStore,
    private val runLauncherProvider: () -> RunLauncher,
    private val runnerPort: RunnerPort,
    private val progressAggregator: RunProgressAggregator,
    private val renderText: (UiText) -> String,
) : BotControlPort {

    private val controlMutex = Mutex()

    @Volatile
    private var lastLaunchedConfigId: String? = null

    override suspend fun listProfiles(): List<BotProfileItem> {
        val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull() ?: return emptyList()
        val isBusy = runnerPort.state.value.phase.isActiveBusy()
        val activeId = cfg.activeConfigurationId?.value
        val runningId = if (isBusy) {
            lastLaunchedConfigId?.takeIf { id -> cfg.configurations.any { it.id.value == id } } ?: activeId
        } else {
            lastLaunchedConfigId = null
            null
        }
        return cfg.configurations.mapIndexed { idx, rc ->
            BotProfileItem(
                oneBasedIndex = idx + 1,
                profileId = rc.id.value,
                name = rc.name.ifBlank { "#${idx + 1}" },
                isSelected = rc.id.value == activeId,
                isRunning = isBusy && rc.id.value == runningId,
                enabledTaskCount = rc.tasks.count { it.enabled },
                totalTaskCount = rc.tasks.size,
            )
        }
    }

    override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.AlreadyRunning(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return BotControlResult.AlreadyRunning(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return BotControlResult.NoProfiles
            val profiles = cfg.configurations
            if (profiles.isEmpty()) return BotControlResult.NoProfiles

            val resolvedIndex: Int
            val target = if (oneBasedIndex == null) {
                val active = cfg.configuration(cfg.activeConfigurationId) ?: profiles.first()
                resolvedIndex = (profiles.indexOfFirst { it.id == active.id }.takeIf { it >= 0 } ?: 0) + 1
                active
            } else {
                if (oneBasedIndex !in 1..profiles.size) {
                    return BotControlResult.InvalidIndex(oneBasedIndex, profiles.size)
                }
                resolvedIndex = oneBasedIndex
                profiles[oneBasedIndex - 1]
            }

            val launchResult = runLauncherProvider().launch(
                trigger = RunTrigger.Overlay,
                configurationId = target.id,
                whenBusy = WhenBusy.Reject,
            )
            mapLaunchResult(launchResult) {
                lastLaunchedConfigId = target.id.value
                Timber.i("BotControlPort: started profile #%d (%s)", resolvedIndex, target.id.value)
                BotControlResult.Started(
                    profileName = target.name.ifBlank { "#$resolvedIndex" },
                    oneBasedIndex = resolvedIndex,
                )
            }
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun stopCurrentRun(): BotControlResult = stopRun(oneBasedIndex = null, recheckAuth = null)

    override suspend fun stopRun(
        oneBasedIndex: Int?,
        recheckAuth: (suspend () -> Boolean)?,
    ): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.Rejected(renderText(uiTextOf(R.string.qqbot_ctrl_err_busy)))
        }
        return try {
            val state = runnerPort.state.value
            if (!state.phase.isActiveBusy()) {
                lastLaunchedConfigId = null
                return BotControlResult.NotRunning
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
            val profiles = cfg?.configurations.orEmpty()
            val activeId = cfg?.activeConfigurationId?.value
            val runningId = lastLaunchedConfigId?.takeIf { id -> profiles.any { it.id.value == id } } ?: activeId
            val runningName = currentRunningProfileName()

            if (oneBasedIndex != null) {
                if (profiles.isEmpty()) return BotControlResult.NoProfiles
                if (oneBasedIndex !in 1..profiles.size) {
                    return BotControlResult.InvalidIndex(oneBasedIndex, profiles.size)
                }
                val target = profiles[oneBasedIndex - 1]
                if (runningId != null && target.id.value != runningId) {
                    return BotControlResult.Rejected(
                        renderText(
                            uiTextOf(
                                R.string.qqbot_ctrl_stop_wrong_profile_fmt,
                                oneBasedIndex,
                                runningName ?: "#?",
                            ),
                        ),
                    )
                }
            }

            // PR #1761：在最终派发 runnerPort.stop() 前复核远程控制授权与实例存在性，杜绝撤权窗口误停。
            if (recheckAuth != null && !recheckAuth()) {
                return BotControlResult.Rejected(renderText(uiTextOf(R.string.qqbot_ctrl_err_auth_changed)))
            }
            if (oneBasedIndex != null) {
                val latestCfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                val latestProfiles = latestCfg?.configurations.orEmpty()
                if (oneBasedIndex !in 1..latestProfiles.size) {
                    return BotControlResult.InvalidIndex(oneBasedIndex, latestProfiles.size)
                }
            }

            val progress = progressAggregator.snapshot.value
            val phaseSummary = progress.queueSummary.currentTaskLabel
                ?: progress.queueSummary.currentTaskName
                ?: state.activeExecution?.currentTaskLabel
                ?: state.phase.javaClass.simpleName
            runnerPort.stop()
            Timber.i("BotControlPort: stop dispatched for %s", runningName ?: "active")
            BotControlResult.Stopped(
                profileName = runningName,
                phaseSummary = phaseSummary,
            )
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): BotFlowSnapshot? {
        val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull() ?: return null
        val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex) ?: return null
        val isBusy = runnerPort.state.value.phase.isActiveBusy()
        val activeId = cfg.activeConfigurationId?.value
        val runningId = if (isBusy) {
            lastLaunchedConfigId?.takeIf { id -> cfg.configurations.any { it.id.value == id } } ?: activeId
        } else {
            null
        }
        return BotFlowSnapshot(
            profileIndex = resolvedIndex,
            profileId = target.id.value,
            profileName = target.name.ifBlank { "#$resolvedIndex" },
            isActive = target.id.value == activeId,
            isRunning = isBusy && target.id.value == runningId,
            tasks = target.tasks.mapIndexed { idx, task ->
                BotTaskItem(
                    oneBasedIndex = idx + 1,
                    instanceId = task.instanceId,
                    taskName = task.taskName,
                    displayName = task.customLabel?.takeIf(String::isNotBlank) ?: task.taskName,
                    enabled = task.enabled,
                    optionSummary = summarizeTaskOptions(task),
                )
            },
        )
    }

    override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return BotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return BotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return BotControlResult.NoProfiles
            if (oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return BotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val target = cfg.configurations[oneBasedProfileIndex - 1]
            configurationStore.update { current ->
                if (current.configurations.any { it.id == target.id }) {
                    current.copy(activeConfigurationId = target.id)
                } else {
                    current
                }
            }
            Timber.i("BotControlPort: switched active profile to #%d (%s)", oneBasedProfileIndex, target.id.value)
            BotControlResult.ProfileSwitched(
                profileName = target.name.ifBlank { "#$oneBasedProfileIndex" },
                oneBasedIndex = oneBasedProfileIndex,
            )
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun setTaskEnabled(
        oneBasedTaskIndex: Int,
        enabled: Boolean,
        oneBasedProfileIndex: Int?,
    ): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return BotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return BotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return BotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return BotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return BotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return BotControlResult.NoTasks(profileName)
            if (oneBasedTaskIndex !in 1..target.tasks.size) {
                return BotControlResult.InvalidTaskIndex(oneBasedTaskIndex, target.tasks.size)
            }
            val targetTask = target.tasks[oneBasedTaskIndex - 1]
            val taskDisplay = targetTask.customLabel?.takeIf(String::isNotBlank) ?: targetTask.taskName
            configurationStore.update { current ->
                current.copy(
                    configurations = current.configurations.map { rc ->
                        if (rc.id != target.id) {
                            rc
                        } else {
                            rc.copy(
                                tasks = rc.tasks.map { t ->
                                    if (t.instanceId == targetTask.instanceId) t.copy(enabled = enabled) else t
                                },
                            )
                        }
                    },
                )
            }
            Timber.i(
                "BotControlPort: setTaskEnabled profile=%s task=#%d enabled=%s",
                target.id.value,
                oneBasedTaskIndex,
                enabled,
            )
            BotControlResult.TaskToggled(
                profileName = profileName,
                taskName = taskDisplay,
                oneBasedTaskIndex = oneBasedTaskIndex,
                enabled = enabled,
            )
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun moveTask(
        fromOneBasedIndex: Int,
        toOneBasedIndex: Int,
        oneBasedProfileIndex: Int?,
    ): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return BotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return BotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return BotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return BotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return BotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return BotControlResult.NoTasks(profileName)
            if (fromOneBasedIndex !in 1..target.tasks.size) {
                return BotControlResult.InvalidTaskIndex(fromOneBasedIndex, target.tasks.size)
            }
            if (toOneBasedIndex !in 1..target.tasks.size) {
                return BotControlResult.InvalidTaskIndex(toOneBasedIndex, target.tasks.size)
            }
            val movedTask = target.tasks[fromOneBasedIndex - 1]
            val taskDisplay = movedTask.customLabel?.takeIf(String::isNotBlank) ?: movedTask.taskName
            if (fromOneBasedIndex != toOneBasedIndex) {
                configurationStore.update { current ->
                    current.copy(
                        configurations = current.configurations.map { rc ->
                            if (rc.id != target.id) {
                                rc
                            } else {
                                val mutable = rc.tasks.toMutableList()
                                val fromIdx = fromOneBasedIndex - 1
                                val toIdx = toOneBasedIndex - 1
                                if (fromIdx in mutable.indices && toIdx in mutable.indices) {
                                    val item = mutable.removeAt(fromIdx)
                                    mutable.add(toIdx, item)
                                }
                                rc.copy(tasks = mutable)
                            }
                        },
                    )
                }
            }
            Timber.i(
                "BotControlPort: moved task profile=%s %d->%d",
                target.id.value,
                fromOneBasedIndex,
                toOneBasedIndex,
            )
            BotControlResult.TaskMoved(
                profileName = profileName,
                taskName = taskDisplay,
                fromIndex = fromOneBasedIndex,
                toIndex = toOneBasedIndex,
            )
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun runSingleTask(
        oneBasedTaskIndex: Int,
        oneBasedProfileIndex: Int?,
    ): BotControlResult {
        if (!controlMutex.tryLock()) {
            return BotControlResult.AlreadyRunning(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return BotControlResult.AlreadyRunning(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return BotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return BotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return BotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return BotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return BotControlResult.NoTasks(profileName)
            if (oneBasedTaskIndex !in 1..target.tasks.size) {
                return BotControlResult.InvalidTaskIndex(oneBasedTaskIndex, target.tasks.size)
            }
            val targetTask = target.tasks[oneBasedTaskIndex - 1]
            val taskDisplay = targetTask.customLabel?.takeIf(String::isNotBlank) ?: targetTask.taskName
            val launchResult = runLauncherProvider().launch(
                trigger = RunTrigger.Overlay,
                configurationId = target.id,
                whenBusy = WhenBusy.Reject,
                range = TaskRange.Only(targetTask.instanceId),
            )
            mapLaunchResult(launchResult) {
                lastLaunchedConfigId = target.id.value
                Timber.i(
                    "BotControlPort: started single task #%d (%s) in profile %s",
                    oneBasedTaskIndex,
                    targetTask.taskName,
                    target.id.value,
                )
                BotControlResult.SingleTaskStarted(
                    profileName = profileName,
                    taskName = taskDisplay,
                    oneBasedTaskIndex = oneBasedTaskIndex,
                )
            }
        } finally {
            controlMutex.unlock()
        }
    }

    private suspend fun mapLaunchResult(
        launchResult: RunLaunchResult,
        onStarted: () -> BotControlResult,
    ): BotControlResult = when (launchResult) {
        RunLaunchResult.Started -> onStarted()
        RunLaunchResult.ProjectNotReady -> BotControlResult.Rejected(
            renderText(uiTextOf(R.string.qqbot_ctrl_err_project_not_ready)),
        )
        RunLaunchResult.NoExecutableTasks -> BotControlResult.Rejected(
            renderText(uiTextOf(R.string.qqbot_ctrl_err_no_tasks)),
        )
        RunLaunchResult.ConfigurationMissing -> BotControlResult.Rejected(
            renderText(uiTextOf(R.string.qqbot_ctrl_err_config_missing)),
        )
        is RunLaunchResult.Invalid -> {
            val detail = launchResult.diagnostics.firstOrNull()?.let { renderText(it.message) }
                ?: renderText(uiTextOf(R.string.qqbot_ctrl_err_invalid_config))
            BotControlResult.Rejected(detail)
        }
        is RunLaunchResult.Rejected -> {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                BotControlResult.AlreadyRunning(currentRunningProfileName())
            } else {
                BotControlResult.Rejected(renderText(launchResult.reason))
            }
        }
        is RunLaunchResult.Blocked -> BotControlResult.Rejected(renderText(launchResult.reason))
        RunLaunchResult.DuplicateRequest -> BotControlResult.AlreadyRunning(currentRunningProfileName())
        RunLaunchResult.QueueTimedOut -> BotControlResult.Rejected(
            renderText(uiTextOf(R.string.qqbot_ctrl_err_busy)),
        )
        is RunLaunchResult.NeedsConfirmation -> BotControlResult.Rejected(
            renderText(launchResult.prompt),
        )
    }

    private fun resolveProfile(
        cfg: UserConfiguration,
        oneBasedProfileIndex: Int?,
    ): Pair<Int, RunConfiguration>? {
        val profiles = cfg.configurations
        if (profiles.isEmpty()) return null
        return if (oneBasedProfileIndex == null) {
            val active = cfg.configuration(cfg.activeConfigurationId) ?: profiles.first()
            val idx = (profiles.indexOfFirst { it.id == active.id }.takeIf { it >= 0 } ?: 0) + 1
            idx to active
        } else {
            if (oneBasedProfileIndex !in 1..profiles.size) return null
            oneBasedProfileIndex to profiles[oneBasedProfileIndex - 1]
        }
    }

    private fun summarizeTaskOptions(task: ConfiguredTask): String {
        if (task.optionValues.isEmpty()) return ""
        val parts = mutableListOf<String>()
        for ((key, value) in task.optionValues) {
            if (parts.size >= 2) break
            val rendered = when (value) {
                is OptionValue.SingleCase -> value.case.takeIf(String::isNotBlank)
                is OptionValue.MultipleCases -> value.cases.take(2).joinToString("/").takeIf(String::isNotBlank)
                is OptionValue.Inputs -> value.values.entries
                    .filter { (k, v) -> k !in value.secretFields && v.isNotBlank() }
                    .take(1)
                    .joinToString(",") { "${it.key}=${it.value.take(16)}" }
                    .takeIf(String::isNotBlank)
            }
            if (rendered != null) {
                parts += "$key=$rendered"
            }
        }
        return parts.joinToString(" | ").take(64)
    }

    private suspend fun currentRunningProfileName(): String? {
        val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull() ?: return null
        val targetId = lastLaunchedConfigId
        val matched = targetId?.let { id -> cfg.configurations.firstOrNull { it.id.value == id } }
            ?: cfg.configuration(cfg.activeConfigurationId)
        return matched?.name?.takeIf(String::isNotBlank)
    }

    private fun RunnerPhase.isActiveBusy(): Boolean =
        this == RunnerPhase.Preparing || this == RunnerPhase.Running || this == RunnerPhase.Stopping
}
