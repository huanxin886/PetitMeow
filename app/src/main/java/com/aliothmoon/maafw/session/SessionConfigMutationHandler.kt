package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.passwordFields
import com.aliothmoon.maafw.config.withSecretFields
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskLoopGrouping
import com.aliothmoon.maafw.domain.TaskQueueDragSource
import com.aliothmoon.maafw.domain.TaskQueueDropSlot
import com.aliothmoon.maafw.domain.duplicate
import com.aliothmoon.maafw.domain.duplicateTask
import com.aliothmoon.maafw.domain.renameTask
import com.aliothmoon.maafw.domain.requiresExperimentalGuardrail
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.DisplayResolutionConfigState
import com.aliothmoon.maafw.runner.DisplayResolutionResolver
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.settings.AppSettingsGateway
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.first
import timber.log.Timber

/**
 * 承接配置、任务、模板、选项加密标记、实验任务护栏与资源选择联动相关的写 Intent，
 * 由调用方在串行 Intent 通道与运行期写锁保护下调用，确保配置落盘不交错。
 */
internal class SessionConfigMutationHandler(
    private val projectRepository: ProjectRepository,
    private val configurationStore: UserConfigurationStore,
    private val appSettings: AppSettingsGateway,
    private val acknowledgedExperimentalTasks: StateFlow<Set<String>>,
    private val staleResourceNotice: MutableStateFlow<Diagnostic?>,
    private val emitEffect: (SessionEffect) -> Unit,
) {
    suspend fun handle(intent: SessionIntent) {
        when (intent) {
            is SessionIntent.CreateConfiguration ->
                appendAndActivate(RunConfiguration(ConfigurationResolver.newConfigurationId(), intent.name))

            is SessionIntent.CreateFromTemplate -> handleCreateFromTemplate(intent)

            is SessionIntent.SelectConfiguration -> {
                configurationStore.update { config ->
                    if (config.configurations.any { it.id == intent.id }) {
                        config.copy(activeConfigurationId = intent.id)
                    } else {
                        config
                    }
                }
            }

            is SessionIntent.DuplicateConfiguration -> {
                configurationStore.update { config ->
                    val source = config.configuration(intent.id) ?: return@update config
                    val duplicated = source.duplicate(
                        id = ConfigurationResolver.newConfigurationId(),
                        name = intent.name,
                    )
                    config.copy(
                        configurations = config.configurations + duplicated,
                        activeConfigurationId = duplicated.id,
                    )
                }
            }

            is SessionIntent.RenameConfiguration ->
                mutateConfiguration(intent.id) { it.copy(name = intent.name) }

            is SessionIntent.UpdateConfiguration -> {
                val limit = RunDurationLimit.normalizeOrNull(intent.runDurationLimitMinutes)
                mutateConfiguration(intent.id) {
                    it.copy(name = intent.name, runDurationLimitMinutes = limit)
                }
            }

            is SessionIntent.DeleteConfiguration -> {
                configurationStore.update { config ->
                    val remaining = config.configurations.filterNot { it.id == intent.id }
                    config.copy(
                        configurations = remaining,
                        activeConfigurationId = if (config.activeConfigurationId == intent.id) {
                            remaining.firstOrNull()?.id
                        } else {
                            config.activeConfigurationId
                        },
                    )
                }
            }

            is SessionIntent.ConfirmAddTasks -> handleConfirmAddTasks(intent)

            is SessionIntent.RemoveTask -> {
                mutateConfiguration(intent.configurationId) { configuration ->
                    configuration.copy(
                        tasks = configuration.tasks.filterNot { it.instanceId == intent.taskInstanceId },
                    )
                }
            }

            is SessionIntent.DuplicateTask -> {
                mutateConfiguration(intent.configurationId) {
                    it.duplicateTask(intent.taskInstanceId, intent.customLabel)
                }
            }

            is SessionIntent.RenameTask -> {
                mutateConfiguration(intent.configurationId) {
                    it.renameTask(intent.taskInstanceId, intent.customLabel)
                }
            }

            is SessionIntent.ToggleTask -> {
                mutateTask(intent.configurationId, intent.taskInstanceId) {
                    if (intent.enabled && (!isTaskSupported(it.taskName) || isBlockedByExperimentalGuardrail(it.taskName))) {
                        if (intent.enabled && isTaskSupported(it.taskName)) {
                            Timber.w("Blocked enabling unacknowledged experimental task: %s", it.taskName)
                        }
                        it
                    } else {
                        it.copy(enabled = intent.enabled)
                    }
                }
            }

            is SessionIntent.MoveTask -> {
                mutateConfiguration(intent.configurationId) { configuration ->
                    val fromIndex = configuration.tasks.indexOfFirst { it.instanceId == intent.taskInstanceId }
                    if (fromIndex < 0) return@mutateConfiguration configuration
                    val toIndex = intent.targetIndex.coerceIn(0, configuration.tasks.lastIndex)
                    val nextTasks = TaskLoopGrouping.moveLoopRows(configuration.tasks, fromIndex, toIndex)
                    if (nextTasks === configuration.tasks) configuration else configuration.copy(tasks = nextTasks)
                }
            }

            is SessionIntent.SetTaskLoop -> {
                mutateConfiguration(intent.configurationId) { configuration ->
                    val nextTasks = TaskLoopGrouping.setLoop(
                        tasks = configuration.tasks,
                        memberInstanceIds = intent.memberInstanceIds,
                        loopId = intent.loopId,
                        rounds = intent.rounds,
                    )
                    if (nextTasks === configuration.tasks) configuration else configuration.copy(tasks = nextTasks)
                }
            }

            is SessionIntent.DropTaskInQueue -> {
                mutateConfiguration(intent.configurationId) { configuration ->
                    val nextTasks = TaskLoopGrouping.dropInQueue(
                        tasks = configuration.tasks,
                        source = TaskQueueDragSource.SingleTask(intent.taskInstanceId),
                        slot = TaskQueueDropSlot(index = intent.targetIndex, loop = intent.targetLoop),
                    )
                    if (nextTasks === configuration.tasks) configuration else configuration.copy(tasks = nextTasks)
                }
            }

            is SessionIntent.DropLoopGroupInQueue -> {
                mutateConfiguration(intent.configurationId) { configuration ->
                    val nextTasks = TaskLoopGrouping.dropInQueue(
                        tasks = configuration.tasks,
                        source = TaskQueueDragSource.LoopGroup(intent.loopId),
                        slot = TaskQueueDropSlot(index = intent.targetIndex, loop = null),
                    )
                    if (nextTasks === configuration.tasks) configuration else configuration.copy(tasks = nextTasks)
                }
            }

            is SessionIntent.SetTaskOption -> handleSetTaskOption(intent)

            is SessionIntent.SetGlobalOption -> {
                val value = intent.value.secured(intent.optionName)
                configurationStore.update {
                    it.copy(globalOptionValues = it.globalOptionValues + (intent.optionName to value))
                }
            }

            is SessionIntent.SetResourceOption -> {
                val known = (projectRepository.state.value as? ProjectState.Ready)
                    ?.definition?.resources?.any { it.name == intent.resourceName } == true
                if (!known) return
                val value = intent.value.secured(intent.optionName)
                configurationStore.update { config ->
                    val current = config.resourceOptionValues[intent.resourceName].orEmpty()
                    config.copy(
                        resourceOptionValues = config.resourceOptionValues +
                            (intent.resourceName to (current + (intent.optionName to value))),
                    )
                }
            }

            is SessionIntent.SetControllerOption -> {
                val known = (projectRepository.state.value as? ProjectState.Ready)
                    ?.definition?.controllers?.any { it.name == intent.controllerName } == true
                if (!known) return
                val value = intent.value.secured(intent.optionName)
                configurationStore.update { config ->
                    val current = config.controllerOptionValues[intent.controllerName].orEmpty()
                    config.copy(
                        controllerOptionValues = config.controllerOptionValues +
                            (intent.controllerName to (current + (intent.optionName to value))),
                    )
                }
            }

            is SessionIntent.SelectResource -> handleSelectResource(intent.resourceName)

            is SessionIntent.SelectController ->
                configurationStore.update { it.copy(activeControllerName = intent.controllerName) }

            else -> Timber.w("Unexpected non-config intent routed to SessionConfigMutationHandler: %s", intent)
        }
    }

    private suspend fun handleCreateFromTemplate(intent: SessionIntent.CreateFromTemplate) {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition
        val config = configurationStore.data.first()
        val controller = definition?.controller(config.activeControllerName)
        val template = definition?.templates?.firstOrNull { it.name == intent.templateName }
        if (template != null && controller != null && !template.runsOn(controller)) {
            return
        }
        val created = definition?.let {
            ConfigurationResolver.createFromTemplate(
                definition = it,
                templateName = intent.templateName,
                configurationName = intent.configurationName,
                taskNames = intent.taskNames,
                rememberedTaskOptions = config.rememberedTaskOptions,
            )
        }
        if (created == null) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_template_not_found, intent.templateName)))
        } else {
            appendAndActivate(created)
        }
    }

    private suspend fun handleConfirmAddTasks(intent: SessionIntent.ConfirmAddTasks) {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition
        val allowedTaskNames = intent.orderedTaskNames.filter { taskName ->
            if (!isTaskSupported(taskName)) return@filter false
            if (isBlockedByExperimentalGuardrail(taskName, definition)) {
                Timber.w("Blocked adding unacknowledged experimental task: %s", taskName)
                return@filter false
            }
            true
        }
        if (allowedTaskNames.isEmpty()) return
        configurationStore.update { config ->
            val added = allowedTaskNames.map { taskName ->
                // 新建/重加任务统一走 initialOptionsForNewTask，隔离历史 CoastalFish_PatrolOnly=off 污染，同时不改动既有旧实例。
                val initialOptions = if (definition != null) {
                    ConfigurationResolver.initialOptionsForNewTask(
                        definition = definition,
                        taskName = taskName,
                        rememberedTaskOptions = config.rememberedTaskOptions,
                    )
                } else {
                    config.rememberedTaskOptions[taskName].orEmpty()
                }
                ConfiguredTask(
                    taskName = taskName,
                    optionValues = initialOptions,
                )
            }
            config.copy(
                configurations = config.configurations.map { rc ->
                    if (rc.id != intent.configurationId) {
                        rc
                    } else {
                        val nextTasks = TaskLoopGrouping.insertTasks(rc.tasks, added, intent.targetLoop)
                        if (nextTasks === rc.tasks) rc else rc.copy(tasks = nextTasks)
                    }
                },
            )
        }
    }

    private suspend fun handleSetTaskOption(intent: SessionIntent.SetTaskOption) {
        val value = intent.value.secured(intent.optionName)
        configurationStore.update { config ->
            var rememberedOwnerTaskName: String? = null
            var rememberedMergedOptions: Map<String, OptionValue>? = null
            val nextConfigs = config.configurations.map { rc ->
                if (rc.id != intent.configurationId) {
                    rc
                } else {
                    rc.copy(
                        tasks = rc.tasks.map { task ->
                            if (task.instanceId == intent.taskInstanceId) {
                                val nextOptions = task.optionValues + (intent.optionName to value)
                                rememberedOwnerTaskName = task.taskName
                                rememberedMergedOptions = nextOptions
                                task.copy(optionValues = nextOptions)
                            } else {
                                task
                            }
                        },
                    )
                }
            }
            val ownerName = rememberedOwnerTaskName
            val mergedOpts = rememberedMergedOptions
            val nextRemembered = if (ownerName != null && mergedOpts != null) {
                val prev = config.rememberedTaskOptions[ownerName].orEmpty()
                config.rememberedTaskOptions + (ownerName to (prev + mergedOpts))
            } else {
                config.rememberedTaskOptions
            }
            config.copy(
                configurations = nextConfigs,
                rememberedTaskOptions = nextRemembered,
            )
        }
    }

    private suspend fun handleSelectResource(resourceName: String) {
        configurationStore.update { it.copy(activeResourceName = resourceName) }
        // 经 DisplayResolutionResolver 统一仲裁：MANUAL_FIXED 下禁止静默覆盖手动分辨率档位，
        // 仅 FOLLOW_RESOURCE 模式才联动 1080P/720P 资源基准。
        val resDef = (projectRepository.state.value as? ProjectState.Ready)
            ?.definition?.resources?.find { it.name == resourceName }
        val currentState = DisplayResolutionConfigState(
            policy = appSettings.resolutionPolicy.value,
            selected = appSettings.resolutionPreset.value,
            lastVerified = appSettings.lastVerifiedResolutionPreset.value,
        )
        val outcome = DisplayResolutionResolver.onResourceSelected(
            state = currentState,
            resourceName = resourceName,
            resourcePaths = resDef?.paths.orEmpty(),
            availablePresets = ResolutionPresets.available,
        )
        if (outcome.state.selected.id != currentState.selected.id) {
            appSettings.setResolutionPreset(outcome.state.selected)
        }
        // 用户自己选过了，「已回退到 X」那句不再成立
        staleResourceNotice.value = null
    }

    /** 写入口当场补 password 标记：等加载时的迁移去补的话，这一笔会先以明文落一次盘 */
    private fun OptionValue.secured(optionName: String): OptionValue {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition ?: return this
        return withSecretFields(definition.passwordFields()[optionName])
    }

    /** Android 上跑不了的任务不让加、不让勾；UI 已锁住，这里兜住所有入口 */
    private fun isTaskSupported(taskName: String): Boolean {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition ?: return true
        val task = definition.task(taskName) ?: return true
        return ConfigurationResolver.isControllerSupported(definition, task)
    }

    /**
     * 下沉至 ViewModel 层的实验任务防御性护栏：确保快捷入口或任意非 UI 路径在添加/开启
     * `"experimental"` 任务时不会绕过 [requiresExperimentalGuardrail] 确认机制；
     * 既有老配置中已启用的实验任务或取消勾选不受影响。
     */
    private fun isBlockedByExperimentalGuardrail(
        taskName: String,
        definition: ProjectDefinition? = (projectRepository.state.value as? ProjectState.Ready)?.definition,
    ): Boolean {
        val maturity = definition?.tasks?.firstOrNull { it.name == taskName }?.maturity ?: return false
        return requiresExperimentalGuardrail(
            maturity = maturity,
            enabling = true,
            experimentalTasksEnabled = appSettings.experimentalTasksEnabled.value,
            acknowledgedInSession = taskName in acknowledgedExperimentalTasks.value,
        )
    }

    private suspend fun appendAndActivate(configuration: RunConfiguration) {
        configurationStore.update { config ->
            config.copy(
                configurations = config.configurations + configuration,
                activeConfigurationId = configuration.id,
            )
        }
    }

    private suspend fun mutateConfiguration(
        id: RunConfigurationId,
        transform: (RunConfiguration) -> RunConfiguration,
    ) {
        configurationStore.update { config ->
            config.copy(
                configurations = config.configurations.map {
                    if (it.id == id) transform(it) else it
                },
            )
        }
    }

    private suspend fun mutateTask(
        configurationId: RunConfigurationId,
        taskInstanceId: String,
        transform: (ConfiguredTask) -> ConfiguredTask,
    ) {
        mutateConfiguration(configurationId) { configuration ->
            configuration.copy(
                tasks = configuration.tasks.map {
                    if (it.instanceId == taskInstanceId) transform(it) else it
                },
            )
        }
    }
}
