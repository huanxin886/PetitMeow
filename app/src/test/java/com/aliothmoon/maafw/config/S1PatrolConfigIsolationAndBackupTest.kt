package com.aliothmoon.maafw.config

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import androidx.datastore.core.CorruptionException
import com.aliothmoon.maafw.config.backup.BackupAppInfo
import com.aliothmoon.maafw.config.backup.ConfigApplyResult
import com.aliothmoon.maafw.config.backup.ConfigBackupCodec
import com.aliothmoon.maafw.config.backup.ConfigBackupService
import com.aliothmoon.maafw.config.backup.ConfigExportResult
import com.aliothmoon.maafw.config.backup.ConfigImport
import com.aliothmoon.maafw.config.backup.ConfigReadResult
import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.InputFieldDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TemplateTask
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.schedule.ScheduleStrategyStore
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.github.huanxin886.petitmeow.core.pi.ConfigDualCorruptionException
import io.github.huanxin886.petitmeow.core.pi.ConfigMirrorWriteException
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.mockk.coEvery
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.runs
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.file.Files
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

/** S1 纯巡逻配置隔离、无地图开关透传、运行摘要与备份双损坏保护回归测试。 */
class S1PatrolConfigIsolationAndBackupTest {

    @After
    fun tearDown() {
        ConfigStorageHealthRegistry.resetForTest()
    }

