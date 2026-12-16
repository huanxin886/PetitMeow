package com.aliothmoon.maafw.notification.qqbot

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
import com.aliothmoon.maafw.runner.WhenBusy
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.sync.Mutex
import timber.log.Timber

/** 面向多渠道 `/菜单`、`/方案` 展示的有序配置方案条目（1-based 编号）。 */
data class QqBotProfileItem(
    val oneBasedIndex: Int,
    val profileId: String,
    val name: String,
    val isSelected: Boolean,
    val isRunning: Boolean,
    val enabledTaskCount: Int = 0,
    val totalTaskCount: Int = 0,
)

/** 单个任务流中的任务条目（1-based 编号）。 */
data class QqBotTaskItem(
    val oneBasedIndex: Int,
    val instanceId: String,
    val taskName: String,
    val displayName: String,
    val enabled: Boolean,
    val optionSummary: String = "",
)

/** 指定配置方案的任务流完整快照。 */
data class QqBotFlowSnapshot(
    val profileIndex: Int,
    val profileId: String,
    val profileName: String,
    val isActive: Boolean,
    val isRunning: Boolean,
    val tasks: List<QqBotTaskItem>,
)

/** 远程启停与任务流修改指令的结构化执行结果。 */
sealed interface QqBotControlResult {
    data class Started(
        val profileName: String,
        val oneBasedIndex: Int?,
    ) : QqBotControlResult

    data class SingleTaskStarted(
        val profileName: String,
        val taskName: String,
        val oneBasedTaskIndex: Int,
    ) : QqBotControlResult

    data class AlreadyRunning(
        val runningProfileName: String?,
    ) : QqBotControlResult

    data class BusyCannotModify(
        val runningProfileName: String?,
    ) : QqBotControlResult

    data class InvalidIndex(
        val requestedIndex: Int,
        val totalProfiles: Int,
    ) : QqBotControlResult

    data class InvalidTaskIndex(
        val requestedIndex: Int,
        val totalTasks: Int,
    ) : QqBotControlResult

    data object NoProfiles : QqBotControlResult

    data class NoTasks(
        val profileName: String,
    ) : QqBotControlResult

    data class ProfileSwitched(
        val profileName: String,
        val oneBasedIndex: Int,
    ) : QqBotControlResult

    data class TaskToggled(
        val profileName: String,
        val taskName: String,
        val oneBasedTaskIndex: Int,
        val enabled: Boolean,
    ) : QqBotControlResult

    data class TaskMoved(
        val profileName: String,
        val taskName: String,
        val fromIndex: Int,
        val toIndex: Int,
    ) : QqBotControlResult

    data class Rejected(
        val reason: String,
    ) : QqBotControlResult

    data class Stopped(
        val profileName: String?,
        val phaseSummary: String?,
    ) : QqBotControlResult

    data object NotRunning : QqBotControlResult
}

/**
 * 多渠道远程控制解耦端口（QQ Bot / Telegram / Discord / KOOK 共用）。
 *
 * 将指令层与底层 `RunLauncher` / `RunnerPort` / `UserConfigurationStore` 解耦，
 * 便于纯 JVM 单测断言鉴权阻断与零副作用，同时保证生产实现走权威编排管线。
 */
interface QqBotRemoteControlPort {
    suspend fun listProfiles(): List<QqBotProfileItem>
    suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult
    suspend fun stopCurrentRun(): QqBotControlResult
    suspend fun inspectProfileTasks(oneBasedProfileIndex: Int? = null): QqBotFlowSnapshot? = null
    suspend fun switchActiveProfile(oneBasedProfileIndex: Int): QqBotControlResult = QqBotControlResult.NoProfiles
    suspend fun setTaskEnabled(
        oneBasedTaskIndex: Int,
        enabled: Boolean,
        oneBasedProfileIndex: Int? = null,
    ): QqBotControlResult = QqBotControlResult.NoProfiles

