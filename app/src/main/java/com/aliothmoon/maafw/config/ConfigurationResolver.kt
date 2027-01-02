package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.Diagnostic.Companion.warning
import com.aliothmoon.maafw.domain.DiagnosticMessages
import com.aliothmoon.maafw.domain.InputFieldState
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionCaseState
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResolvedConfigurationTemplate
import com.aliothmoon.maafw.domain.ResolvedConfiguredTask
import com.aliothmoon.maafw.domain.ResolvedController
import com.aliothmoon.maafw.domain.ResolvedEnvironment
import com.aliothmoon.maafw.domain.ResolvedProjectSession
import com.aliothmoon.maafw.domain.ResolvedResource
import com.aliothmoon.maafw.domain.OptionSectionState
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskCatalogGroup
import com.aliothmoon.maafw.domain.TaskCatalogItem
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.UnavailableReasons
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.runner.RunDurationLimit
import java.util.UUID

/** 定义 × 用户状态投影；纯函数，effectiveEnabled/applicable 不写回 DataStore */
object ConfigurationResolver {

    private const val MAX_OPTION_DEPTH = 8

    /**
     * 安全/模式锁与默认巡逻跑步设置禁止从历史 `rememberedTaskOptions` 跨实例继承：
     * 防止旧用户方案里残留的 `CoastalFish_PatrolOnly=off` / `CoastalFish_ContinuousSprint=off`
     * 污染新建验收方案、预设创建或重新添加的任务，同时绝不覆写已保存旧方案中的原始选择。
     */
    const val OPTION_COASTAL_PATROL_ONLY = "CoastalFish_PatrolOnly"
    const val OPTION_COASTAL_MAP_NAV_TO_START = "CoastalFish_MapNavToStart"
    const val OPTION_COASTAL_CONTINUOUS_SPRINT = "CoastalFish_ContinuousSprint"
    const val SPRINT_CASE_SMART = "smart"
    const val SPRINT_CASE_ALWAYS = "always"
    const val SPRINT_CASE_OFF = "off"
    val INIT_START_POINT_OPTIONS: Set<String> = setOf(
        "CoastalFish_InitStartPoint",
        "RiverFish_InitStartPoint",
        "PondFish_InitStartPoint",
        "CoastalPickup_InitStartPoint",
        "Wood_InitStartPoint",
        "Flower_InitStartPoint",
    )
    val NON_INHERITED_REMEMBERED_OPTIONS: Set<String> = setOf(
        OPTION_COASTAL_PATROL_ONLY,
        OPTION_COASTAL_CONTINUOUS_SPRINT,
    ) + INIT_START_POINT_OPTIONS

    /**
     * 受保护的路线与检测器控制选项（按任务 entry 索引）：
     * 严禁在自动清理时静默删除失效值并回落默认路线，必须原样保留供 [RunPlanBuilder] 显式报错拦截，
     * 防止旧路线被静默回退为全部砍伐、错误材质或错误检测后端。
     */
    fun protectedRouteControlsForEntry(taskEntry: String): List<Pair<String, String>> = when (taskEntry) {
        "PetitAutoWoodcutting" -> listOf(
            "Wood_RouteStyle" to "route_style",
        )
        "PetitInlandLakeFishing" -> listOf(
            "PondFish_RouteMaterial" to "route_material",
            "PondFish_LineModel" to "line_model",
        )
        else -> emptyList()
    }

    private val ALL_PROTECTED_ROUTE_OPTION_NAMES: Set<String> = setOf(
        "Wood_RouteStyle",
        "PondFish_RouteMaterial",
        "PondFish_LineModel",
    )

