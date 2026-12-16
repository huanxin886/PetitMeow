package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.UserConfigurationStore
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

/** 面向 QQ Bot `/菜单` 展示的有序配置方案条目（1-based 编号）。 */
data class QqBotProfileItem(
    val oneBasedIndex: Int,
    val profileId: String,
    val name: String,
    val isSelected: Boolean,
    val isRunning: Boolean,
)

/** QQ Bot 远程启停指令的结构化执行结果。 */
sealed interface QqBotControlResult {
    data class Started(
        val profileName: String,
        val oneBasedIndex: Int?,
    ) : QqBotControlResult

    data class AlreadyRunning(
        val runningProfileName: String?,
    ) : QqBotControlResult

    data class InvalidIndex(
        val requestedIndex: Int,
        val totalProfiles: Int,
    ) : QqBotControlResult

    data object NoProfiles : QqBotControlResult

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
 * QQ 官方 Bot 远程控制解耦端口。
 *
 * 将指令层与底层 `RunLauncher` / `RunnerPort` / `UserConfigurationStore` 解耦，
 * 便于纯 JVM 单测断言鉴权阻断与零副作用，同时保证生产实现走权威编排管线。
 */
interface QqBotRemoteControlPort {
    suspend fun listProfiles(): List<QqBotProfileItem>
    suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult
    suspend fun stopCurrentRun(): QqBotControlResult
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