    suspend fun moveTask(
        fromOneBasedIndex: Int,
        toOneBasedIndex: Int,
        oneBasedProfileIndex: Int? = null,
    ): QqBotControlResult = QqBotControlResult.NoProfiles

    suspend fun runSingleTask(
        oneBasedTaskIndex: Int,
        oneBasedProfileIndex: Int? = null,
    ): QqBotControlResult = QqBotControlResult.NoProfiles
}

/** 未注入远程控制能力时的安全空实现（供只读测试替身默认使用）。 */
object NoOpQqBotRemoteControlPort : QqBotRemoteControlPort {
    override suspend fun listProfiles(): List<QqBotProfileItem> = emptyList()
    override suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult = QqBotControlResult.NoProfiles
    override suspend fun stopCurrentRun(): QqBotControlResult = QqBotControlResult.NotRunning
}

/**
 * 生产远程控制桥接实现：
 * - 全部启动走权威 [RunLauncher.launch]（`RunTrigger.Overlay` + `WhenBusy.Reject`），
 *   复用全部前置检查、特权服务检查、配置校验与前后台 UI/通知栏/遥测同步，绝不绕过安全门禁；
 * - 使用非阻塞互斥锁 [controlMutex] 防止连续快速点击快捷按钮造成并发重入双发。
 */