    fun resolve(definition: ProjectDefinition, config: UserConfiguration): ResolvedProjectSession {
        val diagnostics = mutableListOf<Diagnostic>()

        val controller = definition.controller(config.activeControllerName)
        if (config.activeControllerName != null && controller.name != config.activeControllerName) {
            diagnostics += warning(
                "controller",
                DiagnosticMessages.controllerSelectionMissing(
                    selected = config.activeControllerName,
                    fallback = controller.label,
                ),
            )
        }

        val availableResources = definition.resourcesFor(controller)
        val staleResource = staleResourceSelection(definition, config)
        if (staleResource != null) diagnostics += staleResource
        // 存的 resource 仍在 PI 里但不支持当前 controller：不判失效，当前轮回退首项，切回原 controller 照常恢复
        val activeResource = availableResources.firstOrNull { it.name == config.activeResourceName }
            ?: availableResources.firstOrNull()
        val resourceName = activeResource?.name

        val environment = ResolvedEnvironment(
            controller = ResolvedController(controller.name, controller.label),
            resource = activeResource?.let { ResolvedResource(it.name, it.label, it.icon) },
            resourceCandidates = availableResources.map {
                ResolvedResource(it.name, it.label, it.icon)
            },
            controllerCandidates = definition.controllers.map { ResolvedController(it.name, it.label) },
        )
        val configurationList = config.configurations.map { runConfiguration ->
            resolveConfiguration(definition, runConfiguration, controller, resourceName, config, diagnostics)
        }
        val activeConfiguration = configurationList.firstOrNull { it.isActive }
        if (config.activeConfigurationId != null && activeConfiguration == null) {
            diagnostics += warning("configuration", DiagnosticMessages.activeConfigurationMissing())
        }

        val globalOptions = buildOptionEditors(
            definition = definition,
            optionNames = definition.globalOptionNames,
            values = config.globalOptionValues,
            controller = controller,
            resourceName = resourceName,
        )
        return ResolvedProjectSession(
            configurationList = configurationList,
            activeConfiguration = activeConfiguration,
            taskCatalog = buildTaskCatalog(definition, controller, resourceName),
            globalOptions = globalOptions,
            settingSections = buildSettingSections(definition, globalOptions),
            resourceOptions = buildOptionEditors(
                definition = definition,
                optionNames = activeResource?.optionNames.orEmpty(),
                values = resourceName?.let { config.resourceOptionValues[it] }.orEmpty(),
                controller = controller,
                resourceName = resourceName,
            ),
            controllerOptions = buildOptionEditors(
                definition = definition,
                optionNames = controller.optionNames,
                values = config.controllerOptionValues[controller.name].orEmpty(),
                controller = controller,
                resourceName = resourceName,
            ),
            templates = buildTemplates(definition, controller),
            environment = environment,
            diagnostics = diagnostics,
        )
    }

    /**
     * 存的 resource 名在当前 PI 里已不存在时的那条警告，没失效为 null
     *
     * resolve 与 SessionViewModel 的写回共用这一处：写回之后 resolve 不再报，
     * 本进程内的提示靠 VM 留的这份副本，两边文案不能各写各的
     */
    fun staleResourceSelection(definition: ProjectDefinition, config: UserConfiguration): Diagnostic? {
        val selected = config.activeResourceName ?: return null
        if (definition.resources.any { it.name == selected }) return null
        val controller = definition.controller(config.activeControllerName)
        val fallback = definition.resourcesFor(controller).firstOrNull()?.name
        return warning("resource", DiagnosticMessages.resourceSelectionMissing(selected, fallback))
    }

    /** 每个适用当前 controller 的 preset 一份配置；无适用 preset 则空列表 */
    fun initialize(definition: ProjectDefinition, config: UserConfiguration): UserConfiguration {
        val controller = definition.controller(config.activeControllerName)
        // 与「从模板创建」同路径，避免两条入口语义漂移
        val configurations = definition.templates
            .filter { it.runsOn(controller) }
            .mapNotNull { createFromTemplate(definition, it.name, rememberedTaskOptions = config.rememberedTaskOptions) }
        val availableResources = definition.resourcesFor(controller)
        val activeResource = config.activeResourceName
            ?.takeIf { name -> availableResources.any { it.name == name } }
            ?: availableResources.firstOrNull()?.name
        return config.copy(
            initialized = true,
            configurations = configurations,
            activeConfigurationId = configurations.firstOrNull()?.id,
            activeResourceName = activeResource,
        )
    }

