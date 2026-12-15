package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.domain.OptionApplicability
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.TemplateTask
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.telemetry.TelemetrySummary
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ConfigurationResolverTest {

    private val emptyJson = JsonObject(emptyMap())

    private fun task(
        name: String,
        resources: List<String> = emptyList(),
        optionNames: List<String> = emptyList(),
        groups: List<String> = emptyList(),
        controllers: List<String> = emptyList(),
    ) = TaskDefinition(
        name = name,
        entry = "E_$name",
        label = name,
        description = null,
        groups = groups,
        optionNames = optionNames,
        pipelineOverride = emptyJson,
        controllers = controllers,
        resources = resources,
        defaultCheck = true,
    )

    private fun definition(
        tasks: List<TaskDefinition> = listOf(task("T1"), task("T2", resources = listOf("B服"))),
        options: Map<String, OptionDefinition> = emptyMap(),
        templates: List<ConfigurationTemplate> = emptyList(),
        resources: List<ResourceDefinition> = listOf(
            ResourceDefinition("官服", listOf("./base")),
            ResourceDefinition("B服", listOf("./bili")),
        ),
        controllers: List<ControllerDefinition> = listOf(ControllerDefinition()),
    ) = ProjectDefinition(
        name = "demo",
        version = "1",
        controllers = controllers,
        resources = resources,
        tasks = tasks,
        groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
        options = options,
        templates = templates,
    )

    @Test
    fun `initialize creates configuration from each preset`() {
        val def = definition(
            templates = listOf(
                ConfigurationTemplate(
                    name = "Daily",
                    label = "日常",
                    description = null,
                    tasks = listOf(TemplateTask("T1", enabled = true, optionValues = emptyMap())),
                ),
            ),
        )
        val result = ConfigurationResolver.initialize(def, UserConfiguration())
        assertTrue(result.initialized)
        assertEquals(1, result.configurations.size)
        assertEquals("日常", result.configurations.single().name)
        assertEquals("官服", result.activeResourceName)
        assertEquals(result.configurations.single().id, result.activeConfigurationId)
    }

    @Test
    fun `createFromTemplate filters tasks and uses custom name`() {
        val def = definition(
            templates = listOf(
                ConfigurationTemplate(
                    name = "P",
                    label = "模板",
                    description = null,
                    tasks = listOf(
                        TemplateTask("T1", true, emptyMap()),
                        TemplateTask("T2", false, emptyMap()),
                    ),
                ),
            ),
        )
        val created = ConfigurationResolver.createFromTemplate(
            definition = def,
            templateName = "P",
            configurationName = "自定义",
            taskNames = listOf("T1"),
        )
        assertNotNull(created)
        assertEquals("自定义", created!!.name)
        assertEquals(listOf("T1"), created.tasks.map { it.taskName })
    }

    @Test
    fun `resource selection falls back with warning when missing`() {
        val session = ConfigurationResolver.resolve(
            definition(),
            UserConfiguration(
                initialized = true,
                activeResourceName = "不存在",
                configurations = listOf(RunConfiguration(RunConfigurationId("c1"), "A")),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        assertEquals("官服", session.environment.resource?.name)
        assertTrue(
            session.diagnostics.any {
                it.message.isResource(R.string.diagnostic_resource_selection_missing)
            },
        )
    }

    @Test
    fun `task resource mismatch marks unavailable`() {
        val session = ConfigurationResolver.resolve(
            definition(),
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "A",
                        tasks = listOf(ConfiguredTask("T2", instanceId = "i2")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val task = session.activeConfiguration!!.tasks.single()
        assertFalse(task.applicable)
        assertTrue(task.unavailableReason.isResource(R.string.task_unavailable_resource))
    }

    /** controller / resource 不匹配都保留勾选意图、按跳过显示；只有 controller 不匹配在目录里不能再加 */
    @Test
    fun `controller mismatch is unsupported while resource mismatch keeps intent`() {
        val def = definition(tasks = listOf(task("PC", controllers = listOf("Win32")), task("T2", resources = listOf("B服"))))
        val session = ConfigurationResolver.resolve(
            def,
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "A",
                        tasks = listOf(ConfiguredTask("PC", instanceId = "i1"), ConfiguredTask("T2", instanceId = "i2")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val (pc, bili) = session.activeConfiguration!!.tasks
        assertTrue(pc.checkedForDisplay)
        assertTrue(pc.skipped)
        assertFalse(pc.toggleable)
        assertTrue(pc.unavailableReason.isResource(R.string.task_unavailable_controller))
        assertTrue(bili.checkedForDisplay)
        assertTrue(bili.skipped)
        assertFalse(bili.toggleable)

        val catalog = session.taskCatalog.flatMap { it.tasks }.associateBy { it.taskName }
        assertTrue(catalog.getValue("PC").unsupported)
        assertFalse(catalog.getValue("T2").unsupported)
    }

    @Test
    fun `createFromTemplate leaves unsupported tasks unchecked`() {
        val def = definition(
            tasks = listOf(task("T1"), task("PC", controllers = listOf("Win32"))),
            templates = listOf(
                ConfigurationTemplate(
                    name = "Daily",
                    label = "日常",
                    description = null,
                    tasks = listOf(
                        TemplateTask("T1", enabled = true, optionValues = emptyMap()),
                        TemplateTask("PC", enabled = true, optionValues = emptyMap()),
                    ),
                ),
            ),
        )
        val created = ConfigurationResolver.createFromTemplate(def, "Daily")!!
        assertEquals(listOf("T1" to true, "PC" to false), created.tasks.map { it.taskName to it.enabled })
    }

    @Test
    fun `select option without default falls back to first case`() {
        val option = OptionDefinition.Select(
            name = "mode",
            label = "模式",
            description = null,
            cases = listOf(
                OptionCaseDefinition("a", "A", null, emptyJson, emptyList()),
                OptionCaseDefinition("b", "B", null, emptyJson, emptyList()),
            ),
            defaultCase = null,
        )
        val def = definition(
            tasks = listOf(task("T1", optionNames = listOf("mode"))),
            options = mapOf("mode" to option),
        )
        val session = ConfigurationResolver.resolve(
            def,
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "A",
                        tasks = listOf(ConfiguredTask("T1", instanceId = "i1")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val editor = session.activeConfiguration!!.tasks.single().options.single()
        assertEquals(OptionKind.Select, editor.kind)
        // 用户没设值，value 仍是 null；选中态来自 effectiveDefaultCase 的回落
        assertNull(editor.value)
        assertEquals(listOf("a"), editor.cases.filter { it.active }.map { it.name })
    }

    @Test
    fun `switch default case activates branch`() {
        val option = OptionDefinition.Switch(
            name = "sw",
            label = "开关",
            description = null,
            cases = listOf(
                OptionCaseDefinition("Yes", "开", null, emptyJson, emptyList()),
                OptionCaseDefinition("No", "关", null, emptyJson, emptyList()),
            ),
            defaultCase = "Yes",
        )
        val def = definition(
            tasks = listOf(task("T1", optionNames = listOf("sw"))),
            options = mapOf("sw" to option),
        )
        val session = ConfigurationResolver.resolve(
            def,
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "A",
                        tasks = listOf(ConfiguredTask("T1", instanceId = "i1")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val cases = session.activeConfiguration!!.tasks.single().options.single().cases
        assertEquals(listOf(true, false), cases.map { it.active })
    }

    @Test
    fun `missing configured task is marked missingDefinition`() {
        val session = ConfigurationResolver.resolve(
            definition(),
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "A",
                        tasks = listOf(ConfiguredTask("Nope", instanceId = "x")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val task = session.activeConfiguration!!.tasks.single()
        assertTrue(task.missingDefinition)
        assertTrue(task.unavailableReason.isResource(R.string.task_unavailable_missing))
        assertTrue(task.skipped)
        assertFalse(task.toggleable)
    }

    @Test
    fun `checkApplicability accepts empty resource filter`() {
        val def = definition()
        val t = def.task("T1")!!
        assertNull(ConfigurationResolver.checkApplicability(def, t, def.controller(null), "官服"))
    }

    private val localAndCloud = listOf(
        ControllerDefinition(name = "ADB", type = "Adb", label = "安卓端"),
        ControllerDefinition(name = "CloudADB", type = "Adb", label = "云游戏", optionNames = listOf("CloudOnly")),
    )

    private fun selecting(controllerName: String?, vararg tasks: ConfiguredTask): UserConfiguration {
        val id = RunConfigurationId("c")
        return UserConfiguration(
            initialized = true,
            activeResourceName = "官服",
            activeControllerName = controllerName,
            configurations = listOf(RunConfiguration(id, "配置", tasks.toList())),
            activeConfigurationId = id,
        )
    }

    /** 换个 controller 就能跑的任务提示切换；一个都跑不了的才算 unsupported */
    @Test
    fun `task limited to another Adb controller waits for a switch instead of being unsupported`() {
        val def = definition(
            tasks = listOf(
                task("Local", controllers = listOf("ADB")),
                task("Both", controllers = listOf("ADB", "CloudADB")),
                task("PC", controllers = listOf("Win32")),
            ),
            controllers = localAndCloud,
        )
        val session = ConfigurationResolver.resolve(
            def,
            selecting("CloudADB", ConfiguredTask("Local"), ConfiguredTask("Both"), ConfiguredTask("PC")),
        )
        assertEquals("CloudADB", session.environment.controller.name)
        assertEquals(listOf("ADB", "CloudADB"), session.environment.controllerCandidates.map { it.name })

        val tasks = session.activeConfiguration!!.tasks.associateBy { it.taskName }
        val local = tasks.getValue("Local")
        assertFalse(local.applicable)
        assertTrue(local.checkedForDisplay)
        assertTrue(local.unavailableReason.isResource(R.string.task_unavailable_controller_switch, "安卓端"))
        assertTrue(tasks.getValue("Both").applicable)
        assertTrue(tasks.getValue("PC").unavailableReason.isResource(R.string.task_unavailable_controller))

        val catalog = session.taskCatalog.flatMap { it.tasks }.associateBy { it.taskName }
        assertFalse(catalog.getValue("Local").unsupported)
        assertTrue(catalog.getValue("PC").unsupported)

        // 切回本地客户端就恢复
        val back = ConfigurationResolver.resolve(def, selecting("ADB", ConfiguredTask("Local")))
        assertTrue(back.activeConfiguration!!.tasks.single().applicable)
    }

    @Test
    fun `controller options and controller-scoped task options follow the selection`() {
        fun select(name: String, controllers: List<String>) = OptionDefinition.Select(
            name = name,
            label = name,
            description = null,
            cases = listOf(OptionCaseDefinition("a", "A", null, emptyJson, emptyList())),
            defaultCase = null,
            applicability = OptionApplicability(controllers = controllers),
        )
        val def = definition(
            tasks = listOf(task("T1", optionNames = listOf("LocalOnly", "CloudOnly"))),
            options = mapOf(
                "LocalOnly" to select("LocalOnly", listOf("ADB")),
                "CloudOnly" to select("CloudOnly", listOf("CloudADB")),
            ),
            controllers = localAndCloud,
        )
        val cloud = ConfigurationResolver.resolve(def, selecting("CloudADB", ConfiguredTask("T1")))
        assertEquals(listOf("CloudOnly"), cloud.controllerOptions.map { it.name })
        assertEquals(listOf("CloudOnly"), cloud.activeConfiguration!!.tasks.single().options.map { it.name })

        val local = ConfigurationResolver.resolve(def, selecting(null, ConfiguredTask("T1")))
        assertEquals("ADB", local.environment.controller.name)
        assertTrue(local.controllerOptions.isEmpty())
        assertEquals(listOf("LocalOnly"), local.activeConfiguration!!.tasks.single().options.map { it.name })
    }

    @Test
    fun `controller selection falls back to the first with a warning when missing`() {
        val session = ConfigurationResolver.resolve(
            definition(controllers = localAndCloud),
            selecting("Gone"),
        )
        assertEquals("ADB", session.environment.controller.name)
        assertTrue(
            session.diagnostics.any { it.message.isResource(R.string.diagnostic_controller_selection_missing) },
        )
    }

    @Test
    fun `initialize skips presets incompatible with initial controller and picks first compatible resource`() {
        val def = definition(
            controllers = localAndCloud,
            resources = listOf(
                ResourceDefinition("WinOnly", listOf("./win"), controllers = listOf("Win32")),
                ResourceDefinition("CloudOnly", listOf("./cloud"), controllers = listOf("CloudADB")),
                ResourceDefinition("Shared", listOf("./base")),
            ),
            templates = listOf(
                ConfigurationTemplate("Desktop", "桌面预设", null, listOf(TemplateTask("T1", true, emptyMap())), controllers = listOf("Win32")),
                ConfigurationTemplate("Cloud", "云游戏预设", null, listOf(TemplateTask("T1", true, emptyMap())), controllers = listOf("CloudADB")),
                ConfigurationTemplate("Local", "本地预设", null, listOf(TemplateTask("T1", true, emptyMap())), controllers = listOf("ADB")),
                ConfigurationTemplate("Any", "通用预设", null, listOf(TemplateTask("T1", true, emptyMap()))),
            ),
        )
        val result = ConfigurationResolver.initialize(def, UserConfiguration())
        assertEquals(listOf("本地预设", "通用预设"), result.configurations.map { it.name })
        assertEquals("Shared", result.activeResourceName)
    }

    @Test
    fun `preset controller filter hides non-Adb presets and disables other-Adb presets with switch reason`() {
        val def = definition(
            controllers = localAndCloud,
            templates = listOf(
                ConfigurationTemplate("Any", "通用", null, emptyList()),
                ConfigurationTemplate("Local", "本地", null, emptyList(), controllers = listOf("ADB")),
                ConfigurationTemplate("Cloud", "云游戏", null, emptyList(), controllers = listOf("CloudADB")),
                ConfigurationTemplate("PC", "桌面", null, emptyList(), controllers = listOf("Win32")),
            ),
        )
        val localSession = ConfigurationResolver.resolve(def, selecting("ADB"))
        assertEquals(listOf("Any", "Local", "Cloud"), localSession.templates.map { it.template.name })
        val localByName = localSession.templates.associateBy { it.template.name }
        assertTrue(localByName.getValue("Any").applicable)
        assertTrue(localByName.getValue("Local").applicable)
        assertFalse(localByName.getValue("Cloud").applicable)
        assertTrue(
            localByName.getValue("Cloud").unavailableReason
                .isResource(R.string.task_unavailable_controller_switch, "云游戏"),
        )

        val cloudSession = ConfigurationResolver.resolve(def, selecting("CloudADB"))
        val cloudByName = cloudSession.templates.associateBy { it.template.name }
        assertFalse(cloudByName.getValue("Local").applicable)
        assertTrue(
            cloudByName.getValue("Local").unavailableReason
                .isResource(R.string.task_unavailable_controller_switch, "安卓端"),
        )
        assertTrue(cloudByName.getValue("Cloud").applicable)
    }

    @Test
    fun `resource controller filter hides mismatched resources and preserves dormant selection across switches`() {
        val def = definition(
            controllers = localAndCloud,
            resources = listOf(
                ResourceDefinition("Shared", listOf("./base")),
                ResourceDefinition("CloudRes", listOf("./cloud"), controllers = listOf("CloudADB")),
                ResourceDefinition("PcRes", listOf("./pc"), controllers = listOf("Win32")),
            ),
        )
        // 在 CloudADB 下选中 CloudRes
        val cloudConfig = UserConfiguration(
            initialized = true,
            activeControllerName = "CloudADB",
            activeResourceName = "CloudRes",
        )
        val cloudSession = ConfigurationResolver.resolve(def, cloudConfig)
        assertEquals(listOf("Shared", "CloudRes"), cloudSession.environment.resourceCandidates.map { it.name })
        assertEquals("CloudRes", cloudSession.environment.resource?.name)
        assertTrue(cloudSession.diagnostics.isEmpty())

        // 切回 ADB：CloudRes 不出现在候选中，回退到 Shared，且不报「resource 已不存在」警告
        val localConfig = cloudConfig.copy(activeControllerName = "ADB")
        val localSession = ConfigurationResolver.resolve(def, localConfig)
        assertEquals(listOf("Shared"), localSession.environment.resourceCandidates.map { it.name })
        assertEquals("Shared", localSession.environment.resource?.name)
        assertNull(ConfigurationResolver.staleResourceSelection(def, localConfig))
        assertTrue(localSession.diagnostics.isEmpty())
    }

    @Test
    fun `coastal sprint option falls back stale case to default, resolves three modes, and isolates remembered values`() {
        val smartPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"smart","continuous_sprint":true}}}""",
        ) as JsonObject
        val alwaysPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"always","continuous_sprint":true}}}""",
        ) as JsonObject
        val offPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"off","continuous_sprint":false}}}""",
        ) as JsonObject

        val sprintOption = OptionDefinition.Select(
            name = ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT,
            label = "跑步设置",
            description = null,
            cases = listOf(
                OptionCaseDefinition("smart", "智能疾跑（推荐）", null, smartPatch, emptyList()),
                OptionCaseDefinition("always", "持续疾跑", null, alwaysPatch, emptyList()),
                OptionCaseDefinition("off", "不疾跑", null, offPatch, emptyList()),
            ),
            defaultCase = "smart",
        )
        val coastalTask = TaskDefinition(
            name = "PetitCoastalFishing",
            entry = "PetitCoastalFishing",
            label = "海岸巡逻海钓",
            description = null,
            groups = emptyList(),
            optionNames = listOf(ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT),
            pipelineOverride = emptyJson,
            controllers = emptyList(),
            resources = emptyList(),
            defaultCheck = true,
        )
        val def = definition(
            tasks = listOf(coastalTask),
            options = mapOf(ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT to sprintOption),
            templates = listOf(
                ConfigurationTemplate(
                    name = "CoastalFishing",
                    label = "海岸巡逻海钓",
                    description = null,
                    tasks = listOf(TemplateTask("PetitCoastalFishing", true, emptyMap())),
                ),
            ),
        )

        fun verifyCase(
            savedCase: String?,
            expectedCase: String,
            expectedSprintMode: String,
            expectedContinuous: Boolean,
        ) {
            val cfgId = RunConfigurationId("cfg-${savedCase ?: "unset"}")
            val taskOpts = if (savedCase != null) {
                mapOf(ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT to OptionValue.SingleCase(savedCase))
            } else {
                emptyMap()
            }
            val userCfg = UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "测试",
                        tasks = listOf(ConfiguredTask("PetitCoastalFishing", optionValues = taskOpts, instanceId = "inst-1")),
                    ),
                ),
                activeConfigurationId = cfgId,
            )
            val resolved = ConfigurationResolver.resolve(def, userCfg)
            assertTrue("Expected zero diagnostics for savedCase=$savedCase", resolved.diagnostics.isEmpty())
            val editor = resolved.activeConfiguration!!.tasks.single().options.single()
            assertEquals(OptionKind.Select, editor.kind)
            assertEquals(listOf(expectedCase), editor.activeCases.map { it.name })

            val built = RunPlanBuilder.build(def, userCfg)
            assertTrue("Expected RunPlanResult.Success for savedCase=$savedCase, got $built", built is RunPlanResult.Success)
            val param = (built as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single()["PetitCoastalFishing"]!!
                .jsonObject["custom_action_param"]!!.jsonObject
            assertEquals(expectedSprintMode, param["sprint_mode"]!!.jsonPrimitive.content)
            assertEquals(expectedContinuous, param["continuous_sprint"]!!.jsonPrimitive.boolean)

            val telemetry = TelemetrySummary.summarize(def, coastalTask.optionNames, taskOpts)
            assertEquals(expectedCase, telemetry[ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT])
        }

        // 不在可选集合中的失效 case 由 Choice.selectedCase 自动回落默认 "smart"，不再硬编码特判映射
        verifyCase(savedCase = "on", expectedCase = "smart", expectedSprintMode = "smart", expectedContinuous = true)
        verifyCase(savedCase = "off", expectedCase = "off", expectedSprintMode = "off", expectedContinuous = false)
        verifyCase(savedCase = "smart", expectedCase = "smart", expectedSprintMode = "smart", expectedContinuous = true)
        verifyCase(savedCase = "always", expectedCase = "always", expectedSprintMode = "always", expectedContinuous = true)
        verifyCase(savedCase = null, expectedCase = "smart", expectedSprintMode = "smart", expectedContinuous = true)

        // 静态枚举遇未知值时由 coerceInputValues 自动回落默认，不抛 CorruptionException
        val decodedUnknownEnum = UserConfigurationSerializer.decodeEnvelopeText(
            """{"schemaVersion":1,"config":{"initialized":true,"themeMode":"ObsoleteTheme"}}""",
        )
        assertEquals(com.aliothmoon.maafw.domain.ThemeMode.System, decodedUnknownEnum.themeMode)

        // NON_INHERITED_REMEMBERED_OPTIONS 隔离历史记忆（含 "off" 与 "always"），新建任务显式锚定默认 "smart"
        assertTrue(ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT in ConfigurationResolver.NON_INHERITED_REMEMBERED_OPTIONS)
        val remembered = mapOf(
            "PetitCoastalFishing" to mapOf(
                ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT to OptionValue.SingleCase("off"),
            ),
        )
        val created = ConfigurationResolver.createFromTemplate(
            definition = def,
            templateName = "CoastalFishing",
            rememberedTaskOptions = remembered,
        )!!
        assertEquals(
            OptionValue.SingleCase("smart"),
            created.tasks.single().optionValues[ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT],
        )
        // 模板显式声明的合法值 "always" 覆盖默认 "smart"
        val explicitAlways = ConfigurationResolver.initialOptionsForNewTask(
            definition = def,
            taskName = "PetitCoastalFishing",
            rememberedTaskOptions = remembered,
            explicitOptions = mapOf(ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT to OptionValue.SingleCase("always")),
        )
        assertEquals(
            OptionValue.SingleCase("always"),
            explicitAlways[ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT],
        )
    }

    @Test
    fun `pruneObsoleteEntries cleans deleted keys and stale cases across scopes while preserving dormant child options and inputs`() {
        val childInput = OptionDefinition.Input(
            name = "Child_Secret",
            label = "子输入",
            description = null,
            fields = listOf(
                com.aliothmoon.maafw.domain.InputFieldDefinition(
                    name = "code",
                    pipelineType = com.aliothmoon.maafw.domain.PipelineType.StringType,
                    default = "",
                    verify = null,
                    patternMessage = null,
                    description = null,
                    password = true,
                ),
            ),
            pipelineOverride = emptyJson,
        )
        val toggleWithChild = OptionDefinition.Switch(
            name = "Task_Toggle",
            label = "条件开关",
            description = null,
            cases = listOf(
                OptionCaseDefinition("on", "开", null, emptyJson, listOf("Child_Secret")),
                OptionCaseDefinition("off", "关", null, emptyJson, emptyList()),
            ),
            defaultCase = "off",
        )
        val sprintSelect = OptionDefinition.Select(
            name = "Task_Sprint",
            label = "跑步模式",
            description = null,
            cases = listOf(
                OptionCaseDefinition("smart", "智能", null, emptyJson, emptyList()),
                OptionCaseDefinition("always", "持续", null, emptyJson, emptyList()),
                OptionCaseDefinition("off", "关闭", null, emptyJson, emptyList()),
            ),
            defaultCase = "smart",
        )
        val multiCheckbox = OptionDefinition.Checkbox(
            name = "Task_Items",
            label = "物品多选",
            description = null,
            cases = listOf(
                OptionCaseDefinition("wood", "木头", null, emptyJson, emptyList()),
                OptionCaseDefinition("stone", "石头", null, emptyJson, emptyList()),
            ),
            defaultCases = listOf("wood"),
            minCount = 1,
        )
        val globalSelect = OptionDefinition.Select(
            name = "Global_Server",
            label = "服务器",
            description = null,
            cases = listOf(
                OptionCaseDefinition("official", "官服", null, emptyJson, emptyList()),
                OptionCaseDefinition("bilibili", "B服", null, emptyJson, emptyList()),
            ),
            defaultCase = "official",
        )
        val resSelect = OptionDefinition.Select(
            name = "Res_Quality",
            label = "画质",
            description = null,
            cases = listOf(OptionCaseDefinition("hd", "高清", null, emptyJson, emptyList())),
            defaultCase = "hd",
        )
        val ctrlSelect = OptionDefinition.Select(
            name = "Ctrl_Touch",
            label = "触控",
            description = null,
            cases = listOf(OptionCaseDefinition("direct", "直注入", null, emptyJson, emptyList())),
            defaultCase = "direct",
        )
        val task = TaskDefinition(
            name = "MainTask",
            entry = "MainTask",
            label = "主任务",
            description = null,
            groups = emptyList(),
            optionNames = listOf("Task_Toggle", "Task_Sprint", "Task_Items"),
            pipelineOverride = emptyJson,
            controllers = emptyList(),
            resources = emptyList(),
            defaultCheck = true,
        )
        val def = ProjectDefinition(
            name = "demo",
            version = "2",
            controllers = listOf(ControllerDefinition(name = "Android", optionNames = listOf("Ctrl_Touch"))),
            resources = listOf(ResourceDefinition(name = "官服", paths = listOf("./base"), optionNames = listOf("Res_Quality"))),
            tasks = listOf(task),
            groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
            options = mapOf(
                "Global_Server" to globalSelect,
                "Res_Quality" to resSelect,
                "Ctrl_Touch" to ctrlSelect,
                "Task_Toggle" to toggleWithChild,
                "Child_Secret" to childInput,
                "Task_Sprint" to sprintSelect,
                "Task_Items" to multiCheckbox,
            ),
            globalOptionNames = listOf("Global_Server"),
            templates = emptyList(),
        )

        val cfgId = RunConfigurationId("cfg-prune")
        val dirtyConfig = UserConfiguration(
            initialized = true,
            activeResourceName = "官服",
            globalOptionValues = mapOf(
                "Global_Server" to OptionValue.SingleCase("bilibili"),
                "foo_obsolete_global" to OptionValue.SingleCase("legacy"),
            ),
            controllerOptionValues = mapOf(
                "Android" to mapOf(
                    "Ctrl_Touch" to OptionValue.SingleCase("stale_touch"),
                    "foo_obsolete_ctrl" to OptionValue.SingleCase("x"),
                ),
                "RemovedController" to mapOf("Ctrl_Touch" to OptionValue.SingleCase("direct")),
            ),
            resourceOptionValues = mapOf(
                "官服" to mapOf(
                    "Res_Quality" to OptionValue.SingleCase("hd"),
                    "foo_obsolete_res" to OptionValue.SingleCase("x"),
                ),
                "RemovedResource" to mapOf("Res_Quality" to OptionValue.SingleCase("hd")),
            ),
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "方案",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "MainTask",
                            instanceId = "inst-1",
                            optionValues = mapOf(
                                // 条件开关目前关闭，但用户已预设好的子选项密码输入必须完好保留
                                "Task_Toggle" to OptionValue.SingleCase("off"),
                                "Child_Secret" to OptionValue.Inputs(
                                    values = mapOf("code" to "SECRET-123"),
                                    secretFields = setOf("code"),
                                ),
                                // 失效旧 case "on" 自动移除，回落默认 "smart"
                                "Task_Sprint" to OptionValue.SingleCase("on"),
                                // Checkbox 过滤失效 case "iron"，保留有效 "wood"
                                "Task_Items" to OptionValue.MultipleCases(listOf("wood", "iron_obsolete")),
                                // 彻底删除的废弃键自动清除
                                "foo_obsolete" to OptionValue.SingleCase("anything"),
                            ),
                        ),
                    ),
                ),
            ),
            activeConfigurationId = cfgId,
            rememberedTaskOptions = mapOf(
                "MainTask" to mapOf(
                    "Task_Sprint" to OptionValue.SingleCase("on"),
                    "Child_Secret" to OptionValue.Inputs(values = mapOf("code" to "MEM-456")),
                    "foo_obsolete" to OptionValue.SingleCase("legacy"),
                ),
                "DeletedTask" to mapOf("Task_Sprint" to OptionValue.SingleCase("always")),
            ),
        )

        val prunedOnce = ConfigurationResolver.pruneObsoleteEntries(def, dirtyConfig)
        assertTrue("Expected dirty config to be pruned", prunedOnce != dirtyConfig)
        assertEquals(mapOf("Global_Server" to OptionValue.SingleCase("bilibili")), prunedOnce.globalOptionValues)
        assertEquals(emptyMap<String, Map<String, OptionValue>>(), prunedOnce.controllerOptionValues)
        assertEquals(mapOf("官服" to mapOf("Res_Quality" to OptionValue.SingleCase("hd"))), prunedOnce.resourceOptionValues)

        val prunedTaskOpts = prunedOnce.configurations.single().tasks.single().optionValues
        assertEquals(OptionValue.SingleCase("off"), prunedTaskOpts["Task_Toggle"])
        assertEquals(
            OptionValue.Inputs(values = mapOf("code" to "SECRET-123"), secretFields = setOf("code")),
            prunedTaskOpts["Child_Secret"],
        )
        assertFalse("Stale Choice case 'on' must be removed", "Task_Sprint" in prunedTaskOpts)
        assertFalse("Deleted option key must be removed", "foo_obsolete" in prunedTaskOpts)
        assertEquals(OptionValue.MultipleCases(listOf("wood")), prunedTaskOpts["Task_Items"])

        assertEquals(
            mapOf("MainTask" to mapOf("Child_Secret" to OptionValue.Inputs(values = mapOf("code" to "MEM-456")))),
            prunedOnce.rememberedTaskOptions,
        )

        // 二次执行完全幂等（返回同一引用，绝不触发重复写盘）
        val prunedTwice = ConfigurationResolver.pruneObsoleteEntries(def, prunedOnce)
        assertTrue("Second prune must be a strict no-op returning same reference", prunedTwice === prunedOnce)
    }

    @Test
    fun `AR-041 pruneObsoleteEntries preserves invalid protected route controls instead of dropping them to defaults`() {
        val woodSpecies = OptionDefinition.Select(
            name = "Wood_SpeciesMode",
            label = "树种",
            description = null,
            cases = listOf(
                OptionCaseDefinition("all", "全部", null, emptyJson, emptyList()),
                OptionCaseDefinition("birch", "白桦", null, emptyJson, emptyList()),
            ),
            defaultCase = "all",
        )
        val lineDetector = OptionDefinition.Select(
            name = "TreeChopping_LineDetector",
            label = "检测器",
            description = null,
            cases = listOf(
                OptionCaseDefinition("auto", "自动", null, emptyJson, emptyList()),
                OptionCaseDefinition("onnx", "ONNX", null, emptyJson, emptyList()),
            ),
            defaultCase = "auto",
        )
        val pondMaterial = OptionDefinition.Select(
            name = "PondFish_RouteMaterial",
            label = "路线材质",
            description = null,
            cases = listOf(
                OptionCaseDefinition("stone", "石路", null, emptyJson, emptyList()),
                OptionCaseDefinition("dirt", "土路", null, emptyJson, emptyList()),
            ),
            defaultCase = "stone",
        )
        val woodTask = TaskDefinition(
            name = "PetitAutoWoodcutting",
            entry = "PetitAutoWoodcutting",
            label = "自动伐木",
            description = null,
            groups = emptyList(),
            optionNames = listOf("Wood_SpeciesMode", "TreeChopping_LineDetector"),
            pipelineOverride = emptyJson,
            controllers = emptyList(),
            resources = emptyList(),
            defaultCheck = false,
        )
        val pondTask = TaskDefinition(
            name = "PetitInlandLakeFishing",
            entry = "PetitInlandLakeFishing",
            label = "内陆湖钓鱼",
            description = null,
            groups = emptyList(),
            optionNames = listOf("PondFish_RouteMaterial"),
            pipelineOverride = emptyJson,
            controllers = emptyList(),
            resources = emptyList(),
            defaultCheck = false,
        )
        val def = ProjectDefinition(
            name = "petit",
            version = "1",
            controllers = listOf(ControllerDefinition(name = "Android")),
            resources = listOf(ResourceDefinition(name = "官服", paths = listOf("./base"))),
            tasks = listOf(woodTask, pondTask),
            groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
            options = mapOf(
                "Wood_SpeciesMode" to woodSpecies,
                "TreeChopping_LineDetector" to lineDetector,
                "PondFish_RouteMaterial" to pondMaterial,
            ),
            templates = emptyList(),
        )
        val cfgId = RunConfigurationId("cfg-route")
        val dirtyConfig = UserConfiguration(
            initialized = true,
            activeResourceName = "官服",
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "路线方案",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "PetitAutoWoodcutting",
                            instanceId = "wood-1",
                            optionValues = mapOf(
                                "Wood_SpeciesMode" to OptionValue.SingleCase("legacy_pine_only"),
                                "TreeChopping_LineDetector" to OptionValue.SingleCase("removed_hsv_v1"),
                                "obsolete_key" to OptionValue.SingleCase("drop_me"),
                            ),
                        ),
                        ConfiguredTask(
                            taskName = "PetitInlandLakeFishing",
                            instanceId = "pond-1",
                            optionValues = mapOf(
                                "PondFish_RouteMaterial" to OptionValue.SingleCase("removed_cobble"),
                            ),
                        ),
                    ),
                ),
            ),
            activeConfigurationId = cfgId,
        )

        val prunedOnce = ConfigurationResolver.pruneObsoleteEntries(def, dirtyConfig)
        val woodOpts = prunedOnce.configurations.single().tasks[0].optionValues
        val pondOpts = prunedOnce.configurations.single().tasks[1].optionValues

        assertEquals(OptionValue.SingleCase("legacy_pine_only"), woodOpts["Wood_SpeciesMode"])
        assertEquals(OptionValue.SingleCase("removed_hsv_v1"), woodOpts["TreeChopping_LineDetector"])
        assertFalse("Ordinary deleted option key must still be pruned", "obsolete_key" in woodOpts)
        assertEquals(OptionValue.SingleCase("removed_cobble"), pondOpts["PondFish_RouteMaterial"])

        val prunedTwice = ConfigurationResolver.pruneObsoleteEntries(def, prunedOnce)
        assertTrue("Protected invalid route preservation must remain strictly idempotent", prunedTwice === prunedOnce)
    }
}