    private fun patrolProjectDefinition(
        templateSetsPatrolOnly: Boolean = false,
    ): ProjectDefinition {
        val patrolOnPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_only":true}}}""",
        ) as JsonObject
        val patrolOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_only":false}}}""",
        ) as JsonObject
        val useMapOnPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_map":true}}}""",
        ) as JsonObject
        val useMapOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_map":false}}}""",
        ) as JsonObject
        val sprintOnPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"continuous_sprint":true}}}""",
        ) as JsonObject
        val sprintOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"continuous_sprint":false}}}""",
        ) as JsonObject
        val modeLoopPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_mode":"loop"}}}""",
        ) as JsonObject
        val modeOneWayPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_mode":"one_way"}}}""",
        ) as JsonObject
        val minutesPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_minutes":"{patrol_minutes}"}}}""",
        ) as JsonObject
        val catchesPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"max_catches":"{max_catches}"}}}""",
        ) as JsonObject
        val onnxOnPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_onnx":true}}}""",
        ) as JsonObject
        val onnxOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_onnx":false}}}""",
        ) as JsonObject

        val templateOptions = buildMap<String, OptionValue> {
            put("CoastalFish_PatrolMode", OptionValue.SingleCase("loop"))
            if (templateSetsPatrolOnly) {
                put("CoastalFish_PatrolOnly", OptionValue.SingleCase("on"))
            }
        }

        return ProjectDefinition(
            name = "PetitMeow",
            version = "0.4.0",
            controllers = listOf(ControllerDefinition(name = "petit_android", label = "Shizuku/Root")),
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("./resource"))),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    label = "海岸巡逻海钓",
                    description = null,
                    groups = emptyList(),
                    optionNames = listOf(
                        "CoastalFish_MaxCatches",
                        "CoastalFish_PatrolMinutes",
                        "CoastalFish_PatrolOnly",
                        "CoastalFish_UseMap",
                        "CoastalFish_ContinuousSprint",
                        "CoastalFish_PatrolMode",
                        "CoastalFish_UseOnnx",
                    ),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = listOf("petit_android"),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ),
            groups = emptyList(),
            options = mapOf(
                "CoastalFish_MaxCatches" to OptionDefinition.Input(
                    name = "CoastalFish_MaxCatches",
                    label = "目标钓获数",
                    description = null,
                    fields = listOf(
                        InputFieldDefinition(
                            name = "max_catches",
                            label = "条数",
                            default = "20",
                            pipelineType = PipelineType.IntType,
                            verify = Regex("^([0-9]|[1-9][0-9]|1[0-9][0-9]|200)$"),
                            patternMessage = null,
                            description = null,
                        ),
                    ),
                    pipelineOverride = catchesPatch,
                ),
                "CoastalFish_PatrolMinutes" to OptionDefinition.Input(
                    name = "CoastalFish_PatrolMinutes",
                    label = "巡逻时长",
                    description = null,
                    fields = listOf(
                        InputFieldDefinition(
                            name = "patrol_minutes",
                            label = "分钟",
                            default = "15",
                            pipelineType = PipelineType.IntType,
                            verify = Regex("^([1-9]|[1-9][0-9]|1[0-7][0-9]|180)$"),
                            patternMessage = null,
                            description = null,
                        ),
                    ),
                    pipelineOverride = minutesPatch,
                ),
                "CoastalFish_PatrolOnly" to OptionDefinition.Switch(
                    name = "CoastalFish_PatrolOnly",
                    label = "仅来回巡海",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("off", "关闭", null, patrolOffPatch, emptyList()),
                        OptionCaseDefinition("on", "开启", null, patrolOnPatch, emptyList()),
                    ),
                    defaultCase = "on",
                ),
                "CoastalFish_UseMap" to OptionDefinition.Switch(
                    name = "CoastalFish_UseMap",
                    label = "使用地图定位",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("on", "开启", null, useMapOnPatch, emptyList()),
                        OptionCaseDefinition("off", "关闭（纯海岸视觉）", null, useMapOffPatch, emptyList()),
                    ),
                    defaultCase = "on",
                ),
                "CoastalFish_ContinuousSprint" to OptionDefinition.Switch(
                    name = "CoastalFish_ContinuousSprint",
                    label = "持续疾跑",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("on", "开启", null, sprintOnPatch, emptyList()),
                        OptionCaseDefinition("off", "关闭", null, sprintOffPatch, emptyList()),
                    ),
                    defaultCase = "on",
                ),
                "CoastalFish_PatrolMode" to OptionDefinition.Select(
                    name = "CoastalFish_PatrolMode",
                    label = "巡逻模式",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("loop", "往返", null, modeLoopPatch, emptyList()),
                        OptionCaseDefinition("one_way", "单程", null, modeOneWayPatch, emptyList()),
                    ),
                    defaultCase = "loop",
                ),
                "CoastalFish_UseOnnx" to OptionDefinition.Switch(
                    name = "CoastalFish_UseOnnx",
                    label = "使用 ONNX",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("on", "开启", null, onnxOnPatch, emptyList()),
                        OptionCaseDefinition("off", "关闭", null, onnxOffPatch, emptyList()),
                    ),
                    defaultCase = "on",
                ),
            ),
            templates = listOf(
                ConfigurationTemplate(
                    name = "CoastalFishing",
                    label = "海岸巡逻海钓",
                    description = null,
                    tasks = listOf(
                        TemplateTask(
                            taskName = "PetitCoastalFishing",
                            enabled = true,
                            optionValues = templateOptions,
                        ),
                    ),
                ),
                ConfigurationTemplate(
                    name = "CoastalPatrolAcceptance",
                    label = "海岸纯巡逻验收",
                    description = null,
                    tasks = listOf(
                        TemplateTask(
                            taskName = "PetitCoastalFishing",
                            enabled = true,
                            optionValues = mapOf(
                                "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("on"),
                                "CoastalFish_PatrolMode" to OptionValue.SingleCase("loop"),
                            ),
                        ),
                    ),
                ),
            ),
        )
    }

    @Test
    fun historicalRememberedPatrolOnlyOffDoesNotPolluteNewAcceptanceOrTemplateConfig() {
        val definition = patrolProjectDefinition(templateSetsPatrolOnly = false)
        val remembered = mapOf(
            "PetitCoastalFishing" to mapOf(
                "CoastalFish_PatrolOnly" to OptionValue.SingleCase("off"),
                "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
            ),
        )
        val legacyExisting = RunConfiguration(
            id = RunConfigurationId("legacy-normal"),
            name = "历史正常海钓",
            tasks = listOf(
                ConfiguredTask(
                    taskName = "PetitCoastalFishing",
                    enabled = true,
                    optionValues = mapOf(
                        "CoastalFish_PatrolOnly" to OptionValue.SingleCase("off"),
                        "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
                    ),
                    instanceId = "legacy-inst-1",
                ),
            ),
        )

        val created = ConfigurationResolver.createFromTemplate(
            definition = definition,
            templateName = "CoastalFishing",
            configurationName = "海岸纯巡逻验收",
            rememberedTaskOptions = remembered,
        )
        assertNotNull(created)
        // 新建方案必须排除历史 remembered 的 patrol_only=off 与 continuous_sprint=off，显式锚定 PI 默认 on；其余记忆项照常继承
        assertEquals(
            OptionValue.SingleCase("on"),
            created!!.tasks.single().optionValues["CoastalFish_PatrolOnly"],
        )
        assertEquals(
            OptionValue.SingleCase("on"),
            created.tasks.single().optionValues["CoastalFish_ContinuousSprint"],
        )
        assertEquals(
            OptionValue.SingleCase("off"),
            created.tasks.single().optionValues["CoastalFish_UseMap"],
        )

        // 既有用户旧方案的原始选择绝不被改写
        val resolved = ConfigurationResolver.resolve(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(legacyExisting, created),
                activeConfigurationId = legacyExisting.id,
                rememberedTaskOptions = remembered,
            ),
        )
        val legacyActive = resolved.activeConfiguration!!
        val legacyPatrolEditor = legacyActive.tasks.single()
            .options.first { it.name == "CoastalFish_PatrolOnly" }
        assertEquals(OptionValue.SingleCase("off"), legacyPatrolEditor.value)
        val legacySprintEditor = legacyActive.tasks.single()
            .options.first { it.name == "CoastalFish_ContinuousSprint" }
        assertEquals(OptionValue.SingleCase("off"), legacySprintEditor.value)
    }

    @Test
    fun reAddTaskAndSameNameMultiInstanceIsolateOptionsAndPreserveLegacyScheme() {
        val definition = patrolProjectDefinition(templateSetsPatrolOnly = true)
        val remembered = mapOf(
            "PetitCoastalFishing" to mapOf(
                "CoastalFish_PatrolOnly" to OptionValue.SingleCase("off"),
                "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
            ),
        )

        // 新建/重新添加任务不继承历史 patrol_only=off / continuous_sprint=off，显式锁定 default=on
        val reAddedOptions = ConfigurationResolver.initialOptionsForNewTask(
            definition = definition,
            taskName = "PetitCoastalFishing",
            rememberedTaskOptions = remembered,
        )
        assertEquals(OptionValue.SingleCase("on"), reAddedOptions["CoastalFish_PatrolOnly"])
        assertEquals(OptionValue.SingleCase("on"), reAddedOptions["CoastalFish_ContinuousSprint"])
        assertEquals(OptionValue.SingleCase("off"), reAddedOptions["CoastalFish_UseMap"])

        // 同名多实例互不串扰：实例 A（纯巡逻+禁用地图+关闭疾跑+单程）、实例 B（纯巡逻+启用地图+开启疾跑+往返）
        val multiConfig = RunConfiguration(
            id = RunConfigurationId("multi-patrol"),
            name = "同名多实例验收",
            tasks = listOf(
                ConfiguredTask(
                    taskName = "PetitCoastalFishing",
                    enabled = true,
                    optionValues = mapOf(
                        "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                        "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                        "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
                        "CoastalFish_PatrolMode" to OptionValue.SingleCase("one_way"),
                        "CoastalFish_PatrolMinutes" to OptionValue.Inputs(mapOf("patrol_minutes" to "25")),
                    ),
                    customLabel = "无地图单程",
                    instanceId = "inst-no-map",
                ),
                ConfiguredTask(
                    taskName = "PetitCoastalFishing",
                    enabled = true,
                    optionValues = mapOf(
                        "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                        "CoastalFish_UseMap" to OptionValue.SingleCase("on"),
                        "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("on"),
                        "CoastalFish_PatrolMode" to OptionValue.SingleCase("loop"),
                        "CoastalFish_PatrolMinutes" to OptionValue.Inputs(mapOf("patrol_minutes" to "40")),
                    ),
                    customLabel = "带地图往返",
                    instanceId = "inst-with-map",
                ),
            ),
        )
        val result = RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(multiConfig),
                activeConfigurationId = multiConfig.id,
            ),
        )
        assertTrue("Expected Success, got $result", result is RunPlanResult.Success)
        val plan = (result as RunPlanResult.Success).plan
        assertEquals(2, plan.tasks.size)
        assertEquals("inst-no-map", plan.tasks[0].taskInstanceId)
        assertEquals("inst-with-map", plan.tasks[1].taskInstanceId)

        val paramA = plan.tasks[0].pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        val paramB = plan.tasks[1].pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertTrue(paramA["patrol_only"]!!.jsonPrimitive.boolean)
        assertFalse(paramA["use_map"]!!.jsonPrimitive.boolean)
        assertFalse(paramA["continuous_sprint"]!!.jsonPrimitive.boolean)
        assertEquals("one_way", paramA["patrol_mode"]!!.jsonPrimitive.content)
        assertTrue(paramB["patrol_only"]!!.jsonPrimitive.boolean)
        assertTrue(paramB["use_map"]!!.jsonPrimitive.boolean)
        assertTrue(paramB["continuous_sprint"]!!.jsonPrimitive.boolean)
        assertEquals("loop", paramB["patrol_mode"]!!.jsonPrimitive.content)
    }

    @Test
    fun saveRestartAndBackupImportPreserveAcceptanceOnAndLegacyOff() = runTest {
        val definition = patrolProjectDefinition(templateSetsPatrolOnly = true)
        val remembered = mapOf(
            "PetitCoastalFishing" to mapOf("CoastalFish_PatrolOnly" to OptionValue.SingleCase("off")),
        )
        val acceptance = ConfigurationResolver.createFromTemplate(
            definition = definition,
            templateName = "CoastalPatrolAcceptance",
            rememberedTaskOptions = remembered,
        )!!
        val legacy = RunConfiguration(
            id = RunConfigurationId("legacy-cfg"),
            name = "旧正常方案",
            tasks = listOf(
                ConfiguredTask(
                    taskName = "PetitCoastalFishing",
                    enabled = true,
                    optionValues = mapOf("CoastalFish_PatrolOnly" to OptionValue.SingleCase("off")),
                    instanceId = "legacy-task-1",
                ),
            ),
        )
        val beforeSave = UserConfiguration(
            initialized = true,
            configurations = listOf(legacy, acceptance),
            activeConfigurationId = acceptance.id,
            rememberedTaskOptions = remembered,
        )

        // 1. 保存并重启（序列化往返）
        val encoded = UserConfigurationSerializer.encodeEnvelopeText(beforeSave)
        val afterRestart = UserConfigurationSerializer.decodeEnvelopeText(encoded)
        assertEquals(
            OptionValue.SingleCase("on"),
            afterRestart.configuration(acceptance.id)!!.tasks.single().optionValues["CoastalFish_PatrolOnly"],
        )
        assertEquals(
            OptionValue.SingleCase("off"),
            afterRestart.configuration(acceptance.id)!!.tasks.single().optionValues["CoastalFish_UseMap"],
        )
        assertEquals(
            OptionValue.SingleCase("off"),
            afterRestart.configuration(legacy.id)!!.tasks.single().optionValues["CoastalFish_PatrolOnly"],
        )

        // 2. 导出备份并导入恢复
        val backup = ConfigBackupCodec.export(
            config = afterRestart,
            definition = definition,
            schedules = emptyList(),
            appSettings = emptyMap(),
            app = BackupAppInfo("io.github.huanxin886.petitmeow.next", "0.4.0"),
            exportedAt = 1_700_000_000_000L,
        )
        val store = InMemoryUserConfigurationStore(UserConfiguration(initialized = true))
        val scheduleStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns MutableStateFlow(true)
            every { strategies } returns MutableStateFlow(emptyList())
            coEvery { replaceAll(any()) } just runs
        }
        val service = ConfigBackupService(
            context = mockk(relaxed = true),
            configurationStore = store,
            scheduleStore = scheduleStore,
            alarms = mockk<ScheduleAlarmManager>(relaxed = true),
            appSettings = mockk<AppSettingsManager> {
                coEvery { portableSettings() } returns emptyMap()
                coEvery { importPortableSettings(any()) } just runs
            },
            projectRepository = FakeProjectRepository(ProjectState.Ready(definition, emptyList())),
            runnerPort = mockk<RunnerPort> { every { state } returns MutableStateFlow(RunnerState()) },
        )
        val readRes = service.parseText(ConfigBackupCodec.encode(backup))
        assertTrue(readRes is ConfigReadResult.Ready)
        assertEquals(ConfigApplyResult.Applied, service.apply((readRes as ConfigReadResult.Ready).import))

        val restoredAcceptance = store.current.configurations.first { it.name == "海岸纯巡逻验收" }
        val restoredLegacy = store.current.configurations.first { it.name == "旧正常方案" }
        assertEquals(OptionValue.SingleCase("on"), restoredAcceptance.tasks.single().optionValues["CoastalFish_PatrolOnly"])
        assertEquals(OptionValue.SingleCase("off"), restoredAcceptance.tasks.single().optionValues["CoastalFish_UseMap"])
        assertEquals(OptionValue.SingleCase("off"), restoredLegacy.tasks.single().optionValues["CoastalFish_PatrolOnly"])
    }

    @Test
    fun patrolRunSummaryDisplaysAllRequiredFieldsAndDoesNotFakeHugeCatchTarget() {
        val definition = patrolProjectDefinition(templateSetsPatrolOnly = true)
        val cfg = RunConfiguration(
            id = RunConfigurationId("accept-1"),
            name = "纯巡逻无地图验收",
            tasks = listOf(
                ConfiguredTask(
                    taskName = "PetitCoastalFishing",
                    enabled = true,
                    optionValues = mapOf(
                        "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                        "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                        "CoastalFish_PatrolMode" to OptionValue.SingleCase("one_way"),
                        "CoastalFish_PatrolMinutes" to OptionValue.Inputs(mapOf("patrol_minutes" to "20")),
                        "CoastalFish_MaxCatches" to OptionValue.Inputs(mapOf("max_catches" to "20")),
                        "CoastalFish_UseOnnx" to OptionValue.SingleCase("on"),
                    ),
                    instanceId = "accept-inst-1",
                ),
            ),
        )
        val plan = (RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(cfg),
                activeConfigurationId = cfg.id,
            ),
        ) as RunPlanResult.Success).plan

        // 绝不通过设置极大渔获目标（如 999999）伪装纯巡逻
        val param = plan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(20, param["max_catches"]!!.jsonPrimitive.int)
        assertTrue(param["patrol_only"]!!.jsonPrimitive.boolean)
        assertFalse(param["use_map"]!!.jsonPrimitive.boolean)

        val summary = RunPlanBuilder.summarizePatrolRun(
            plan = plan,
            touchBackendOverride = "Shizuku MultiTouch",
            actualModelOverride = "coastal_seg.onnx(sha256:abcd)",
        ).single()
        assertTrue(summary.patrolOnly)
        assertFalse(summary.useMap)
        assertTrue(summary.mapDisabled)
        assertTrue(summary.continuousSprint)
        assertEquals("one_way", summary.patrolMode)
        assertEquals("one_way", summary.patrolModeDisplay)
        assertEquals(1200, summary.effectivePatrolSeconds)
        assertEquals("20m", summary.effectiveLimitDisplay)
        assertFalse(summary.catchLimitActive)
        assertEquals("coastal_seg.onnx(sha256:abcd)", summary.actualModelSummary)
        assertEquals("Shizuku MultiTouch", summary.touchBackend)
        assertTrue(summary.semanticHash.length == 64)

        val line = summary.toDisplayLine()
        assertTrue(line.all { it.code < 128 })
        assertTrue(line.contains("patrol_only=on"))
        assertTrue(line.contains("map=disabled(coastal_vision)"))
        assertTrue(line.contains("sprint=on"))
        assertTrue(line.contains("mode=one_way"))
        assertTrue(line.contains("limit=20m"))
        assertTrue(line.contains("coastal_seg.onnx"))
        assertTrue(line.contains("Shizuku MultiTouch"))

        // 显式关闭持续疾跑时透传 continuous_sprint=false 并在语言无关摘要行输出 sprint=off
        val sprintOffCfg = cfg.copy(
            id = RunConfigurationId("accept-sprint-off"),
            tasks = listOf(
                cfg.tasks.single().copy(
                    optionValues = cfg.tasks.single().optionValues +
                        ("CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off")),
                    instanceId = "accept-inst-sprint-off",
                ),
            ),
        )
        val sprintOffPlan = (RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(sprintOffCfg),
                activeConfigurationId = sprintOffCfg.id,
            ),
        ) as RunPlanResult.Success).plan
        val sprintOffParam = sprintOffPlan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertFalse(sprintOffParam["continuous_sprint"]!!.jsonPrimitive.boolean)
        val sprintOffSummary = RunPlanBuilder.summarizePatrolRun(
            plan = sprintOffPlan,
            touchBackendOverride = "Shizuku MultiTouch",
        ).single()
        assertFalse(sprintOffSummary.continuousSprint)
        val sprintOffLine = sprintOffSummary.toDisplayLine()
        assertTrue(sprintOffLine.all { it.code < 128 })
        assertTrue(sprintOffLine.contains("sprint=off"))
    }

    @Test
    fun mirrorBackupWriteFailureIsVisibleAndDualCorruptionRefusesSilentOverwrite() = runTest {
        val dir = Files.createTempDirectory("s1-mirror-safety").toFile()
        try {
            val primary = dir.resolve("user_configuration.pb")
            val blockingDir = PiBackupMirror.backupFileFor(primary).apply { mkdirs() }
            assertTrue(blockingDir.isDirectory)

            var notifiedCode: String? = null
            val serializer = MirroringUserConfigurationSerializer(
                primaryFileProvider = { primary },
                onMirrorWriteFailure = { notifiedCode = it.errorCode },
            )
            try {
                serializer.writeTo(UserConfiguration(initialized = true), ByteArrayOutputStream())
                fail("Expected ConfigMirrorWriteException when .bak write fails")
            } catch (e: ConfigMirrorWriteException) {
                assertEquals(PiBackupMirror.ERROR_WRITE_FAILED, e.errorCode)
            }
            assertEquals(PiBackupMirror.ERROR_WRITE_FAILED, notifiedCode)
            assertEquals(PiBackupMirror.ERROR_WRITE_FAILED, ConfigStorageHealthRegistry.state.value.lastMirrorWriteErrorCode)
            assertEquals(1, ConfigStorageHealthRegistry.state.value.mirrorWriteFailureCount)

            // 主文件与 .bak 双损坏：绝不静默返回空 UserConfiguration 覆写用户原件
            blockingDir.delete()
            val primaryDamaged = "{damaged-primary"
            val backupDamaged = "{damaged-backup"
            primary.writeText(primaryDamaged, Charsets.UTF_8)
            PiBackupMirror.backupFileFor(primary).writeText(backupDamaged, Charsets.UTF_8)

            try {
                handleUserConfigurationCorruption(
                    primaryFile = primary,
                    corruption = CorruptionException("primary corrupt"),
                    clock = { 1_700_000_000_555L },
                )
                fail("Expected ConfigDualCorruptionException on dual corruption")
            } catch (e: ConfigDualCorruptionException) {
                assertNotNull(e.primaryQuarantineFile)
                assertNotNull(e.mirrorQuarantineFile)
                assertEquals(primaryDamaged, e.primaryQuarantineFile!!.readText(Charsets.UTF_8))
                assertEquals(backupDamaged, e.mirrorQuarantineFile!!.readText(Charsets.UTF_8))
            }
            assertTrue(ConfigStorageHealthRegistry.state.value.dualCorruptionDetected)
            assertEquals(primaryDamaged, primary.readText(Charsets.UTF_8))
            assertEquals(backupDamaged, PiBackupMirror.backupFileFor(primary).readText(Charsets.UTF_8))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun configBackupServiceExposesWriteFailureAndRollsBackOnRestoreError() = runTest {
        val definition = patrolProjectDefinition(templateSetsPatrolOnly = true)
        val initialId = RunConfigurationId("orig")
        val initialConfig = UserConfiguration(
            initialized = true,
            configurations = listOf(RunConfiguration(initialId, "保留原方案")),
            activeConfigurationId = initialId,
        )
        val store = InMemoryUserConfigurationStore(initialConfig)
        val scheduleStore = mockk<ScheduleStrategyStore> {
            every { isLoaded } returns MutableStateFlow(true)
            every { strategies } returns MutableStateFlow(emptyList())
            coEvery { replaceAll(any()) } throws IOException("schedule disk full")
        }
        val resolver = mockk<ContentResolver>(relaxed = true)
        val context = mockk<Context> { every { contentResolver } returns resolver }
        val service = ConfigBackupService(
            context = context,
            configurationStore = store,
            scheduleStore = scheduleStore,
            alarms = mockk<ScheduleAlarmManager>(relaxed = true),
            appSettings = mockk<AppSettingsManager> {
                coEvery { portableSettings() } returns emptyMap()
                coEvery { importPortableSettings(any()) } just runs
            },
            projectRepository = FakeProjectRepository(ProjectState.Ready(definition, emptyList())),
            runnerPort = mockk<RunnerPort> { every { state } returns MutableStateFlow(RunnerState()) },
        )

        // 1. 备份流不可用与写盘异常均显式可见，不静默吞掉
        val uriNullStream = mockk<Uri>()
        every { resolver.openOutputStream(uriNullStream, "wt") } returns null
        val nullStreamRes = service.exportDetailed(uriNullStream)
        assertTrue(nullStreamRes is ConfigExportResult.WriteFailed)
        assertEquals(ConfigBackupService.ERROR_OUTPUT_STREAM_UNAVAILABLE, (nullStreamRes as ConfigExportResult.WriteFailed).errorCode)
        assertEquals(ConfigBackupService.ERROR_OUTPUT_STREAM_UNAVAILABLE, service.lastFailure.value?.errorCode)

        val uriThrow = mockk<Uri>()
        every { resolver.openOutputStream(uriThrow, "wt") } throws IOException("no space left on device")
        assertNull(service.exportTo(uriThrow))
        assertEquals(ConfigBackupService.ERROR_EXPORT_WRITE_FAILED, service.lastFailure.value?.errorCode)
        assertTrue(service.lastFailure.value!!.message.contains("no space left on device"))

        // 2. 恢复中途失败必须回滚配置，绝不留下半截覆盖的用户配置
        val backup = ConfigBackupCodec.export(
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(RunConfiguration(RunConfigurationId("new"), "新备份")),
            ),
            definition = definition,
            schedules = emptyList(),
            appSettings = emptyMap(),
            app = BackupAppInfo("io.github.huanxin886.petitmeow.next", "0.4.0"),
            exportedAt = 0L,
        )
        assertEquals(ConfigApplyResult.Failed, service.apply(ConfigImport.Restore(backup)))
        assertEquals(initialConfig, store.current)
        assertEquals(ConfigBackupService.ERROR_APPLY_FAILED, service.lastFailure.value?.errorCode)
    }

    @Test
    fun realRepoResourcePiLoadsAcceptancePresetAndMatchesLockedGoldenSemanticHash() {
        val piRoot = File("../resource").takeIf { File(it, "interface.json").isFile }
            ?: File("resource")
        assertTrue("Expected repo resource/interface.json at ${piRoot.absolutePath}", File(piRoot, "interface.json").isFile)

        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val definition = (loaded as ProjectLoadResult.Ready).definition

        // 核对真实仓内 PI 已将 CoastalFish_ContinuousSprint 升级为三选一「跑步设置」（默认 smart）
        val sprintOption = definition.options[ConfigurationResolver.OPTION_COASTAL_CONTINUOUS_SPRINT] as? OptionDefinition.Select
        assertNotNull("Expected CoastalFish_ContinuousSprint to be OptionDefinition.Select", sprintOption)
        sprintOption!!
        assertEquals("跑步设置", sprintOption.label)
        assertEquals("smart", sprintOption.defaultCase)
        assertEquals(listOf("smart", "always", "off"), sprintOption.cases.map { it.name })
        assertEquals(listOf("智能疾跑（推荐）", "持续疾跑", "不疾跑"), sprintOption.cases.map { it.label })

        val poisonedRemembered = mapOf(
            "PetitCoastalFishing" to mapOf(
                "CoastalFish_PatrolOnly" to OptionValue.SingleCase("off"),
                "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
            ),
        )
        val acceptance = ConfigurationResolver.createFromTemplate(
            definition = definition,
            templateName = "CoastalPatrolAcceptance",
            rememberedTaskOptions = poisonedRemembered,
        )
        assertNotNull("Expected CoastalPatrolAcceptance template in repo resource/interface.json", acceptance)

        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))
        val baseCoastalParam = baseNodes["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals("smart", baseCoastalParam["sprint_mode"]!!.jsonPrimitive.content)
        assertTrue(baseCoastalParam["continuous_sprint"]!!.jsonPrimitive.boolean)

        val built = RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(acceptance!!),
                activeConfigurationId = acceptance.id,
                rememberedTaskOptions = poisonedRemembered,
            ),
            basePipelineNodes = baseNodes,
        )
        assertTrue("Expected RunPlanResult.Success, got $built", built is RunPlanResult.Success)
        val plan = (built as RunPlanResult.Success).plan

        // 验收方案仅启用进游与纯海岸巡逻，无领奖/采集/补给等干扰任务，跑步设置默认智能疾跑（smart）
        assertEquals(listOf("PetitStartApp", "PetitCoastalFishing"), plan.tasks.map { it.taskName })
        val coastalTask = plan.tasks.last()
        val param = coastalTask.pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertTrue(param["patrol_only"]!!.jsonPrimitive.boolean)
        assertFalse(param["use_map"]!!.jsonPrimitive.boolean)
        assertEquals("smart", param["sprint_mode"]!!.jsonPrimitive.content)
        assertTrue(param["continuous_sprint"]!!.jsonPrimitive.boolean)
        assertFalse(param["auto_claim_footprints"]!!.jsonPrimitive.boolean)
        assertFalse(param["auto_eat"]!!.jsonPrimitive.boolean)

        val golden =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":true,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""
        val stamps = RunPlanBuilder.buildTaskConfigStamps("sess-real-pi", plan, baseNodes)
        val coastalStamp = stamps.last()
        assertEquals(golden, coastalStamp.expectedSemanticJson)
        assertEquals("06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679", coastalStamp.semanticHash)
        assertEquals(
            PiPipelineDeepMerger.computeSemanticHash(Json.parseToJsonElement(golden) as JsonObject),
            coastalStamp.semanticHash,
        )
        val acceptanceSummary = RunPlanBuilder.summarizePatrolRun(plan).single()
        assertTrue(acceptanceSummary.continuousSprint)
        assertEquals("smart", acceptanceSummary.sprintMode)
        assertTrue(acceptanceSummary.toDisplayLine().contains("sprint=on"))
        assertTrue(acceptanceSummary.toDisplayLine().contains("sprint_mode=smart"))

        // 真实仓内 PI 切换持续疾跑（always）或加载老配置历史值 "on" 时，均透传 sprint_mode=always + continuous_sprint=true 且 16 键黄金哈希零漂移
        for ((caseName, cfgSuffix) in listOf("always" to "always", "on" to "legacy-on")) {
            val sprintAlwaysAcceptance = acceptance.copy(
                id = RunConfigurationId("real-pi-sprint-$cfgSuffix"),
                tasks = acceptance.tasks.map { task ->
                    if (task.taskName == "PetitCoastalFishing") {
                        task.copy(
                            optionValues = task.optionValues +
                                ("CoastalFish_ContinuousSprint" to OptionValue.SingleCase(caseName)),
                        )
                    } else {
                        task
                    }
                },
            )
            val sprintAlwaysPlan = (RunPlanBuilder.build(
                definition = definition,
                config = UserConfiguration(
                    initialized = true,
                    configurations = listOf(sprintAlwaysAcceptance),
                    activeConfigurationId = sprintAlwaysAcceptance.id,
                ),
                basePipelineNodes = baseNodes,
            ) as RunPlanResult.Success).plan
            val sprintAlwaysParam = sprintAlwaysPlan.tasks.last().pipelineOverrides.single()["PetitCoastalFishing"]!!
                .jsonObject["custom_action_param"]!!.jsonObject
            assertEquals("always", sprintAlwaysParam["sprint_mode"]!!.jsonPrimitive.content)
            assertTrue(sprintAlwaysParam["continuous_sprint"]!!.jsonPrimitive.boolean)
            val sprintAlwaysStamp = RunPlanBuilder.buildTaskConfigStamps("sess-real-pi-$cfgSuffix", sprintAlwaysPlan, baseNodes).last()
            assertEquals(golden, sprintAlwaysStamp.expectedSemanticJson)
            assertEquals("06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679", sprintAlwaysStamp.semanticHash)
            assertTrue(
                "configHash must distinguish smart vs always",
                coastalStamp.configHash != sprintAlwaysStamp.configHash,
            )
            val sprintAlwaysSummary = RunPlanBuilder.summarizePatrolRun(sprintAlwaysPlan).single()
            assertTrue(sprintAlwaysSummary.continuousSprint)
            assertEquals("always", sprintAlwaysSummary.sprintMode)
            assertTrue(sprintAlwaysSummary.toDisplayLine().contains("sprint_mode=always"))
        }

        // 真实仓内 PI 显式选择不疾跑（off）时准确输出 sprint_mode=off、continuous_sprint=false、sprint=off 与黄金串 2 哈希
        val sprintOffAcceptance = acceptance.copy(
            id = RunConfigurationId("real-pi-sprint-off"),
            tasks = acceptance.tasks.map { task ->
                if (task.taskName == "PetitCoastalFishing") {
                    task.copy(
                        optionValues = task.optionValues +
                            ("CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off")),
                    )
                } else {
                    task
                }
            },
        )
        val sprintOffPlan = (RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(sprintOffAcceptance),
                activeConfigurationId = sprintOffAcceptance.id,
            ),
            basePipelineNodes = baseNodes,
        ) as RunPlanResult.Success).plan
        val sprintOffParam = sprintOffPlan.tasks.last().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertEquals("off", sprintOffParam["sprint_mode"]!!.jsonPrimitive.content)
        assertFalse(sprintOffParam["continuous_sprint"]!!.jsonPrimitive.boolean)
        val goldenOff =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":false,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""
        val sprintOffStamp = RunPlanBuilder.buildTaskConfigStamps("sess-real-pi-off", sprintOffPlan, baseNodes).last()
        assertEquals(goldenOff, sprintOffStamp.expectedSemanticJson)
        assertEquals("bf08aa105b53e9ebf54143be5edb9ee2c069ed19b3fc479402b15e1914d563af", sprintOffStamp.semanticHash)
        val sprintOffSummary = RunPlanBuilder.summarizePatrolRun(sprintOffPlan).single()
        assertFalse(sprintOffSummary.continuousSprint)
        assertEquals("off", sprintOffSummary.sprintMode)
        assertTrue(sprintOffSummary.toDisplayLine().contains("sprint=off"))
        assertTrue(sprintOffSummary.toDisplayLine().contains("sprint_mode=off"))

        // 常规 CoastalFishing 预设在历史 remembered=on/off 下仍保持 patrol_only=false, use_map=true, sprint_mode=smart, continuous_sprint=true
        val poisonedRememberedForRegular = mapOf(
            "PetitCoastalFishing" to mapOf(
                "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
            ),
        )
        val coastalPreset = ConfigurationResolver.createFromTemplate(
            definition = definition,
            templateName = "CoastalFishing",
            rememberedTaskOptions = poisonedRememberedForRegular,
        )!!
        val coastalBuilt = RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(coastalPreset),
                activeConfigurationId = coastalPreset.id,
            ),
            basePipelineNodes = baseNodes,
        ) as RunPlanResult.Success
        val presetParam = coastalBuilt.plan.tasks.first { it.taskName == "PetitCoastalFishing" }
            .pipelineOverrides.single()["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertFalse(presetParam["patrol_only"]!!.jsonPrimitive.boolean)
        assertTrue(presetParam["use_map"]!!.jsonPrimitive.boolean)
        assertEquals("smart", presetParam["sprint_mode"]!!.jsonPrimitive.content)
        assertTrue(presetParam["continuous_sprint"]!!.jsonPrimitive.boolean)
    }
}