    /**
     * 计算新建/重加任务实例的初始选项：
     * 1. 剥离 [NON_INHERITED_REMEMBERED_OPTIONS] 的历史记忆，防止旧 `off` 污染新实例；
     * 2. 对任务声明的此类安全锁选项显式写入 PI `defaultCase`（如 `CoastalFish_PatrolOnly=on`），
     *    确保存盘重启后值仍显式锁定；
     * 3. 最后叠加模板显式声明的 [explicitOptions]，保证预设显式值最高优先级。
     */
    fun initialOptionsForNewTask(
        definition: ProjectDefinition,
        taskName: String,
        rememberedTaskOptions: Map<String, Map<String, OptionValue>> = emptyMap(),
        explicitOptions: Map<String, OptionValue> = emptyMap(),
    ): Map<String, OptionValue> {
        val sanitizedRemembered = rememberedTaskOptions[taskName]
            .orEmpty()
            .filterKeys { it !in NON_INHERITED_REMEMBERED_OPTIONS }
        val explicitDefaults = buildMap<String, OptionValue> {
            val task = definition.task(taskName) ?: return@buildMap
            for (optionName in task.optionNames) {
                if (optionName !in NON_INHERITED_REMEMBERED_OPTIONS || optionName in explicitOptions) continue
                val choice = definition.options[optionName] as? OptionDefinition.Choice ?: continue
                val defaultCase = choice.defaultCase?.takeIf(String::isNotBlank) ?: continue
                put(optionName, OptionValue.SingleCase(defaultCase))
            }
        }
        return sanitizedRemembered + explicitDefaults + explicitOptions
    }

    /**
     * 创建瞬间复制模板，不保存模板引用
     * configurationName 空白/null 沿用 label；taskNames null = 全部，非 null 按声明序过滤
     */
    fun createFromTemplate(
        definition: ProjectDefinition,
        templateName: String,
        configurationName: String? = null,
        taskNames: List<String>? = null,
        rememberedTaskOptions: Map<String, Map<String, OptionValue>> = emptyMap(),
    ): RunConfiguration? {
        val template = definition.templates.firstOrNull { it.name == templateName } ?: return null
        val included = taskNames?.toSet()
        return RunConfiguration(
            id = newConfigurationId(),
            name = configurationName?.takeIf { it.isNotBlank() } ?: template.label,
            presetName = template.name,
            tasks = template.distinctTasks
                .filter { included == null || it.taskName in included }
                .map {
                    // Android 跑不了的任务照样收进来（与模板一致），但默认不勾
                    val supported = definition.task(it.taskName)
                        ?.let { task -> isControllerSupported(definition, task) } ?: true
                    val mergedOptions = initialOptionsForNewTask(
                        definition = definition,
                        taskName = it.taskName,
                        rememberedTaskOptions = rememberedTaskOptions,
                        explicitOptions = it.optionValues,
                    )
                    ConfiguredTask(it.taskName, it.enabled && supported, mergedOptions)
                },
        )
    }

    fun newConfigurationId(): RunConfigurationId = RunConfigurationId(UUID.randomUUID().toString())

