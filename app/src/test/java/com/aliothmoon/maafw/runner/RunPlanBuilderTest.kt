package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.InputFieldDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.redeem.RedeemCodeRunInjection
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.AlbumSyncCheckpoint
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.BeforeClass
import org.junit.Test
import java.io.File

class RunPlanBuilderTest {

    companion object {
        private lateinit var definition: ProjectDefinition

        @JvmStatic
        @BeforeClass
        fun loadProject() {
            // 夹具固定在 test/fixtures，不随打包资源更换而变；它没声明 languages，翻译链整条不启动
            val result = ProjectLoader(
                DirectoryProjectSource(File("src/test/fixtures/PI/M9A")),
            ).load()
            definition = (result as ProjectLoadResult.Ready).definition
        }
    }

    private fun configWith(vararg tasks: ConfiguredTask, resource: String = "官服"): UserConfiguration {
        val id = RunConfigurationId("test")
        return UserConfiguration(
            initialized = true,
            activeResourceName = resource,
            configurations = listOf(RunConfiguration(id, "测试", tasks.toList())),
            activeConfigurationId = id,
        )
    }

    @Test
    fun `无活动配置映射为 NoExecutableTasks`() {
        val result = RunPlanBuilder.build(definition, UserConfiguration(initialized = true))
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    @Test
    fun `任务展示名冻进 RuntimeTask`() {
        val labeled = definition.copy(
            tasks = definition.tasks.map {
                if (it.name == "启动游戏") it.copy(label = "开游戏") else it
            },
        )
        val result = RunPlanBuilder.build(labeled, configWith(ConfiguredTask("启动游戏")))
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val task = (result as RunPlanResult.Success).plan.tasks.single()
        assertEquals("启动游戏", task.taskName)
        assertEquals("开游戏", task.label)
    }

    @Test
    fun `夹具 PI 的 agent 声明原样冻结进 RunPlan`() {
        val result = RunPlanBuilder.build(definition, configWith(ConfiguredTask("启动游戏")))
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val agent = (result as RunPlanResult.Success).plan.agents.single()
        // child_exec 与 child_args 都原样透传，Android 上不解释也不改写
        assertEquals("uv", agent.childExec)
        assertEquals(listOf("run", "python", "agent/bootstrap.py"), agent.childArgs)
    }

    @Test
    fun `多个 agent 按声明顺序进 RunPlan`() {
        // 顺序即与运行时描述 runtimes[] 的配对依据，不能重排
        val withAgents = definition.copy(
            agents = listOf(
                AgentDefinition("go-service", emptyList()),
                AgentDefinition("cpp-algo", listOf("--fast")),
            ),
        )
        val result = RunPlanBuilder.build(withAgents, configWith(ConfiguredTask("启动游戏")))
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(listOf("go-service", "cpp-algo"), plan.agents.map { it.childExec })
        assertEquals(listOf("--fast"), plan.agents.last().childArgs)
    }

    @Test
    fun `无 agent 的 PI 编出空 agent 列表`() {
        val result = RunPlanBuilder.build(
            definition.copy(agents = emptyList()),
            configWith(ConfiguredTask("启动游戏")),
        )
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        assertTrue((result as RunPlanResult.Success).plan.agents.isEmpty())
    }

    @Test
    fun `引用被跳过的 option 不阻断编译`() {
        val withHotkey = definition.copy(
            tasks = definition.tasks.map {
                if (it.name == "启动游戏") it.copy(optionNames = it.optionNames + "Keymap") else it
            },
            skippedOptionNames = setOf("Keymap"),
        )
        val result = RunPlanBuilder.build(withHotkey, configWith(ConfiguredTask("启动游戏")))
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
    }

    @Test
    fun `项目里已不存在的启用任务被跳过`() {
        val result = RunPlanBuilder.build(
            definition,
            configWith(ConfiguredTask("已删除的任务"), ConfiguredTask("启动游戏")),
        )
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(listOf("启动游戏"), plan.tasks.map { it.taskName })
        val skipped = plan.skippedTasks.single()
        assertEquals("已删除的任务", skipped.label)
        assertTrue(skipped.reason.isResource(R.string.task_unavailable_missing))
    }

    @Test
    fun `只剩已不存在的任务映射为 NoExecutableTasks`() {
        val result = RunPlanBuilder.build(definition, configWith(ConfiguredTask("已删除的任务")))
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    /** 起点之前的不跑也不算跳过；起点之后没勾选的照旧不跑 */
    @Test
    fun `从此处运行只编起点及其后的已勾选任务`() {
        val first = ConfiguredTask("启动游戏")
        val start = ConfiguredTask("切换账号")
        val config = configWith(first, start, ConfiguredTask("常规作战", enabled = false), ConfiguredTask("启动游戏"))

        val result = RunPlanBuilder.build(definition, config, range = TaskRange.From(start.instanceId))

        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(listOf("切换账号", "启动游戏"), plan.tasks.map { it.taskName })
        assertTrue(plan.skippedTasks.isEmpty())
    }

    @Test
    fun `起点已不在配置里映射为 NoExecutableTasks`() {
        val result = RunPlanBuilder.build(definition, configWith(ConfiguredTask("启动游戏")), range = TaskRange.From("gone"))
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    /** 前后的任务都不跑也不算跳过；同名的另一条实例不跟着跑 */
    @Test
    fun `仅运行此任务只编这一条`() {
        val only = ConfiguredTask("切换账号")
        val config = configWith(ConfiguredTask("启动游戏"), only, ConfiguredTask("切换账号"), ConfiguredTask("已删除的任务"))

        val result = RunPlanBuilder.build(definition, config, range = TaskRange.Only(only.instanceId))

        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(listOf("切换账号"), plan.tasks.map { it.taskName })
        assertTrue(plan.skippedTasks.isEmpty())
    }

    @Test
    fun `仅运行此任务不看勾选`() {
        val only = ConfiguredTask("切换账号", enabled = false)

        val result = RunPlanBuilder.build(
            definition,
            configWith(ConfiguredTask("启动游戏"), only),
            range = TaskRange.Only(only.instanceId),
        )

        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        assertEquals(listOf("切换账号"), (result as RunPlanResult.Success).plan.tasks.map { it.taskName })
    }

    @Test
    fun `仅运行的任务已不在配置里映射为 NoExecutableTasks`() {
        val result = RunPlanBuilder.build(definition, configWith(ConfiguredTask("启动游戏")), range = TaskRange.Only("gone"))
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    @Test
    fun `全部禁用映射为 NoExecutableTasks`() {
        val result = RunPlanBuilder.build(
            definition,
            configWith(ConfiguredTask("启动游戏", enabled = false)),
        )
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    @Test
    fun `switch 活动分支的 input placeholder 替换进 pipeline override`() {
        val result = RunPlanBuilder.build(definition, configWith(customStageTask()))
        assertTrue("应编译成功: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(1, plan.tasks.size)

        // 嵌入文本 placeholder 保持字符串："{章节号}-{关卡号}" -> "3-9"
        val stagePatch = plan.tasks[0].pipelineOverrides.firstOrNull { patch ->
            patch.stageValue() == "3-9"
        }
        assertTrue("应包含替换后的 stage patch", stagePatch != null)
    }

    @Test
    fun `未命中 input 的 placeholder 原样透传且不阻断编译`() {
        // M9A 在 override 里写 "{节点名}<{输入名}" 运行期表达式，节点引用不是 input
        val result = RunPlanBuilder.build(definition, configWith(customStageTask()))
        assertTrue("表达式 placeholder 不应产生 Invalid: $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        val expression = plan.tasks[0].pipelineOverrides.firstNotNullOfOrNull { patch ->
            patch.expressionValue()
        }
        assertEquals("{CombatStageOCRInternal}<3", expression)
    }

    @Test
    fun `未设置的 select 回落首个 case`() {
        val result = RunPlanBuilder.build(
            definition,
            configWith(
                ConfiguredTask(
                    taskName = "常规作战",
                    enabled = true,
                    // 自定义作战关卡为 switch 无 default_case，cases 首项是 No
                    optionValues = emptyMap(),
                ),
            ),
        )
        assertTrue("无 default_case 应回落首个 case 而非拦下: $result", result is RunPlanResult.Success)
    }

    @Test
    fun `不适用任务被过滤`() {
        // 切换账号仅适用于官服；切到 B 服后应被过滤
        val id = RunConfigurationId("test")
        val config = UserConfiguration(
            initialized = true,
            activeResourceName = "B 服",
            configurations = listOf(
                RunConfiguration(id, "测试", listOf(ConfiguredTask("切换账号", enabled = true))),
            ),
            activeConfigurationId = id,
        )
        val result = RunPlanBuilder.build(definition, config)
        assertTrue(result is RunPlanResult.NoExecutableTasks)
    }

    @Test
    fun `勾着但不适用的任务带原因记进 skippedTasks，没勾的不记`() {
        val config = configWith(
            ConfiguredTask("切换账号", customLabel = "换号"),
            ConfiguredTask("已删除的任务", enabled = false),
            ConfiguredTask("启动游戏"),
            resource = "B 服",
        )
        val plan = (RunPlanBuilder.build(definition, config) as RunPlanResult.Success).plan
        val skipped = plan.skippedTasks.single()
        assertEquals("换号", skipped.label)
        assertEquals(
            ConfigurationResolver.checkApplicability(
                definition,
                definition.task("切换账号")!!,
                plan.controller,
                "B 服",
            ),
            skipped.reason,
        )
    }

    @Test
    fun `resolver 与 builder 对同一 Unset 语义一致`() {
        // 两边都走 effectiveDefaultCase：Resolver 亮出来的活动 case 必须与 Builder 编译进 plan 的是同一个
        val config = configWith(ConfiguredTask("常规作战", enabled = true))
        val session = ConfigurationResolver.resolve(definition, config)
        val task = session.activeConfiguration!!.tasks.single()
        val switch = task.options.first { it.name == "自定义作战关卡" }
        val option = definition.options.getValue("自定义作战关卡") as OptionDefinition.Choice

        assertEquals(
            listOf(option.cases.first().name),
            switch.activeCases.map { it.name },
        )
        assertTrue("Builder 侧应同样回落而非拦下", RunPlanBuilder.build(definition, config) is RunPlanResult.Success)
    }

    /** 自定义关卡 3-9 的常规作战任务；其余 option 选定避免级联出 Unset 诊断 */
    private fun customStageTask() = ConfiguredTask(
        taskName = "常规作战",
        enabled = true,
        optionValues = mapOf(
            "自定义作战关卡" to OptionValue.SingleCase("Yes"),
            "作战关卡(自定义)" to OptionValue.Inputs(mapOf("章节号" to "3", "关卡号" to "9")),
            "主线关卡难度" to firstCaseOf("主线关卡难度"),
            "吃糖" to firstCaseOf("吃糖"),
            "自定义作战次数" to firstCaseOf("自定义作战次数"),
            "掉落统计上报" to firstCaseOf("掉落统计上报"),
        ),
    )

    /** 选择无子 option 的 case，避免测试再级联出 Unset 诊断 */
    private fun firstCaseOf(optionName: String): OptionValue.SingleCase {
        val option = definition.options.getValue(optionName)
        check(option is OptionDefinition.Choice) { "非 choice option: $optionName" }
        val case = option.cases.firstOrNull { it.childOptionNames.isEmpty() } ?: option.cases.first()
        return OptionValue.SingleCase(case.name)
    }

    /** 提取 SelectCombatStage.action.param.custom_action_param.stage */
    private fun JsonObject.stageValue(): String? = runCatching {
        this["SelectCombatStage"]!!.jsonObject["action"]!!.jsonObject["param"]!!
            .jsonObject["custom_action_param"]!!.jsonObject["stage"]!!.jsonPrimitive.content
    }.getOrNull()

    /** 提取 CombatStageGate.recognition.param.custom_recognition_param.expression */
    private fun JsonObject.expressionValue(): String? = runCatching {
        this["CombatStageGate"]!!.jsonObject["recognition"]!!.jsonObject["param"]!!
            .jsonObject["custom_recognition_param"]!!.jsonObject["expression"]!!.jsonPrimitive.content
    }.getOrNull()
    /** 选中的 controller 决定追加的资源、controller option，以及哪些限定了 controller 的任务能进计划 */
    @Test
    fun `selected controller drives attach paths, controller options and task filtering`() {
        val cloudPatch = JsonObject(mapOf("StartUpGame" to JsonObject(mapOf("enabled" to JsonPrimitive(true)))))
        val withCloud = definition.copy(
            controllers = listOf(
                ControllerDefinition(name = "ADB", type = "Adb", attachResourcePaths = listOf("resource_adb")),
                ControllerDefinition(
                    name = "CloudADB",
                    type = "Adb",
                    attachResourcePaths = listOf("resource_adb", "resource_cloud_adb"),
                    optionNames = listOf("CloudClient"),
                ),
            ),
            options = definition.options + (
                "CloudClient" to OptionDefinition.Select(
                    name = "CloudClient",
                    label = "CloudClient",
                    description = null,
                    cases = listOf(OptionCaseDefinition("Cloud", "Cloud", null, cloudPatch, emptyList())),
                    defaultCase = "Cloud",
                )
            ),
            // 夹具的资源与启动游戏只写了 ADB；这里放开到两个，另起一条只限 ADB 的任务
            resources = definition.resources.map {
                if (it.name == "官服") it.copy(controllers = it.controllers + "CloudADB") else it
            },
            tasks = definition.tasks.map {
                if (it.name == "启动游戏") it.copy(controllers = listOf("ADB", "CloudADB")) else it
            } + definition.task("启动游戏")!!.copy(name = "仅本地", controllers = listOf("ADB")),
        )
        val config = configWith(ConfiguredTask("启动游戏"), ConfiguredTask("仅本地"))
            .copy(activeControllerName = "CloudADB")

        val plan = (RunPlanBuilder.build(withCloud, config) as RunPlanResult.Success).plan
        assertEquals("CloudADB", plan.controller.name)
        assertEquals(listOf("resource_adb", "resource_cloud_adb"), plan.controller.attachResourcePaths)
        assertEquals(listOf("启动游戏"), plan.tasks.map { it.taskName })
        assertTrue(cloudPatch in plan.tasks.single().pipelineOverrides)

        val local = (RunPlanBuilder.build(withCloud, config.copy(activeControllerName = null)) as RunPlanResult.Success).plan
        assertEquals("ADB", local.controller.name)
        assertEquals(listOf("启动游戏", "仅本地"), local.tasks.map { it.taskName })
        assertTrue(local.tasks.none { cloudPatch in it.pipelineOverrides })
    }

    @Test
    fun `resource controller filter falls back to compatible resource and rejects when none match`() {
        val withScopedResources = definition.copy(
            controllers = listOf(
                ControllerDefinition(name = "ADB", type = "Adb"),
                ControllerDefinition(name = "CloudADB", type = "Adb"),
            ),
            resources = listOf(
                ResourceDefinition("官服", listOf("./base")),
                ResourceDefinition("云专属", listOf("./cloud"), controllers = listOf("CloudADB")),
            ),
            tasks = definition.tasks.map {
                if (it.name == "启动游戏") it.copy(controllers = listOf("ADB", "CloudADB")) else it
            },
        )
        val cloudSelected = configWith(ConfiguredTask("启动游戏"), resource = "云专属")
            .copy(activeControllerName = "ADB")
        val fallbackPlan = (RunPlanBuilder.build(withScopedResources, cloudSelected) as RunPlanResult.Success).plan
        assertEquals("官服", fallbackPlan.resource.name)

        val onlyWinResources = withScopedResources.copy(
            resources = listOf(ResourceDefinition("桌面", listOf("./win"), controllers = listOf("Win32"))),
        )
        assertTrue(RunPlanBuilder.build(onlyWinResources, cloudSelected) is RunPlanResult.Invalid)
    }

    @Test
    fun `userDataDir is forwarded to agent PI_USER_DATA_DIR`() {
        val withAgents = definition.copy(agents = listOf(AgentDefinition("python", listOf("main.py"))))
        val result = RunPlanBuilder.build(
            definition = withAgents,
            config = configWith(ConfiguredTask("启动游戏")),
            userDataDir = "/data/pi",
        ) as RunPlanResult.Success
        assertEquals("/data/pi", result.plan.piEnv["PI_USER_DATA_DIR"])
        assertEquals("v2.11.0", result.plan.piEnv["PI_INTERFACE_VERSION"])
    }

    @Test
    fun `redeemInjection merges online_codes, skip_codes, and deduplicated custom_codes for PetitRedeemCodes`() {
        val redeemBasePatch = JsonObject(
            mapOf(
                RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                    mapOf(
                        "custom_action_param" to JsonObject(
                            mapOf(
                                "use_builtin" to JsonPrimitive(true),
                                "custom_codes" to JsonPrimitive("MANUAL01, manual02"),
                            ),
                        ),
                    ),
                ),
            ),
        )
        val redeemTaskDef = definition.task("启动游戏")!!.copy(
            name = "PetitRedeemCodes",
            entry = "PetitRedeemCodes",
            optionNames = emptyList(),
            pipelineOverride = redeemBasePatch,
        )
        val defWithRedeem = definition.copy(tasks = definition.tasks + redeemTaskDef)
        val injection = RedeemCodeRunInjection(
            onlineCodesCsv = "ONLINE01,ONLINE02",
            customCodesCsv = "MANUAL02,STORE03",
            skipCodesCsv = "ONLINE01",
        )

        val result = RunPlanBuilder.build(
            definition = defWithRedeem,
            config = configWith(ConfiguredTask("PetitRedeemCodes")),
            redeemInjection = injection,
        ) as RunPlanResult.Success

        val runtimeTask = result.plan.tasks.single()
        assertEquals("PetitRedeemCodes", runtimeTask.entry)
        val cap = runtimeTask.pipelineOverrides.single()[RunPlanBuilder.REDEEM_ACTION_NODE]!!
            .jsonObject["custom_action_param"]!!
            .jsonObject
        assertEquals("true", cap["use_builtin"]!!.jsonPrimitive.content)
        assertEquals("ONLINE01,ONLINE02", cap["online_codes"]!!.jsonPrimitive.content)
        assertEquals("ONLINE01", cap["skip_codes"]!!.jsonPrimitive.content)
        assertEquals("MANUAL01,manual02,STORE03", cap["custom_codes"]!!.jsonPrimitive.content)
    }

    @Test
    fun `albumSyncCheckpoint patches PetitAlbumSync_ScanLoop while keeping entry PetitAlbumSync`() {
        val albumBasePatch = JsonObject(
            mapOf(
                AlbumProgressStore.ALBUM_SYNC_SCAN_NODE to JsonObject(
                    mapOf(
                        "custom_action_param" to JsonObject(
                            mapOf(
                                "categories" to JsonPrimitive("all"),
                                "overwrite" to JsonPrimitive(false),
                            ),
                        ),
                    ),
                ),
            ),
        )
        val albumTaskDef = definition.task("启动游戏")!!.copy(
            name = AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY,
            entry = AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY,
            optionNames = emptyList(),
            pipelineOverride = albumBasePatch,
        )
        val defWithAlbum = definition.copy(tasks = definition.tasks + albumTaskDef)
        val result = RunPlanBuilder.build(
            definition = defWithAlbum,
            config = configWith(ConfiguredTask(AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY)),
            albumSyncCheckpoint = AlbumSyncCheckpoint(category = "fish", pageIndex = 4),
        ) as RunPlanResult.Success

        val runtimeTask = result.plan.tasks.single()
        assertEquals("PetitAlbumSync", runtimeTask.entry)
        val cap = runtimeTask.pipelineOverrides.single()[AlbumProgressStore.ALBUM_SYNC_SCAN_NODE]!!
            .jsonObject["custom_action_param"]!!
            .jsonObject
        assertEquals("all", cap["categories"]!!.jsonPrimitive.content)
        assertEquals("fish", cap["resume_category"]!!.jsonPrimitive.content)
        assertEquals("4", cap["resume_page"]!!.jsonPrimitive.content)
    }

    @Test
    fun `hybrid declarative tasks merge options with basePipelineNodes and inject _petit_stamp onto action nodes`() {
        val redeemUseBuiltin = OptionDefinition.Switch(
            name = "Redeem_UseBuiltin",
            label = "使用内置码",
            description = null,
            cases = listOf(
                OptionCaseDefinition(
                    name = "Yes",
                    label = "开启",
                    description = null,
                    pipelineOverride = JsonObject(
                        mapOf(
                            RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                                mapOf("custom_action_param" to JsonObject(mapOf("use_builtin" to JsonPrimitive(true)))),
                            ),
                        ),
                    ),
                    childOptionNames = emptyList(),
                ),
                OptionCaseDefinition(
                    name = "No",
                    label = "关闭",
                    description = null,
                    pipelineOverride = JsonObject(
                        mapOf(
                            RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                                mapOf("custom_action_param" to JsonObject(mapOf("use_builtin" to JsonPrimitive(false)))),
                            ),
                        ),
                    ),
                    childOptionNames = emptyList(),
                ),
            ),
            defaultCase = "Yes",
        )
        val redeemCustomCodes = OptionDefinition.Input(
            name = "Redeem_CustomCodes",
            label = "自定义码",
            description = null,
            fields = listOf(
                InputFieldDefinition(
                    name = "custom_codes",
                    label = "自定义码",
                    description = null,
                    default = "",
                    pipelineType = PipelineType.StringType,
                    verify = null,
                    patternMessage = null,
                ),
            ),
            pipelineOverride = JsonObject(
                mapOf(
                    RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                        mapOf("custom_action_param" to JsonObject(mapOf("custom_codes" to JsonPrimitive("{custom_codes}")))),
                    ),
                ),
            ),
        )
        val albumCategories = OptionDefinition.Select(
            name = "AlbumSync_Categories",
            label = "分类",
            description = null,
            cases = listOf(
                OptionCaseDefinition(
                    name = "creature",
                    label = "生物",
                    description = null,
                    pipelineOverride = JsonObject(
                        mapOf(
                            AlbumProgressStore.ALBUM_SYNC_SCAN_NODE to JsonObject(
                                mapOf("custom_action_param" to JsonObject(mapOf("categories" to JsonPrimitive("creature")))),
                            ),
                        ),
                    ),
                    childOptionNames = emptyList(),
                ),
            ),
            defaultCase = "creature",
        )
        val baseTask = definition.task("启动游戏")!!
        val redeemTaskDef = baseTask.copy(
            name = "PetitRedeemCodes",
            entry = "PetitRedeemCodes",
            optionNames = listOf("Redeem_UseBuiltin", "Redeem_CustomCodes"),
            pipelineOverride = JsonObject(emptyMap()),
        )
        val albumTaskDef = baseTask.copy(
            name = AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY,
            entry = AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY,
            optionNames = listOf("AlbumSync_Categories"),
            pipelineOverride = JsonObject(emptyMap()),
        )
        val defHybrid = definition.copy(
            tasks = definition.tasks + redeemTaskDef + albumTaskDef,
            options = definition.options + mapOf(
                "Redeem_UseBuiltin" to redeemUseBuiltin,
                "Redeem_CustomCodes" to redeemCustomCodes,
                "AlbumSync_Categories" to albumCategories,
            ),
        )
        val baseNodes = mapOf(
            "PetitRedeemCodes" to JsonObject(
                mapOf("recognition" to JsonPrimitive("DirectHit"), "action" to JsonPrimitive("DoNothing")),
            ),
            RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                mapOf(
                    "recognition" to JsonPrimitive("DirectHit"),
                    "action" to JsonPrimitive("Custom"),
                    "custom_action" to JsonPrimitive("PetitRedeemCodes"),
                    "custom_action_param" to JsonObject(
                        mapOf("use_builtin" to JsonPrimitive(true), "custom_codes" to JsonPrimitive("")),
                    ),
                ),
            ),
            "PetitAlbumSync" to JsonObject(
                mapOf("recognition" to JsonPrimitive("DirectHit"), "action" to JsonPrimitive("DoNothing")),
            ),
            AlbumProgressStore.ALBUM_SYNC_SCAN_NODE to JsonObject(
                mapOf(
                    "recognition" to JsonPrimitive("DirectHit"),
                    "action" to JsonPrimitive("Custom"),
                    "custom_action" to JsonPrimitive("PetitAlbumSync"),
                    "custom_action_param" to JsonObject(
                        mapOf(
                            "categories" to JsonPrimitive("all"),
                            "speed" to JsonPrimitive(1),
                            "max_pages_per_category" to JsonPrimitive(36),
                            "overwrite" to JsonPrimitive(false),
                        ),
                    ),
                ),
            ),
        )

        val result = RunPlanBuilder.build(
            definition = defHybrid,
            config = configWith(
                ConfiguredTask(
                    taskName = "PetitRedeemCodes",
                    optionValues = mapOf(
                        "Redeem_UseBuiltin" to OptionValue.SingleCase("No"),
                        "Redeem_CustomCodes" to OptionValue.Inputs(mapOf("custom_codes" to "OPT01")),
                    ),
                ),
                ConfiguredTask(
                    taskName = AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY,
                    optionValues = mapOf("AlbumSync_Categories" to OptionValue.SingleCase("creature")),
                ),
            ),
            basePipelineNodes = baseNodes,
            redeemInjection = RedeemCodeRunInjection(
                onlineCodesCsv = "ONLINE01",
                customCodesCsv = "STORE02",
                skipCodesCsv = "SKIP01",
            ),
            albumSyncCheckpoint = AlbumSyncCheckpoint(category = "insect", pageIndex = 5),
        ) as RunPlanResult.Success

        val stamps = RunPlanBuilder.buildTaskConfigStamps(
            sessionId = "sess-h4",
            plan = result.plan,
            basePipelineNodes = baseNodes,
        )
        assertEquals(2, stamps.size)

        // 1) PetitRedeemCodes：stamp 期待回执且注入到 PetitRedeemCodes_RunLoop，严禁落到 DoNothing 入口
        val redeemTask = result.plan.tasks[0]
        val redeemStamp = stamps[0]
        assertEquals("PetitRedeemCodes", redeemStamp.entryNode)
        assertEquals("PetitRedeemCodes", redeemStamp.action)
        assertTrue(redeemStamp.expectsAck)
        assertTrue(redeemStamp.semanticHash.isNotBlank())
        val stampedRedeem = PiPipelineDeepMerger.injectStampIntoOverrides(
            baseNodes = baseNodes,
            entryNode = RunPlanBuilder.actionParamNodeForEntry(redeemTask.entry),
            mergedOverrides = redeemTask.pipelineOverrides,
            stamp = redeemStamp,
        ).single()
        assertNull(stampedRedeem["PetitRedeemCodes"])
        val redeemCap = stampedRedeem[RunPlanBuilder.REDEEM_ACTION_NODE]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(false, redeemCap["use_builtin"]!!.jsonPrimitive.boolean)
        assertEquals("OPT01,STORE02", redeemCap["custom_codes"]!!.jsonPrimitive.content)
        assertEquals("ONLINE01", redeemCap["online_codes"]!!.jsonPrimitive.content)
        assertEquals("SKIP01", redeemCap["skip_codes"]!!.jsonPrimitive.content)
        val redeemStampObj = redeemCap[PiPipelineDeepMerger.PETIT_STAMP_PARAM_KEY]!!.jsonObject
        assertEquals("PetitRedeemCodes", redeemStampObj["action"]!!.jsonPrimitive.content)
        assertEquals("PetitRedeemCodes", redeemStampObj["entryNode"]!!.jsonPrimitive.content)

        // 2) PetitAlbumSync：保留基础 speed/max_pages_per_category，合并 option + 断点并注戳到 PetitAlbumSync_ScanLoop
        val albumTask = result.plan.tasks[1]
        val albumStamp = stamps[1]
        assertEquals("PetitAlbumSync", albumStamp.entryNode)
        assertEquals("PetitAlbumSync", albumStamp.action)
        assertTrue(albumStamp.expectsAck)
        assertTrue(albumStamp.semanticHash.isNotBlank())
        val stampedAlbum = PiPipelineDeepMerger.injectStampIntoOverrides(
            baseNodes = baseNodes,
            entryNode = RunPlanBuilder.actionParamNodeForEntry(albumTask.entry),
            mergedOverrides = albumTask.pipelineOverrides,
            stamp = albumStamp,
        ).single()
        assertNull(stampedAlbum["PetitAlbumSync"])
        val albumCap = stampedAlbum[AlbumProgressStore.ALBUM_SYNC_SCAN_NODE]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals("creature", albumCap["categories"]!!.jsonPrimitive.content)
        assertEquals("1", albumCap["speed"]!!.jsonPrimitive.content)
        assertEquals("36", albumCap["max_pages_per_category"]!!.jsonPrimitive.content)
        assertEquals("insect", albumCap["resume_category"]!!.jsonPrimitive.content)
        assertEquals("5", albumCap["resume_page"]!!.jsonPrimitive.content)
        val albumStampObj = albumCap[PiPipelineDeepMerger.PETIT_STAMP_PARAM_KEY]!!.jsonObject
        assertEquals("PetitAlbumSync", albumStampObj["action"]!!.jsonPrimitive.content)
        assertEquals("PetitAlbumSync", albumStampObj["entryNode"]!!.jsonPrimitive.content)

        // 3) 畸形非对象 custom_action_param 落在 PetitRedeemCodes_RunLoop 时必须被前置拦截
        val malformedTask = redeemTaskDef.copy(
            optionNames = emptyList(),
            pipelineOverride = JsonObject(
                mapOf(
                    RunPlanBuilder.REDEEM_ACTION_NODE to JsonObject(
                        mapOf("custom_action_param" to JsonPrimitive("broken-not-object")),
                    ),
                ),
            ),
        )
        val malformedResult = RunPlanBuilder.build(
            definition = defHybrid.copy(tasks = definition.tasks + malformedTask),
            config = configWith(ConfiguredTask("PetitRedeemCodes")),
            basePipelineNodes = baseNodes,
        )
        assertTrue(malformedResult is RunPlanResult.Invalid)
    }

    @Test
    fun `AR-041 invalid route option survives pruneObsoleteEntries and fails RunPlanBuilder validation without default fallback`() {
        val emptyObj = JsonObject(emptyMap())
        val woodRoute = OptionDefinition.Select(
            name = "Wood_RouteStyle",
            label = "路线方案",
            description = null,
            cases = listOf(
                OptionCaseDefinition("white_line", "耕种土路+白线", null, emptyObj, emptyList()),
                OptionCaseDefinition("low_angle_backward", "低俯角倒走白线", null, emptyObj, emptyList()),
            ),
            defaultCase = "white_line",
        )
        val pondMaterial = OptionDefinition.Select(
            name = "PondFish_RouteMaterial",
            label = "路线材质",
            description = null,
            cases = listOf(
                OptionCaseDefinition("stone", "石路", null, emptyObj, emptyList()),
                OptionCaseDefinition("dirt", "土路", null, emptyObj, emptyList()),
            ),
            defaultCase = "stone",
        )
        val baseTask = definition.task("启动游戏")!!
        val woodTaskDef = baseTask.copy(
            name = "PetitAutoWoodcutting",
            entry = "PetitAutoWoodcutting",
            optionNames = listOf("Wood_RouteStyle"),
            pipelineOverride = emptyObj,
        )
        val pondTaskDef = baseTask.copy(
            name = "PetitInlandLakeFishing",
            entry = "PetitInlandLakeFishing",
            optionNames = listOf("PondFish_RouteMaterial"),
            pipelineOverride = emptyObj,
        )
        val defWithRoutes = definition.copy(
            tasks = definition.tasks + woodTaskDef + pondTaskDef,
            options = definition.options + mapOf(
                "Wood_RouteStyle" to woodRoute,
                "PondFish_RouteMaterial" to pondMaterial,
            ),
        )

        val invalidConfig = configWith(
            ConfiguredTask(
                taskName = "PetitAutoWoodcutting",
                enabled = true,
                optionValues = mapOf(
                    "Wood_RouteStyle" to OptionValue.SingleCase("expired_oak_route"),
                ),
            ),
            ConfiguredTask(
                taskName = "PetitInlandLakeFishing",
                enabled = true,
                optionValues = mapOf(
                    "PondFish_RouteMaterial" to OptionValue.SingleCase("expired_marble"),
                ),
            ),
        )

        // 先执行与 SessionViewModel 相同的自动清理，再编译执行计划：绝不得静默回退默认路线。
        val pruned = ConfigurationResolver.pruneObsoleteEntries(defWithRoutes, invalidConfig)
        val buildResult = RunPlanBuilder.build(defWithRoutes, pruned)
        assertTrue("Invalid route config must remain rejected after prune: $buildResult", buildResult is RunPlanResult.Invalid)
        val diagnostics = (buildResult as RunPlanResult.Invalid).diagnostics
        assertTrue("Expected diagnostic for Wood_RouteStyle", diagnostics.any { it.source == "task:PetitAutoWoodcutting" })
        assertTrue("Expected diagnostic for PondFish_RouteMaterial", diagnostics.any { it.source == "task:PetitInlandLakeFishing" })
        assertTrue("Expected both invalid protected controls reported", diagnostics.size >= 2)

        // 切换为合法路线值后应正常通过构建。
        val validConfig = configWith(
            ConfiguredTask(
                taskName = "PetitAutoWoodcutting",
                enabled = true,
                optionValues = mapOf(
                    "Wood_RouteStyle" to OptionValue.SingleCase("low_angle_backward"),
                ),
            ),
            ConfiguredTask(
                taskName = "PetitInlandLakeFishing",
                enabled = true,
                optionValues = mapOf(
                    "PondFish_RouteMaterial" to OptionValue.SingleCase("dirt"),
                ),
            ),
        )
        assertTrue(RunPlanBuilder.build(defWithRoutes, validConfig) is RunPlanResult.Success)
    }

    @Test
    fun `PetitRecipeExplore injects backpack excluded_items and crab_guard_enabled without overriding explicit config`() {
        val emptyObj = JsonObject(emptyMap())
        val planJsonOption = OptionDefinition.Input(
            name = "RecipeExplore_PlanJson",
            label = "探索配置 JSON",
            description = null,
            fields = listOf(
                InputFieldDefinition(
                    name = "plan_json",
                    label = "探索配置 JSON",
                    description = null,
                    default = "",
                    pipelineType = PipelineType.StringType,
                    verify = null,
                    patternMessage = null,
                ),
            ),
            pipelineOverride = JsonObject(
                mapOf(
                    "PetitRecipeExplore" to JsonObject(
                        mapOf("custom_action_param" to JsonObject(mapOf("plan_json" to JsonPrimitive("{plan_json}")))),
                    ),
                ),
            ),
        )
        val baseTask = definition.task("启动游戏")!!
        val exploreTaskDef = baseTask.copy(
            name = "PetitRecipeExplore",
            entry = "PetitRecipeExplore",
            optionNames = listOf("RecipeExplore_PlanJson"),
            pipelineOverride = emptyObj,
        )
        val defWithExplore = definition.copy(
            tasks = definition.tasks + exploreTaskDef,
            options = definition.options + ("RecipeExplore_PlanJson" to planJsonOption),
        )
        val backpack = CookingBackpackState(
            crabGuardEnabled = false,
            excludedItems = listOf("30161", " 41002 ", "30161"),
        )

        // 1. 任务列表直接启动（无 plan_json）：自动注入顶层 excluded_items 与 crab_guard_enabled
        val fromListRes = RunPlanBuilder.build(
            definition = defWithExplore,
            config = configWith(ConfiguredTask("PetitRecipeExplore")),
            cookingBackpackState = backpack,
        )
        assertTrue(fromListRes is RunPlanResult.Success)
        val fromListCap = (fromListRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()["PetitRecipeExplore"]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(false, fromListCap["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertEquals(
            listOf("30161", "41002"),
            fromListCap["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content },
        )

        // 2. 携带部分 plan_json（未声明 excluded_items / crab_guard_enabled）：补齐缺失字段
        val partialRes = RunPlanBuilder.build(
            definition = defWithExplore,
            config = configWith(
                ConfiguredTask(
                    taskName = "PetitRecipeExplore",
                    optionValues = mapOf(
                        "RecipeExplore_PlanJson" to OptionValue.Inputs(
                            mapOf("plan_json" to """{"mode":"current","reserve":2}"""),
                        ),
                    ),
                ),
            ),
            cookingBackpackState = backpack,
        )
        assertTrue(partialRes is RunPlanResult.Success)
        val partialCap = (partialRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()["PetitRecipeExplore"]!!.jsonObject["custom_action_param"]!!.jsonObject
        val partialInner = AppJson.Lenient.parseToJsonElement(partialCap["plan_json"]!!.jsonPrimitive.content).jsonObject
        assertEquals("current", partialInner["mode"]!!.jsonPrimitive.content)
        assertEquals(false, partialInner["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertEquals(
            listOf("30161", "41002"),
            partialInner["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content },
        )

        // 3. plan_json 已显式声明 excluded_items 与 crab_guard_enabled：严禁覆盖用户显式配置
        val explicitRes = RunPlanBuilder.build(
            definition = defWithExplore,
            config = configWith(
                ConfiguredTask(
                    taskName = "PetitRecipeExplore",
                    optionValues = mapOf(
                        "RecipeExplore_PlanJson" to OptionValue.Inputs(
                            mapOf(
                                "plan_json" to """{"mode":"pending","crab_guard_enabled":true,"excluded_items":["99999"]}""",
                            ),
                        ),
                    ),
                ),
            ),
            cookingBackpackState = backpack,
        )
        assertTrue(explicitRes is RunPlanResult.Success)
        val explicitCap = (explicitRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()["PetitRecipeExplore"]!!.jsonObject["custom_action_param"]!!.jsonObject
        val explicitInner = AppJson.Lenient.parseToJsonElement(explicitCap["plan_json"]!!.jsonPrimitive.content).jsonObject
        assertEquals(true, explicitInner["crab_guard_enabled"]!!.jsonPrimitive.boolean)
        assertEquals(
            listOf("99999"),
            explicitInner["excluded_items"]!!.jsonArray.map { it.jsonPrimitive.content },
        )

        // 4. 畸形 plan_json 保持原样交由 C++ fail-closed 拦截
        val malformedRes = RunPlanBuilder.build(
            definition = defWithExplore,
            config = configWith(
                ConfiguredTask(
                    taskName = "PetitRecipeExplore",
                    optionValues = mapOf(
                        "RecipeExplore_PlanJson" to OptionValue.Inputs(mapOf("plan_json" to "{not-valid-json")),
                    ),
                ),
            ),
            cookingBackpackState = backpack,
        )
        assertTrue(malformedRes is RunPlanResult.Success)
        val malformedCap = (malformedRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()["PetitRecipeExplore"]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals("{not-valid-json", malformedCap["plan_json"]!!.jsonPrimitive.content)
    }
}