class DefaultQqBotRemoteControlPort(
    private val configurationStore: UserConfigurationStore,
    private val runLauncherProvider: () -> RunLauncher,
    private val runnerPort: RunnerPort,
    private val progressAggregator: RunProgressAggregator,
    private val renderText: (UiText) -> String,
) : QqBotRemoteControlPort {

    private val controlMutex = Mutex()

    @Volatile
    private var lastLaunchedConfigId: String? = null

    override suspend fun listProfiles(): List<QqBotProfileItem> {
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
            QqBotProfileItem(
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

    override suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.AlreadyRunning(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return QqBotControlResult.AlreadyRunning(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return QqBotControlResult.NoProfiles
            val profiles = cfg.configurations
            if (profiles.isEmpty()) {
                return QqBotControlResult.NoProfiles
            }

            val resolvedIndex: Int
            val target = if (oneBasedIndex == null) {
                val active = cfg.configuration(cfg.activeConfigurationId) ?: profiles.first()
                resolvedIndex = (profiles.indexOfFirst { it.id == active.id }.takeIf { it >= 0 } ?: 0) + 1
                active
            } else {
                if (oneBasedIndex !in 1..profiles.size) {
                    return QqBotControlResult.InvalidIndex(oneBasedIndex, profiles.size)
                }
                resolvedIndex = oneBasedIndex
                profiles[oneBasedIndex - 1]
            }

            val launchResult = runLauncherProvider().launch(
                trigger = RunTrigger.Overlay,
                configurationId = target.id,
                whenBusy = WhenBusy.Reject,
            )
            when (launchResult) {
                RunLaunchResult.Started -> {
                    lastLaunchedConfigId = target.id.value
                    Timber.i("QqBotRemoteControlPort: started profile #%d (%s)", resolvedIndex, target.id.value)
                    QqBotControlResult.Started(
                        profileName = target.name.ifBlank { "#$resolvedIndex" },
                        oneBasedIndex = resolvedIndex,
                    )
                }

                RunLaunchResult.ProjectNotReady -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_project_not_ready)),
                )

                RunLaunchResult.NoExecutableTasks -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_no_tasks)),
                )

                RunLaunchResult.ConfigurationMissing -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_config_missing)),
                )

                is RunLaunchResult.Invalid -> {
                    val detail = launchResult.diagnostics.firstOrNull()?.let { renderText(it.message) }
                        ?: renderText(uiTextOf(R.string.qqbot_ctrl_err_invalid_config))
                    QqBotControlResult.Rejected(detail)
                }

                is RunLaunchResult.Rejected -> {
                    if (runnerPort.state.value.phase.isActiveBusy()) {
                        QqBotControlResult.AlreadyRunning(currentRunningProfileName())
                    } else {
                        QqBotControlResult.Rejected(renderText(launchResult.reason))
                    }
                }

                is RunLaunchResult.Blocked -> QqBotControlResult.Rejected(renderText(launchResult.reason))

                RunLaunchResult.DuplicateRequest -> QqBotControlResult.AlreadyRunning(currentRunningProfileName())

                RunLaunchResult.QueueTimedOut -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_busy)),
                )

                is RunLaunchResult.NeedsConfirmation -> QqBotControlResult.Rejected(
                    renderText(launchResult.prompt),
                )
            }
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun stopCurrentRun(): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.Rejected(renderText(uiTextOf(R.string.qqbot_ctrl_err_busy)))
        }
        return try {
            val state = runnerPort.state.value
            if (!state.phase.isActiveBusy()) {
                lastLaunchedConfigId = null
                return QqBotControlResult.NotRunning
            }
            val runningName = currentRunningProfileName()
            val progress = progressAggregator.snapshot.value
            val phaseSummary = progress.queueSummary.currentTaskLabel
                ?: progress.queueSummary.currentTaskName
                ?: state.activeExecution?.currentTaskLabel
                ?: state.phase.javaClass.simpleName
            runnerPort.stop()
            Timber.i("QqBotRemoteControlPort: stop dispatched for %s", runningName ?: "active")
            QqBotControlResult.Stopped(
                profileName = runningName,
                phaseSummary = phaseSummary,
            )
        } finally {
            controlMutex.unlock()
        }
    }

    override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): QqBotFlowSnapshot? {
        val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull() ?: return null
        val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex) ?: return null
        val isBusy = runnerPort.state.value.phase.isActiveBusy()
        val activeId = cfg.activeConfigurationId?.value
        val runningId = if (isBusy) {
            lastLaunchedConfigId?.takeIf { id -> cfg.configurations.any { it.id.value == id } } ?: activeId
        } else {
            null
        }
        return QqBotFlowSnapshot(
            profileIndex = resolvedIndex,
            profileId = target.id.value,
            profileName = target.name.ifBlank { "#$resolvedIndex" },
            isActive = target.id.value == activeId,
            isRunning = isBusy && target.id.value == runningId,
            tasks = target.tasks.mapIndexed { idx, task ->
                QqBotTaskItem(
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

    override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return QqBotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return QqBotControlResult.NoProfiles
            if (oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return QqBotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val target = cfg.configurations[oneBasedProfileIndex - 1]
            configurationStore.update { current ->
                if (current.configurations.any { it.id == target.id }) {
                    current.copy(activeConfigurationId = target.id)
                } else {
                    current
                }
            }
            Timber.i("QqBotRemoteControlPort: switched active profile to #%d (%s)", oneBasedProfileIndex, target.id.value)
            QqBotControlResult.ProfileSwitched(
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
    ): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return QqBotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return QqBotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return QqBotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return QqBotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return QqBotControlResult.NoTasks(profileName)
            if (oneBasedTaskIndex !in 1..target.tasks.size) {
                return QqBotControlResult.InvalidTaskIndex(oneBasedTaskIndex, target.tasks.size)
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
                "QqBotRemoteControlPort: setTaskEnabled profile=%s task=#%d enabled=%s",
                target.id.value,
                oneBasedTaskIndex,
                enabled,
            )
            QqBotControlResult.TaskToggled(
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
    ): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return QqBotControlResult.BusyCannotModify(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return QqBotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return QqBotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return QqBotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return QqBotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return QqBotControlResult.NoTasks(profileName)
            if (fromOneBasedIndex !in 1..target.tasks.size) {
                return QqBotControlResult.InvalidTaskIndex(fromOneBasedIndex, target.tasks.size)
            }
            if (toOneBasedIndex !in 1..target.tasks.size) {
                return QqBotControlResult.InvalidTaskIndex(toOneBasedIndex, target.tasks.size)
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
                "QqBotRemoteControlPort: moved task profile=%s %d->%d",
                target.id.value,
                fromOneBasedIndex,
                toOneBasedIndex,
            )
            QqBotControlResult.TaskMoved(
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
    ): QqBotControlResult {
        if (!controlMutex.tryLock()) {
            return QqBotControlResult.AlreadyRunning(currentRunningProfileName())
        }
        return try {
            if (runnerPort.state.value.phase.isActiveBusy()) {
                return QqBotControlResult.AlreadyRunning(currentRunningProfileName())
            }
            val cfg = runCatching { configurationStore.data.firstOrNull() }.getOrNull()
                ?: return QqBotControlResult.NoProfiles
            if (cfg.configurations.isEmpty()) return QqBotControlResult.NoProfiles
            if (oneBasedProfileIndex != null && oneBasedProfileIndex !in 1..cfg.configurations.size) {
                return QqBotControlResult.InvalidIndex(oneBasedProfileIndex, cfg.configurations.size)
            }
            val (resolvedIndex, target) = resolveProfile(cfg, oneBasedProfileIndex)
                ?: return QqBotControlResult.NoProfiles
            val profileName = target.name.ifBlank { "#$resolvedIndex" }
            if (target.tasks.isEmpty()) return QqBotControlResult.NoTasks(profileName)
            if (oneBasedTaskIndex !in 1..target.tasks.size) {
                return QqBotControlResult.InvalidTaskIndex(oneBasedTaskIndex, target.tasks.size)
            }
            val targetTask = target.tasks[oneBasedTaskIndex - 1]
            val taskDisplay = targetTask.customLabel?.takeIf(String::isNotBlank) ?: targetTask.taskName
            val launchResult = runLauncherProvider().launch(
                trigger = RunTrigger.Overlay,
                configurationId = target.id,
                whenBusy = WhenBusy.Reject,
                onlyInstanceId = targetTask.instanceId,
            )
            when (launchResult) {
                RunLaunchResult.Started -> {
                    lastLaunchedConfigId = target.id.value
                    Timber.i(
                        "QqBotRemoteControlPort: started single task #%d (%s) in profile %s",
                        oneBasedTaskIndex,
                        targetTask.taskName,
                        target.id.value,
                    )
                    QqBotControlResult.SingleTaskStarted(
                        profileName = profileName,
                        taskName = taskDisplay,
                        oneBasedTaskIndex = oneBasedTaskIndex,
                    )
                }

                RunLaunchResult.ProjectNotReady -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_project_not_ready)),
                )

                RunLaunchResult.NoExecutableTasks -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_no_tasks)),
                )

                RunLaunchResult.ConfigurationMissing -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_config_missing)),
                )

                is RunLaunchResult.Invalid -> {
                    val detail = launchResult.diagnostics.firstOrNull()?.let { renderText(it.message) }
                        ?: renderText(uiTextOf(R.string.qqbot_ctrl_err_invalid_config))
                    QqBotControlResult.Rejected(detail)
                }

                is RunLaunchResult.Rejected -> {
                    if (runnerPort.state.value.phase.isActiveBusy()) {
                        QqBotControlResult.AlreadyRunning(currentRunningProfileName())
                    } else {
                        QqBotControlResult.Rejected(renderText(launchResult.reason))
                    }
                }

                is RunLaunchResult.Blocked -> QqBotControlResult.Rejected(renderText(launchResult.reason))

                RunLaunchResult.DuplicateRequest -> QqBotControlResult.AlreadyRunning(currentRunningProfileName())

                RunLaunchResult.QueueTimedOut -> QqBotControlResult.Rejected(
                    renderText(uiTextOf(R.string.qqbot_ctrl_err_busy)),
                )

                is RunLaunchResult.NeedsConfirmation -> QqBotControlResult.Rejected(
                    renderText(launchResult.prompt),
                )
            }
        } finally {
            controlMutex.unlock()
        }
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