    private fun resolveConfiguration(
        definition: ProjectDefinition,
        runConfiguration: RunConfiguration,
        controller: ControllerDefinition,
        resourceName: String?,
        config: UserConfiguration,
        diagnostics: MutableList<Diagnostic>,
    ): ResolvedRunConfiguration {
        // 非激活配置只有名字与任务数会被显示（ConfigurationSheet 的 ConfigRowCard），
        // 给它们递归物化整棵 option 编辑器树是纯浪费——而每次勾一个任务都要重算一遍
        val isActive = runConfiguration.id == config.activeConfigurationId
        val tasks = runConfiguration.tasks.map { configured ->
            val taskDefinition = definition.task(configured.taskName)
            if (taskDefinition == null) {
                diagnostics += warning(
                    "configuration:${runConfiguration.name}",
                    DiagnosticMessages.configuredTaskMissing(configured.taskName),
                )
                ResolvedConfiguredTask(
                    instanceId = configured.instanceId,
                    taskName = configured.taskName,
                    label = configured.customLabel ?: configured.taskName,
                    description = null,
                    enabled = configured.enabled,
                    applicable = false,
                    missingDefinition = true,
                    unavailableReason = UnavailableReasons.missingDefinition(),
                    options = emptyList(),
                    loop = configured.loop,
                )
            } else {
                val applicability = checkApplicability(definition, taskDefinition, controller, resourceName)
                ResolvedConfiguredTask(
                    instanceId = configured.instanceId,
                    taskName = configured.taskName,
                    label = configured.customLabel ?: taskDefinition.label,
                    description = taskDefinition.description,
                    enabled = configured.enabled,
                    applicable = applicability == null,
                    missingDefinition = false,
                    unavailableReason = applicability,
                    options = if (isActive) {
                        buildOptionEditors(
                            definition = definition,
                            optionNames = taskDefinition.optionNames,
                            values = configured.optionValues,
                            controller = controller,
                            resourceName = resourceName,
                        )
                    } else {
                        emptyList()
                    },
                    icon = taskDefinition.icon,
                    maturity = taskDefinition.maturity,
                    loop = configured.loop,
                )
            }
        }
        return ResolvedRunConfiguration(
            id = runConfiguration.id,
            name = runConfiguration.name,
            isActive = isActive,
            tasks = tasks,
            runDurationLimitMinutes = RunDurationLimit.normalizeOrNull(runConfiguration.runDurationLimitMinutes),
        )
    }

    /** 外壳能驱动的 Adb controller 里有没有一个能跑它；一个都没有就是 Android 上永远跑不了 */
    fun isControllerSupported(definition: ProjectDefinition, task: TaskDefinition): Boolean =
        definition.controllers.any(task::runsOn)

    /** 外壳能驱动的 Adb controller 里有没有一个支持该 preset；一个都没有就不展示 */
    fun isControllerSupported(definition: ProjectDefinition, template: ConfigurationTemplate): Boolean =
        definition.controllers.any(template::runsOn)

    private fun buildTemplates(
        definition: ProjectDefinition,
        controller: ControllerDefinition,
    ): List<ResolvedConfigurationTemplate> = definition.templates
        .filter { isControllerSupported(definition, it) }
        .map { template ->
            val reason = if (template.runsOn(controller)) {
                null
            } else {
                UnavailableReasons.controllerSwitchRequired(
                    definition.controllers.filter(template::runsOn).map { it.label },
                )
            }
            ResolvedConfigurationTemplate(
                template = template,
                applicable = reason == null,
                unavailableReason = reason,
            )
        }

    /** null = 适用；否则给出不适用的原因文案 */
    fun checkApplicability(
        definition: ProjectDefinition,
        task: TaskDefinition,
        controller: ControllerDefinition,
        resourceName: String?,
    ): UiText? {
        if (!task.runsOn(controller)) {
            val candidates = definition.controllers.filter(task::runsOn)
            return if (candidates.isEmpty()) {
                UnavailableReasons.controllerMismatch()
            } else {
                UnavailableReasons.controllerSwitchRequired(candidates.map { it.label })
            }
        }
        val resourceOk = task.resources.isEmpty() ||
            (resourceName != null && task.resources.any { it == resourceName })
        if (!resourceOk) return UnavailableReasons.resourceMismatch(task.resources)
        return null
    }

    private fun buildTaskCatalog(
        definition: ProjectDefinition,
        controller: ControllerDefinition,
        resourceName: String?,
    ): List<TaskCatalogGroup> {
        return definition.groups.map { group ->
            val tasks = definition.tasks.filter { task ->
                if (group.isUngrouped) task.groups.isEmpty()
                else group.name in task.groups
            }.map { task ->
                val reason = checkApplicability(definition, task, controller, resourceName)
                TaskCatalogItem(
                    taskName = task.name,
                    label = task.label,
                    description = task.description,
                    applicable = reason == null,
                    unavailableReason = reason,
                    defaultChecked = task.defaultCheck,
                    icon = task.icon,
                    unsupported = !isControllerSupported(definition, task),
                    maturity = task.maturity,
                )
            }
            TaskCatalogGroup(
                group.name,
                group.label,
                tasks,
                icon = group.icon,
                isUngrouped = group.isUngrouped,
            )
        }.filter { it.tasks.isNotEmpty() }
    }

    /** 只物化 active branch；dormant 留持久层；防 cycle / 过深嵌套 */
    private fun buildOptionEditors(
        definition: ProjectDefinition,
        optionNames: List<String>,
        values: Map<String, OptionValue>,
        controller: ControllerDefinition,
        resourceName: String?,
        depth: Int = 0,
        visited: Set<String> = emptySet(),
    ): List<OptionEditorState> {
        if (depth > MAX_OPTION_DEPTH) return emptyList()
        return optionNames.mapNotNull { name ->
            if (name in visited) return@mapNotNull null
            val option = definition.options[name] ?: return@mapNotNull null
            if (!option.applicability.matches(controller.name, resourceName)) {
                return@mapNotNull null
            }
            buildOptionEditor(definition, option, values, controller, resourceName, depth, visited + name)
        }
    }

    private fun buildOptionEditor(
        definition: ProjectDefinition,
        option: OptionDefinition,
        values: Map<String, OptionValue>,
        controller: ControllerDefinition,
        resourceName: String?,
        depth: Int,
        visited: Set<String>,
    ): OptionEditorState {
        val value = values[option.name]
        return when (option) {
            is OptionDefinition.Choice -> {
                val selected = option.selectedCase(value)?.name
                OptionEditorState(
                    name = option.name,
                    label = option.label,
                    description = option.description,
                    kind = if (option is OptionDefinition.Select) OptionKind.Select else OptionKind.Switch,
                    depth = depth,
                    value = value,
                    cases = buildCaseStates(definition, option.cases, setOfNotNull(selected), values, controller, resourceName, depth, visited),
                    inputs = emptyList(),
                    icon = option.icon,
                )
            }

            is OptionDefinition.Checkbox -> {
                val selected = option.selectedCases(value)
                OptionEditorState(
                    name = option.name,
                    label = option.label,
                    description = option.description,
                    kind = OptionKind.Checkbox,
                    depth = depth,
                    value = value,
                    cases = buildCaseStates(definition, option.cases, selected.toSet(), values, controller, resourceName, depth, visited),
                    inputs = emptyList(),
                    icon = option.icon,
                    minCount = option.minCount,
                    maxCount = option.maxCount,
                )
            }

            is OptionDefinition.Input -> {
                val inputValues = (value as? OptionValue.Inputs)?.values ?: emptyMap()
                OptionEditorState(
                    name = option.name,
                    label = option.label,
                    description = option.description,
                    kind = OptionKind.Input,
                    depth = depth,
                    value = value,
                    cases = emptyList(),
                    inputs = option.fields.map { field ->
                        InputFieldState(
                            name = field.name,
                            label = field.label,
                            pipelineType = field.pipelineType,
                            value = inputValues[field.name] ?: field.default,
                            default = field.default,
                            verify = field.verify,
                            patternMessage = field.patternMessage,
                            description = field.description,
                            password = field.password,
                        )
                    },
                    icon = option.icon,
                )
            }
        }
    }

    /** 分区直接取全局选项的投影：不适用的 option 在那边已被滤掉，这里跟着不出现 */
    private fun buildSettingSections(
        definition: ProjectDefinition,
        globalOptions: List<OptionEditorState>,
    ): List<OptionSectionState> {
        val byName = globalOptions.associateBy { it.name }
        return definition.settingSections.mapNotNull { section ->
            val options = section.optionNames.mapNotNull(byName::get)
            if (options.isEmpty()) return@mapNotNull null
            OptionSectionState(
                name = section.name,
                label = section.label,
                description = section.description,
                icon = section.icon,
                defaultExpand = section.defaultExpand,
                options = options,
            )
        }
    }

    /** 仅活动 case 物化子树 */
    private fun buildCaseStates(
        definition: ProjectDefinition,
        cases: List<OptionCaseDefinition>,
        selected: Set<String>,
        values: Map<String, OptionValue>,
        controller: ControllerDefinition,
        resourceName: String?,
        depth: Int,
        visited: Set<String>,
    ): List<OptionCaseState> = cases.map { case ->
        val active = case.name in selected
        OptionCaseState(
            name = case.name,
            label = case.label,
            description = case.description,
            icon = case.icon,
            active = active,
            children = if (active) {
                buildOptionEditors(definition, case.childOptionNames, values, controller, resourceName, depth + 1, visited)
            } else {
                emptyList()
            },
        )
    }

    /**
     * 清理用户配置中已从当前 [ProjectDefinition] 废弃的选项键与失效 case（纯函数，完全幂等）：
     * 1. 递归收集各作用域（全局 / 资源 / 控制器 / 各任务）可达的全部选项定义（含未激活条件分支下的子选项），
     *    仅移除已不在对应可达集合中的废弃选项键，绝不误删开关暂时关闭时用户预设好的合法子选项、输入值或密码字段；
     * 2. 对 `Choice` 选项：若已存值类型不匹配或 `case` 已不在当前 `option.cases` 中，自动移除该失效条目（回落默认）；
     *    但受保护路线/检测器控制选项（见 [protectedRouteControlsForEntry]）必须原样保留失效值，交由 [RunPlanBuilder] 显式报错，绝不静默回退默认路线；
     *    对 `Checkbox` 选项：自动过滤已失效的 `case`，过滤后不满足数量约束则移除回落默认；
     *    对 `Input` 选项：保留用户输入与密码字段标记，仅剔除类型不匹配的脏值；
     * 3. 若未发生任何变更直接返回原 [config] 引用，调用方可按 `cleaned != config` 严格避免重复写盘。
     */
    fun pruneObsoleteEntries(
        definition: ProjectDefinition,
        config: UserConfiguration,
    ): UserConfiguration {
        val globalAllowed = reachableOptionNames(definition, definition.globalOptionNames)
        val prunedGlobal = pruneOptionMap(definition, config.globalOptionValues, globalAllowed)

        val controllersByName = definition.controllers.associateBy { it.name }
        val prunedControllers = buildMap {
            for ((controllerName, optMap) in config.controllerOptionValues) {
                val controllerDef = controllersByName[controllerName] ?: continue
                val allowed = reachableOptionNames(definition, controllerDef.optionNames)
                val sanitized = pruneOptionMap(definition, optMap, allowed)
                if (sanitized.isNotEmpty()) put(controllerName, sanitized)
            }
        }

        val resourcesByName = definition.resources.associateBy { it.name }
        val prunedResources = buildMap {
            for ((resourceName, optMap) in config.resourceOptionValues) {
                val resourceDef = resourcesByName[resourceName] ?: continue
                val allowed = reachableOptionNames(definition, resourceDef.optionNames)
                val sanitized = pruneOptionMap(definition, optMap, allowed)
                if (sanitized.isNotEmpty()) put(resourceName, sanitized)
            }
        }

        val taskReachableCache = HashMap<String, Set<String>>()
        fun allowedForTask(taskName: String): Set<String>? {
            val taskDef = definition.task(taskName) ?: return null
            return taskReachableCache.getOrPut(taskName) {
                reachableOptionNames(definition, taskDef.optionNames)
            }
        }

        val prunedConfigurations = config.configurations.map { runConfig ->
            val prunedTasks = runConfig.tasks.map { task ->
                val taskDef = definition.task(task.taskName)
                // 任务定义缺失时保留 ConfiguredTask 本身供 UI 提示，但仍按全局 options 集合清理已彻底删除的废弃键
                val allowed = allowedForTask(task.taskName) ?: definition.options.keys
                val preservedInvalidKeys = if (taskDef != null) {
                    protectedRouteControlsForEntry(taskDef.entry).mapTo(HashSet()) { it.first }
                } else {
                    ALL_PROTECTED_ROUTE_OPTION_NAMES
                }
                val sanitized = pruneOptionMap(definition, task.optionValues, allowed, preservedInvalidKeys)
                if (sanitized == task.optionValues) task else task.copy(optionValues = sanitized)
            }
            if (prunedTasks == runConfig.tasks) runConfig else runConfig.copy(tasks = prunedTasks)
        }

        val prunedRemembered = buildMap {
            for ((taskName, optMap) in config.rememberedTaskOptions) {
                val taskDef = definition.task(taskName) ?: continue
                val allowed = allowedForTask(taskName) ?: continue
                val preservedInvalidKeys = protectedRouteControlsForEntry(taskDef.entry).mapTo(HashSet()) { it.first }
                val sanitized = pruneOptionMap(definition, optMap, allowed, preservedInvalidKeys)
                if (sanitized.isNotEmpty()) put(taskName, sanitized)
            }
        }

        val next = config.copy(
            globalOptionValues = prunedGlobal,
            controllerOptionValues = prunedControllers,
            resourceOptionValues = prunedResources,
            configurations = prunedConfigurations,
            rememberedTaskOptions = prunedRemembered,
        )
        return if (next == config) config else next
    }

    /** 遍历根选项及所有 case（含未激活分支）的子选项，防止开关临时关闭时误清用户预设好的子选项。 */
    private fun reachableOptionNames(
        definition: ProjectDefinition,
        rootOptionNames: Iterable<String>,
    ): Set<String> {
        val visited = LinkedHashSet<String>()
        fun visit(name: String, depth: Int) {
            if (depth > MAX_OPTION_DEPTH || !visited.add(name)) return
            val option = definition.options[name] ?: return
            val cases = when (option) {
                is OptionDefinition.Choice -> option.cases
                is OptionDefinition.Checkbox -> option.cases
                is OptionDefinition.Input -> emptyList()
            }
            for (case in cases) {
                for (child in case.childOptionNames) {
                    visit(child, depth + 1)
                }
            }
        }
        for (root in rootOptionNames) {
            visit(root, depth = 0)
        }
        return visited.filterTo(LinkedHashSet()) { it in definition.options }
    }

    private fun pruneOptionMap(
        definition: ProjectDefinition,
        values: Map<String, OptionValue>,
        allowedOptionNames: Set<String>,
        preservedInvalidOptionNames: Set<String> = emptySet(),
    ): Map<String, OptionValue> {
        if (values.isEmpty()) return values
        var changed = false
        val result = LinkedHashMap<String, OptionValue>(values.size)
        for ((optionName, rawValue) in values) {
            val preserveInvalid = optionName in preservedInvalidOptionNames
            if (optionName !in allowedOptionNames) {
                if (preserveInvalid) {
                    result[optionName] = rawValue
                    continue
                }
                changed = true
                continue
            }
            val option = definition.options[optionName]
            if (option == null) {
                if (preserveInvalid) {
                    result[optionName] = rawValue
                    continue
                }
                changed = true
                continue
            }
            val sanitized = sanitizeOptionValue(option, rawValue)
            if (sanitized == null) {
                if (preserveInvalid) {
                    // AR-041：原样保留失效路线/检测器值，阻止清理重载后静默回退默认路线。
                    result[optionName] = rawValue
                    continue
                }
                changed = true
                continue
            }
            if (sanitized != rawValue) {
                changed = true
            }
            result[optionName] = sanitized
        }
        return if (changed) result else values
    }

    private fun sanitizeOptionValue(
        option: OptionDefinition,
        value: OptionValue,
    ): OptionValue? = when (option) {
        is OptionDefinition.Choice -> {
            val saved = (value as? OptionValue.SingleCase)?.case ?: return null
            if (option.cases.any { it.name == saved }) value else null
        }

        is OptionDefinition.Checkbox -> {
            val saved = (value as? OptionValue.MultipleCases)?.cases ?: return null
            val validNames = option.cases.mapTo(HashSet()) { it.name }
            val filtered = saved.filter { it in validNames }
            when {
                filtered.size == saved.size -> value
                option.acceptsCount(filtered.size) -> OptionValue.MultipleCases(filtered)
                else -> null
            }
        }

        is OptionDefinition.Input -> {
            // 保护用户自定义输入值与密码密文标记，仅在值形态与定义不匹配时清除
            value as? OptionValue.Inputs
        }
    }
}
