package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore.Companion.MODULE_CONFIG_ACK
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.util.Collections
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestCoroutineScheduler
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** S1 首次触控前硬拒绝、v2 配置回执关联与异常（重复/错实例/乱序/超时/回落）回归测试。 */
@OptIn(ExperimentalCoroutinesApi::class)
class S1ConfigAckAndPreTouchGateTest {

    private val testDispatcher = StandardTestDispatcher()

    private class CapturingRunnerPort : RunnerPort {
        private val _state = MutableStateFlow(RunnerState(phase = RunnerPhase.Idle))
        override val state: StateFlow<RunnerState> = _state
        private val _events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
        override val events: Flow<RunnerEventEnvelope> = _events

        val startedPlans = mutableListOf<Pair<String, RunPlan>>()
        val stopCount = AtomicInteger(0)
        val failureStops = Collections.synchronizedList(mutableListOf<Triple<String, String, StopOrigin>>())

        override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
            startedPlans += executionId to plan
            _state.value = RunnerState(phase = RunnerPhase.Running)
            return RunnerCommandResult.Accepted
        }

        override suspend fun stop(): RunnerCommandResult {
            stopCount.incrementAndGet()
            _state.value = RunnerState(
                phase = RunnerPhase.Idle,
                latestResult = ExecutionResult.Cancelled(emptyList()),
            )
            return RunnerCommandResult.Accepted
        }

        override suspend fun stopForFailure(
            errorCode: String,
            reason: String,
            stopOrigin: StopOrigin,
        ): RunnerCommandResult {
            failureStops += Triple(errorCode, reason, stopOrigin)
            _state.value = RunnerState(
                phase = RunnerPhase.Idle,
                latestResult = ExecutionResult.CompletedWithFailures(
                    taskResults = emptyList(),
                    errorCode = errorCode,
                    stopOrigin = stopOrigin,
                ),
            )
            return RunnerCommandResult.Accepted
        }

        fun finishNormally() {
            _state.value = RunnerState(
                phase = RunnerPhase.Idle,
                latestResult = ExecutionResult.Completed(emptyList()),
            )
        }

        fun emitEvent(envelope: RunnerEventEnvelope) {
            _events.tryEmit(envelope)
        }
    }

    private fun fakeLogStore(scheduler: TestCoroutineScheduler): Pair<SingleWriterLogStore, MutableList<LogEvent>> {
        val rows = Collections.synchronizedList(mutableListOf<LogEvent>())
        val backend = object : SqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun insertBatch(events: List<LogEvent>) {
                synchronized(rows) { rows += events }
            }
            override fun query(filter: LogQueryFilter): List<LogEvent> = synchronized(rows) { rows.toList() }
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = synchronized(rows) { rows.size }
            override fun close() = Unit
        }
        return SingleWriterLogStore(backend = backend, baseDispatcher = StandardTestDispatcher(scheduler)) to rows
    }

    private fun coastalDefinition(
        patrolOnPatchOverride: JsonObject? = null,
        useMapOffPatchOverride: JsonObject? = null,
        continuousSprintOnPatchOverride: JsonObject? = null,
    ): ProjectDefinition {
        val patrolOnPatch = patrolOnPatchOverride ?: (Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_only":true}}}""",
        ) as JsonObject)
        val patrolOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_only":false}}}""",
        ) as JsonObject
        val useMapOnPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_map":true}}}""",
        ) as JsonObject
        val useMapOffPatch = useMapOffPatchOverride ?: (Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"use_map":false}}}""",
        ) as JsonObject)
        val sprintOnPatch = continuousSprintOnPatchOverride ?: (Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"continuous_sprint":true}}}""",
        ) as JsonObject)
        val sprintOffPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"continuous_sprint":false}}}""",
        ) as JsonObject
        val modeLoopPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_mode":"loop"}}}""",
        ) as JsonObject
        return ProjectDefinition(
            name = "PetitMeow",
            version = "0.4.0",
            controllers = listOf(ControllerDefinition(name = "petit_android", label = "Shizuku")),
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("./resource"))),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    label = "海岸巡逻海钓",
                    description = null,
                    groups = emptyList(),
                    optionNames = listOf(
                        "CoastalFish_PatrolOnly",
                        "CoastalFish_UseMap",
                        "CoastalFish_ContinuousSprint",
                        "CoastalFish_PatrolMode",
                    ),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = listOf("petit_android"),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ),
            groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
            options = mapOf(
                "CoastalFish_PatrolOnly" to OptionDefinition.Switch(
                    name = "CoastalFish_PatrolOnly",
                    label = "仅巡逻",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("off", "关闭", null, patrolOffPatch, emptyList()),
                        OptionCaseDefinition("on", "开启", null, patrolOnPatch, emptyList()),
                    ),
                    defaultCase = "on",
                ),
                "CoastalFish_UseMap" to OptionDefinition.Switch(
                    name = "CoastalFish_UseMap",
                    label = "使用地图",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("on", "开启", null, useMapOnPatch, emptyList()),
                        OptionCaseDefinition("off", "关闭", null, useMapOffPatch, emptyList()),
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
                    ),
                    defaultCase = "loop",
                ),
            ),
            templates = emptyList(),
        )
    }

    private fun buildAckLine(ack: PiConfigAck): String {
        val json = Json { encodeDefaults = true; explicitNulls = false }
        return "${PiPipelineDeepMerger.PETIT_CONFIG_ACK_PREFIX} ${json.encodeToString(PiConfigAck.serializer(), ack)}"
    }

    @Test
    fun manualAndScheduledLaunchInjectV2StampAndPassUseMapAndPatrolOnly() = runTest(testDispatcher) {
        val def = coastalDefinition()
        val cfgId = RunConfigurationId("accept-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                activeResourceName = "default",
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "验收方案",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "accept-inst-1",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )

        // 手动启动
        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (manualExecId, manualPlan) = runner.startedPlans.last()
        val manualParam = manualPlan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertTrue(manualParam["patrol_only"]!!.jsonPrimitive.boolean)
        assertFalse(manualParam["use_map"]!!.jsonPrimitive.boolean)
        assertTrue(manualParam["continuous_sprint"]!!.jsonPrimitive.boolean)
        val stampObj = manualParam["_petit_stamp"]!!.jsonObject
        assertEquals(2, stampObj["schemaVersion"]!!.jsonPrimitive.int)
        assertEquals(manualExecId, stampObj["sessionId"]!!.jsonPrimitive.content)
        assertEquals("accept-inst-1", stampObj["taskInstanceId"]!!.jsonPrimitive.content)
        assertEquals("PetitCoastalFishing", stampObj["action"]!!.jsonPrimitive.content)
        assertEquals(1, stampObj["sequence"]!!.jsonPrimitive.int)
        assertTrue(stampObj["requirePatrolOnly"]!!.jsonPrimitive.boolean)
        assertEquals(
            "2cfcac940dbef077b22badd3f3807e9195998eb2fffebf0cea1570bd3db5b567",
            stampObj["semanticHash"]!!.jsonPrimitive.content,
        )
        runner.finishNormally()
        runCurrent()

        // 显式关闭持续疾跑时透传 continuous_sprint=false 且 semanticHash 精确对齐 16 键黄金串 2
        val sprintOffCfgId = RunConfigurationId("accept-cfg-sprint-off")
        val sprintOffStore = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                activeResourceName = "default",
                configurations = listOf(
                    RunConfiguration(
                        id = sprintOffCfgId,
                        name = "验收方案关闭疾跑",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                    "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "accept-inst-sprint-off",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = sprintOffCfgId,
            ),
        )
        val sprintOffRunner = CapturingRunnerPort()
        val sprintOffLauncher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = sprintOffStore,
            runnerPort = sprintOffRunner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )
        assertEquals(RunLaunchResult.Started, sprintOffLauncher.launch(RunTrigger.Manual))
        val (_, sprintOffPlan) = sprintOffRunner.startedPlans.single()
        val sprintOffParam = sprintOffPlan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        assertFalse(sprintOffParam["continuous_sprint"]!!.jsonPrimitive.boolean)
        assertEquals(
            "36034f48a530f19c8fbad9f1ac39c770b2b3de2c628fa1650065afbc61738aa5",
            sprintOffParam["_petit_stamp"]!!.jsonObject["semanticHash"]!!.jsonPrimitive.content,
        )
        sprintOffRunner.finishNormally()
        runCurrent()

        // 定时启动指定同一方案：同样完整透传与注戳
        val schedTrigger = RunTrigger.Schedule(strategyId = "sched-1")
        assertEquals(RunLaunchResult.Started, launcher.launch(schedTrigger, configurationId = cfgId))
        assertEquals(2, runner.startedPlans.size)
        val (_, schedPlan) = runner.startedPlans.last()
        val schedStamp = schedPlan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject["_petit_stamp"]!!.jsonObject
        assertEquals("accept-inst-1", schedStamp["taskInstanceId"]!!.jsonPrimitive.content)
        assertTrue(schedStamp["requirePatrolOnly"]!!.jsonPrimitive.boolean)
        runner.finishNormally()
        runCurrent()
    }

    @Test
    fun preTouchHardRejectsPatrolOnlyFalseWrongTypeFallbackAndDuplicateInstanceBeforeRunnerStart() = runTest(testDispatcher) {
        val cfgId = RunConfigurationId("cfg-reject")

        // 1. 注入 patrol_only=false 且纯巡逻锁开启 -> 首次触控前硬拒绝，runnerPort.start 调用 0 次
        run {
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(ProjectState.Ready(coastalDefinition(), emptyList())),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "注入关闭纯巡逻",
                                tasks = listOf(
                                    ConfiguredTask(
                                        taskName = "PetitCoastalFishing",
                                        enabled = true,
                                        optionValues = mapOf("CoastalFish_PatrolOnly" to OptionValue.SingleCase("off")),
                                        instanceId = "inst-bad-patrol",
                                    ),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
                requirePatrolOnlyLock = { true },
            )
            val outcome = launcher.launch(RunTrigger.Manual)
            assertTrue("Expected Blocked, got $outcome", outcome is RunLaunchResult.Blocked)
            val blocked = outcome as RunLaunchResult.Blocked
            assertEquals(BlockSource.Precheck(RunLauncher.CONFIG_PREFLIGHT_PRECHECK_ID), blocked.source)
            assertTrue((blocked.reason as UiText.Verbatim).value.contains(PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION))
            assertEquals(0, runner.startedPlans.size)
        }

        // 2. 注入错误类型（字符串 "false"）-> 在编译阶段即硬拒绝，0 次启动
        run {
            val badTypePatch = Json.parseToJsonElement(
                """{"PetitCoastalFishing":{"custom_action_param":{"patrol_only":"false"}}}""",
            ) as JsonObject
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(ProjectState.Ready(coastalDefinition(patrolOnPatchOverride = badTypePatch), emptyList())),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "错误类型",
                                tasks = listOf(
                                    ConfiguredTask(
                                        taskName = "PetitCoastalFishing",
                                        enabled = true,
                                        optionValues = mapOf("CoastalFish_PatrolOnly" to OptionValue.SingleCase("on")),
                                        instanceId = "inst-bad-type",
                                    ),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
            )
            val outcome = launcher.launch(RunTrigger.Manual)
            assertTrue("Expected Invalid, got $outcome", outcome is RunLaunchResult.Invalid)
            val msg = ((outcome as RunLaunchResult.Invalid).diagnostics.first().message as UiText.Verbatim).value
            assertTrue(msg.contains(PiConfigErrorCode.CONFIG_TYPE_MISMATCH))
            assertEquals(0, runner.startedPlans.size)
        }

        // 3. 显式 CoastalFish_UseMap=off 发生错误回落成 use_map=true -> 首次触控前硬拒绝
        run {
            val fallbackPatch = Json.parseToJsonElement(
                """{"PetitCoastalFishing":{"custom_action_param":{"use_map":true}}}""",
            ) as JsonObject
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(ProjectState.Ready(coastalDefinition(useMapOffPatchOverride = fallbackPatch), emptyList())),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "无地图错误回落",
                                tasks = listOf(
                                    ConfiguredTask(
                                        taskName = "PetitCoastalFishing",
                                        enabled = true,
                                        optionValues = mapOf(
                                            "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                            "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                        ),
                                        instanceId = "inst-bad-fallback",
                                    ),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
            )
            val outcome = launcher.launch(RunTrigger.Manual)
            assertTrue("Expected Blocked, got $outcome", outcome is RunLaunchResult.Blocked)
            val reason = ((outcome as RunLaunchResult.Blocked).reason as UiText.Verbatim).value
            assertTrue(reason.contains(PiConfigErrorCode.CONFIG_FALLBACK_REJECTED))
            assertEquals(0, runner.startedPlans.size)
        }

        // 4. 重复 taskInstanceId（实例串用风险）-> 首次触控前硬拒绝
        run {
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(ProjectState.Ready(coastalDefinition(), emptyList())),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "重复实例ID",
                                tasks = listOf(
                                    ConfiguredTask("PetitCoastalFishing", enabled = true, instanceId = "dup-id"),
                                    ConfiguredTask("PetitCoastalFishing", enabled = true, instanceId = "dup-id"),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
            )
            val outcome = launcher.launch(RunTrigger.Manual)
            assertTrue("Expected Invalid, got $outcome", outcome is RunLaunchResult.Invalid)
            assertEquals(0, runner.startedPlans.size)
        }

        // 5. 注入非法非布尔 continuous_sprint（字符串 "on"）-> 编译预检阶段硬拒绝 CONFIG_TYPE_MISMATCH，0 次启动
        run {
            val badSprintPatch = Json.parseToJsonElement(
                """{"PetitCoastalFishing":{"custom_action_param":{"continuous_sprint":"on"}}}""",
            ) as JsonObject
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(
                    ProjectState.Ready(coastalDefinition(continuousSprintOnPatchOverride = badSprintPatch), emptyList()),
                ),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "非法疾跑类型",
                                tasks = listOf(
                                    ConfiguredTask(
                                        taskName = "PetitCoastalFishing",
                                        enabled = true,
                                        optionValues = mapOf(
                                            "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                            "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("on"),
                                        ),
                                        instanceId = "inst-bad-sprint-type",
                                    ),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
            )
            val outcome = launcher.launch(RunTrigger.Manual)
            assertTrue("Expected Invalid, got $outcome", outcome is RunLaunchResult.Invalid)
            val msg = ((outcome as RunLaunchResult.Invalid).diagnostics.first().message as UiText.Verbatim).value
            assertTrue(msg.contains(PiConfigErrorCode.CONFIG_TYPE_MISMATCH))
            assertEquals(0, runner.startedPlans.size)
        }
    }

    @Test
    fun piConfigAckBusCorrelatesMultiInstanceAndHandlesDuplicateOutOfOrderWrongInstanceAndDrift() = runTest(testDispatcher) {
        val def = coastalDefinition()
        val cfgId = RunConfigurationId("multi-ack")
        val plan = (RunPlanBuilder.build(
            definition = def,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "双实例",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-1",
                            ),
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("on"),
                                ),
                                instanceId = "inst-2",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        ) as RunPlanResult.Success).plan

        val sessionId = "sess-multi-ack"
        val stamps = RunPlanBuilder.buildTaskConfigStamps(sessionId, plan)
        assertEquals(2, stamps.size)
        assertEquals("inst-1", stamps[0].taskInstanceId)
        assertEquals(1, stamps[0].sequence)
        assertEquals("inst-2", stamps[1].taskInstanceId)
        assertEquals(2, stamps[1].sequence)

        val events = mutableListOf<PiConfigAckEvent>()
        val hardRejects = mutableListOf<PiConfigAckEvent>()
        val (logStore, logRows) = fakeLogStore(testScheduler)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            onHardReject = { hardRejects += it },
        )
        val engaged = hook.engage(
            RunContext(
                trigger = RunTrigger.Manual,
                runMode = RunMode.BACKGROUND,
                plan = plan,
                journal = DiscardingRunJournal,
                executionId = sessionId,
            ),
        ) as EngageResult.Engaged

        // 1. 乱序（seq=2 在 seq=1 之前到达）-> 触发 OutOfOrder 硬拒绝
        val actual2 = Json.parseToJsonElement(stamps[1].expectedSemanticJson) as JsonObject
        val outOfOrderAck = PiConfigAck(
            schemaVersion = 2,
            sessionId = sessionId,
            taskInstanceId = "inst-2",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 2,
            appliedConfigHash = stamps[1].configHash,
            semanticHash = stamps[1].semanticHash,
            accepted = true,
            actualValues = actual2,
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(outOfOrderAck)))
        assertTrue(hardRejects.any { it is PiConfigAckEvent.OutOfOrder && it.errorCode == PiConfigErrorCode.CONFIG_ACK_OUT_OF_ORDER })

        // 2. 正常顺序 seq=1 到达 -> Verified；随后完全一致的重复包 -> 幂等 Duplicate（不追加硬拒绝）
        val actual1 = Json.parseToJsonElement(stamps[0].expectedSemanticJson) as JsonObject
        val validAck1 = PiConfigAck(
            schemaVersion = 2,
            sessionId = sessionId,
            taskInstanceId = "inst-1",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 1,
            appliedConfigHash = stamps[0].configHash,
            semanticHash = stamps[0].semanticHash,
            accepted = true,
            actualValues = actual1,
            appliedSummary = "patrol_only=true,use_map=false",
        )
        val rejectsBeforeValid1 = hardRejects.size
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(validAck1)))
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(validAck1)))
        assertEquals(rejectsBeforeValid1, hardRejects.size)

        // 3. 冲突重复包（同 seq=1 但 actualValues 漂移为 patrol_only=false）-> 硬拒绝
        val driftedActual = Json.parseToJsonElement(
            stamps[0].expectedSemanticJson.replace("\"patrol_only\":true", "\"patrol_only\":false"),
        ) as JsonObject
        val conflictingDup = validAck1.copy(
            semanticHash = PiPipelineDeepMerger.computeSemanticHash(driftedActual),
            actualValues = driftedActual,
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(conflictingDup)))
        assertEquals(rejectsBeforeValid1 + 1, hardRejects.size)
        assertTrue(hardRejects.last() is PiConfigAckEvent.Duplicate)

        // 4. 错实例串用（未知 taskInstanceId）-> WrongInstance 硬拒绝
        val wrongInstAck = validAck1.copy(taskInstanceId = "inst-foreign")
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(wrongInstAck)))
        assertTrue(hardRejects.last() is PiConfigAckEvent.WrongInstance)

        // 5. C++ 实际解析值回落 patrol_only=false（即使伪造了合法 semanticHash 也会被独立重算抓出）-> Rejected 硬拒绝
        val forgedHashAck2 = PiConfigAck(
            schemaVersion = 2,
            sessionId = sessionId,
            taskInstanceId = "inst-2",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 2,
            appliedConfigHash = stamps[1].configHash,
            semanticHash = stamps[1].semanticHash,
            accepted = true,
            actualValues = driftedActual,
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(forgedHashAck2)))
        assertTrue(hardRejects.last() is PiConfigAckEvent.Rejected)
        assertEquals(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH, hardRejects.last().errorCode)

        // continuous_sprint 在 C++ 侧漂移（true -> false）同样在 verifyAckOrThrow 被独立重算抓出 CONFIG_SEMANTIC_HASH_MISMATCH
        val sprintDriftedActual = Json.parseToJsonElement(
            stamps[1].expectedSemanticJson.replace("\"continuous_sprint\":true", "\"continuous_sprint\":false"),
        ) as JsonObject
        val sprintDriftAck2 = forgedHashAck2.copy(
            semanticHash = PiPipelineDeepMerger.computeSemanticHash(sprintDriftedActual),
            actualValues = sprintDriftedActual,
        )
        val driftErr = runCatching { PiPipelineDeepMerger.verifyAckOrThrow(stamps[1], sprintDriftAck2) }.exceptionOrNull()
        assertTrue(driftErr is io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException)
        assertEquals(
            PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
            (driftErr as io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException).errorCode,
        )

        // 6. 日志与 RunLogComposer 屏蔽协议行
        runCurrent()
        val composer = RunLogComposer(onMetric = null)
        assertNull(composer.compose(RunnerEvent.AgentOutput(buildAckLine(validAck1), fromStderr = false), 1L, 100L, RunLogContext()))
        assertTrue("Expected INFO ack for inst-1, logRows=$logRows", logRows.any { it.module == MODULE_CONFIG_ACK && it.level == LogLevel.INFO && it.taskId == "inst-1" })
        assertTrue("Expected ERROR semantic hash mismatch, logRows=$logRows", logRows.any { it.module == MODULE_CONFIG_ACK && it.level == LogLevel.ERROR && it.message.contains(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH) })

        engaged.release.invoke(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertFalse(PiConfigAckBus.hasSession(sessionId))
        assertTrue(events.isEmpty())
    }

    @Test
    fun ackTimeoutAndCppRejectTriggerAsyncStopWithoutBlockingEngage() = runTest(testDispatcher) {
        val def = coastalDefinition()
        val cfgId = RunConfigurationId("timeout-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "超时验收",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-timeout",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val (logStore, logRows) = fakeLogStore(testScheduler)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 50L,
        )
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = listOf(hook),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )

        // engage 与 launch 立即返回 Started（绝不阻塞同步 Action 等待回执日志）
        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        assertEquals(0, runner.stopCount.get())

        // 推进虚拟时间 60ms 仍未收到回执 -> 异步超时触发业务熔断 stopForFailure() 并记录 CONFIG_ACK_TIMEOUT，绝不调用用户取消 stop()
        advanceTimeBy(60L)
        runCurrent()
        assertEquals(0, runner.stopCount.get())
        assertEquals(1, runner.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_ACK_TIMEOUT, runner.failureStops.single().first)
        assertEquals(StopOrigin.BUSINESS_FAILURE, runner.failureStops.single().third)
        assertTrue(logRows.any { it.module == MODULE_CONFIG_ACK && it.level == LogLevel.ERROR && it.message.contains(PiConfigErrorCode.CONFIG_ACK_TIMEOUT) })

        // 再验证 C++ 本地首触前拒收（accepted=false）同样触发异步 stop()
        val runner2 = CapturingRunnerPort()
        val (logStore2, logRows2) = fakeLogStore(testScheduler)
        val hook2 = SqliteRunTelemetryHook(
            logStore = logStore2,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 5_000L,
        )
        val launcher2 = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner2,
            prechecks = emptyList(),
            hooks = listOf(hook2),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )
        assertEquals(RunLaunchResult.Started, launcher2.launch(RunTrigger.Manual))
        val (execId2, plan2) = runner2.startedPlans.single()
        val stamp2 = plan2.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject["_petit_stamp"]!!.jsonObject
        val cppRejectAck = PiConfigAck(
            schemaVersion = 2,
            sessionId = execId2,
            taskInstanceId = "inst-timeout",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 1,
            appliedConfigHash = stamp2["configHash"]!!.jsonPrimitive.content,
            semanticHash = stamp2["semanticHash"]!!.jsonPrimitive.content,
            accepted = false,
            rejectCode = PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION,
            rejectReason = "C++ pre-touch gate rejected patrol_only=false",
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(cppRejectAck)))
        runCurrent()
        assertEquals(0, runner2.stopCount.get())
        assertEquals(1, runner2.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION, runner2.failureStops.single().first)
        assertEquals(StopOrigin.BUSINESS_FAILURE, runner2.failureStops.single().third)
        assertNotNull(
            logRows2.firstOrNull {
                it.module == MODULE_CONFIG_ACK &&
                    it.level == LogLevel.ERROR &&
                    it.message.contains(PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION)
            },
        )
    }

    @Test
    fun precedingNonCustomTaskWithoutAckDoesNotFalseTriggerOutOfOrderOnCoastalFishingSeq2() = runTest(testDispatcher) {
        val baseDef = coastalDefinition()
        val defWithNonCustom = baseDef.copy(
            tasks = listOf(
                TaskDefinition(
                    name = "NonCustomPrep",
                    entry = "NonCustomPrepEntry",
                    label = "普通前置任务",
                    description = null,
                    groups = emptyList(),
                    optionNames = emptyList(),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = listOf("petit_android"),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ) + baseDef.tasks,
        )
        val cfgId = RunConfigurationId("mixed-seq-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "前置普通任务+纯巡逻",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "NonCustomPrep",
                                enabled = true,
                                instanceId = "inst-prep-1",
                            ),
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-coastal-2",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val (logStore, logRows) = fakeLogStore(testScheduler)
        val hardRejects = mutableListOf<PiConfigAckEvent>()
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 5_000L,
            onHardReject = { hardRejects += it },
        )
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(defWithNonCustom, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = listOf(hook),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )

        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (execId, dispatchedPlan) = runner.startedPlans.single()
        val prepTask = dispatchedPlan.tasks[0]
        val coastalTask = dispatchedPlan.tasks[1]

        // 普通任务不注戳且 expectsAck=false，巡逻任务 seq=2 携带合法 _petit_stamp
        assertTrue(prepTask.pipelineOverrides.isEmpty())
        val coastalParam = coastalTask.pipelineOverrides.single()["PetitCoastalFishing"]!!
            .jsonObject["custom_action_param"]!!.jsonObject
        val stampObj = coastalParam["_petit_stamp"]!!.jsonObject
        assertEquals(2, stampObj["sequence"]!!.jsonPrimitive.int)
        assertEquals("inst-coastal-2", stampObj["taskInstanceId"]!!.jsonPrimitive.content)

        val expectedStamps = RunPlanBuilder.buildTaskConfigStamps(execId, dispatchedPlan)
        assertFalse(expectedStamps[0].expectsAck)
        assertTrue(expectedStamps[1].expectsAck)

        val actualValues = Json.parseToJsonElement(expectedStamps[1].expectedSemanticJson) as JsonObject
        val ackSeq2 = PiConfigAck(
            schemaVersion = 2,
            sessionId = execId,
            taskInstanceId = "inst-coastal-2",
            taskName = "PetitCoastalFishing",
            action = "PetitCoastalFishing",
            sequence = 2,
            appliedConfigHash = stampObj["configHash"]!!.jsonPrimitive.content,
            semanticHash = stampObj["semanticHash"]!!.jsonPrimitive.content,
            accepted = true,
            actualValues = actualValues,
            appliedSummary = "patrol_only=true,use_map=false",
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(ackSeq2)))
        runCurrent()

        // 前置非自定义任务未发回执，seq=2 合法回执必须判 Verified，绝不误判 CONFIG_ACK_OUT_OF_ORDER 或触发 stop()
        assertTrue("Expected zero hard rejects, got $hardRejects", hardRejects.isEmpty())
        assertEquals(0, runner.stopCount.get())
        assertTrue(
            logRows.any {
                it.module == MODULE_CONFIG_ACK &&
                    it.level == LogLevel.INFO &&
                    it.taskId == "inst-coastal-2"
            },
        )
        runner.finishNormally()
        runCurrent()
    }

    @Test
    fun configSemanticHashMismatchStopsWithBusinessFailureNotUserCancel() = runTest(testDispatcher) {
        val navDef = ProjectDefinition(
            name = "PetitMeow",
            version = "0.4.0",
            controllers = listOf(ControllerDefinition(name = "petit_android", label = "Shizuku")),
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("./resource"))),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitIslandMapInit",
                    entry = "PetitIslandMapInit",
                    label = "初始化岛屿地图",
                    description = null,
                    groups = emptyList(),
                    optionNames = emptyList(),
                    pipelineOverride = Json.parseToJsonElement(
                        """
                        {
                          "PetitIslandMapInit": {
                            "custom_action_param": {
                              "top_inset_ratio": 0.0,
                              "tile_size_px": 32.0,
                              "overlap_ratio": 0.35
                            }
                          }
                        }
                        """.trimIndent(),
                    ) as JsonObject,
                    controllers = listOf("petit_android"),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ),
            groups = listOf(TaskGroupDefinition(name = "mapping", isUngrouped = false)),
            options = emptyMap(),
            templates = emptyList(),
        )
        val cfgId = RunConfigurationId("nav-map-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "建图测试",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitIslandMapInit",
                                enabled = true,
                                instanceId = "inst-map-1",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(navDef, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
        )

        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (execId, plan) = runner.startedPlans.single()
        val stamp = plan.tasks.single().pipelineOverrides.single()["PetitIslandMapInit"]!!
            .jsonObject["custom_action_param"]!!.jsonObject["_petit_stamp"]!!.jsonObject

        // 模拟 Agent 回传 CONFIG_SEMANTIC_HASH_MISMATCH（accepted=false）
        val mismatchAck = PiConfigAck(
            schemaVersion = 2,
            sessionId = execId,
            taskInstanceId = "inst-map-1",
            taskName = "PetitIslandMapInit",
            action = "PetitIslandMapInit",
            sequence = 1,
            appliedConfigHash = stamp["configHash"]!!.jsonPrimitive.content,
            semanticHash = "0000000000000000000000000000000000000000000000000000000000000000",
            accepted = false,
            rejectCode = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
            rejectReason = "semanticHash mismatch",
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(mismatchAck)))
        runCurrent()

        // 严禁走无参 stop() 记成 USER_CANCEL；必须通过 stopForFailure 锁定 BUSINESS_FAILURE 与 CONFIG_SEMANTIC_HASH_MISMATCH
        assertEquals(0, runner.stopCount.get())
        assertEquals(1, runner.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH, runner.failureStops.single().first)
        assertEquals(StopOrigin.BUSINESS_FAILURE, runner.failureStops.single().third)

        // 再验证 RunDispatchCoordinator 在业务硬拒收熔断后结算为 FAILED + BLOCKED，绝不误记为 USER_CANCEL / TASK_CANCELLED
        val coordinator = RunDispatchCoordinator(executionId = "exec-mismatch-1")
        val task1 = DispatchTaskSpec(index = 0, taskName = "PetitIslandMapInit", entry = "PetitIslandMapInit", taskInstanceId = "inst-1")
        val task2 = DispatchTaskSpec(index = 1, taskName = "PetitIslandMapUpdate", entry = "PetitIslandMapUpdate", taskInstanceId = "inst-2")
        coordinator.markBusinessFailureStopRequested(
            errorCode = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
            reason = "semanticHash mismatch",
            origin = StopOrigin.BUSINESS_FAILURE,
        )
        val settled1 = coordinator.settleExecutedTask(
            task = task1,
            frameworkStatus = com.aliothmoon.maafw.maa.MaaStatus.FAILED,
            receipt = null,
        )
        assertEquals(TaskOutcome.FAILED.name, settled1.outcome.outcome)
        assertFalse(settled1.outcome.cancelled)
        assertEquals(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH, settled1.outcome.errorCode)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, settled1.outcome.stopOrigin)

        val decision2 = coordinator.evaluateBeforeDispatch(task2)
        assertTrue(decision2 is DispatchDecision.BlockTask)
        val blocked2 = (decision2 as DispatchDecision.BlockTask).outcome
        assertEquals(TaskOutcome.BLOCKED.name, blocked2.outcome)
        assertEquals(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH, blocked2.errorCode)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, blocked2.stopOrigin)

        val summary = coordinator.buildRunSummary()
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(StopOrigin.BUSINESS_FAILURE.name, summary.stopOrigin)
        assertEquals(PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH, summary.primaryErrorCode)

        // 验证 display.json 目标包名解析绝不返回空串（消除 TARGET_PACKAGE_UNSPECIFIED 误报）
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            com.aliothmoon.maafw.di.resolveDisplayTargetPackage("com.miHoYo.Planet.bilibili", null),
        )
        assertEquals(
            "com.miHoYo.Planet",
            com.aliothmoon.maafw.di.resolveDisplayTargetPackage("", null),
        )
    }

    @Test
    fun threeStateSprintModePassesThroughWithZeroDriftFallsBackStaleOnAndHardRejectsInvalidEnumBeforeTouch() = runTest(testDispatcher) {
        val baseDef = coastalDefinition()
        val smartPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"smart","continuous_sprint":true}}}""",
        ) as JsonObject
        val alwaysPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"always","continuous_sprint":true}}}""",
        ) as JsonObject
        val offPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"off","continuous_sprint":false}}}""",
        ) as JsonObject

        val threeStateDef = baseDef.copy(
            options = baseDef.options + (
                "CoastalFish_ContinuousSprint" to OptionDefinition.Select(
                    name = "CoastalFish_ContinuousSprint",
                    label = "跑步设置",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("smart", "智能疾跑（推荐）", null, smartPatch, emptyList()),
                        OptionCaseDefinition("always", "持续疾跑", null, alwaysPatch, emptyList()),
                        OptionCaseDefinition("off", "不疾跑", null, offPatch, emptyList()),
                    ),
                    defaultCase = "smart",
                )
            ),
        )

        val expectedGoldenOn = "2cfcac940dbef077b22badd3f3807e9195998eb2fffebf0cea1570bd3db5b567"
        val expectedGoldenOff = "36034f48a530f19c8fbad9f1ac39c770b2b3de2c628fa1650065afbc61738aa5"
        val scenarios = listOf(
            Triple("smart", "smart", Pair(true, expectedGoldenOn)),
            Triple("always", "always", Pair(true, expectedGoldenOn)),
            Triple("on", "smart", Pair(true, expectedGoldenOn)),
            Triple("off", "off", Pair(false, expectedGoldenOff)),
        )

        for ((savedCase, expectedMode, expectedPair) in scenarios) {
            val (expectedContinuous, expectedHash) = expectedPair
            val cfgId = RunConfigurationId("cfg-sprint-$savedCase")
            val runner = CapturingRunnerPort()
            val launcher = RunLauncher(
                projectRepository = FakeProjectRepository(ProjectState.Ready(threeStateDef, emptyList())),
                configurationStore = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        activeResourceName = "default",
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "三态跑步-$savedCase",
                                tasks = listOf(
                                    ConfiguredTask(
                                        taskName = "PetitCoastalFishing",
                                        enabled = true,
                                        optionValues = mapOf(
                                            "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                            "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                            "CoastalFish_ContinuousSprint" to OptionValue.SingleCase(savedCase),
                                        ),
                                        instanceId = "inst-sprint-$savedCase",
                                    ),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                ),
                runnerPort = runner,
                prechecks = emptyList(),
                hooks = emptyList(),
                runMode = { RunMode.BACKGROUND },
                scope = backgroundScope,
                journal = DiscardingRunJournal,
                renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
                releaseDispatcher = testDispatcher,
                requirePatrolOnlyLock = { true },
            )
            assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
            val (_, plan) = runner.startedPlans.single()
            val param = plan.tasks.single().pipelineOverrides.single()["PetitCoastalFishing"]!!
                .jsonObject["custom_action_param"]!!.jsonObject
            assertEquals(expectedMode, param["sprint_mode"]!!.jsonPrimitive.content)
            assertEquals(expectedContinuous, param["continuous_sprint"]!!.jsonPrimitive.boolean)
            assertEquals(expectedHash, param["_petit_stamp"]!!.jsonObject["semanticHash"]!!.jsonPrimitive.content)
            runner.finishNormally()
            runCurrent()
        }

        // 注入非法 sprint_mode 枚举（"turbo"）-> 首次触控前硬拒绝 CONFIG_INVALID_ENUM，0 次启动
        val badSprintModePatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"turbo","continuous_sprint":true}}}""",
        ) as JsonObject
        val badDef = threeStateDef.copy(
            options = threeStateDef.options + (
                "CoastalFish_ContinuousSprint" to OptionDefinition.Select(
                    name = "CoastalFish_ContinuousSprint",
                    label = "跑步设置",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition("smart", "智能疾跑（推荐）", null, badSprintModePatch, emptyList()),
                    ),
                    defaultCase = "smart",
                )
            ),
        )
        val badCfgId = RunConfigurationId("cfg-bad-sprint-mode")
        val badRunner = CapturingRunnerPort()
        val badLauncher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(badDef, emptyList())),
            configurationStore = InMemoryUserConfigurationStore(
                UserConfiguration(
                    initialized = true,
                    activeResourceName = "default",
                    configurations = listOf(
                        RunConfiguration(
                            id = badCfgId,
                            name = "非法跑步模式",
                            tasks = listOf(
                                ConfiguredTask(
                                    taskName = "PetitCoastalFishing",
                                    enabled = true,
                                    optionValues = mapOf(
                                        "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                        "CoastalFish_ContinuousSprint" to OptionValue.SingleCase("smart"),
                                    ),
                                    instanceId = "inst-bad-sprint-mode",
                                ),
                            ),
                        ),
                    ),
                    activeConfigurationId = badCfgId,
                ),
            ),
            runnerPort = badRunner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
        )
        val badOutcome = badLauncher.launch(RunTrigger.Manual)
        assertTrue("Expected Invalid, got $badOutcome", badOutcome is RunLaunchResult.Invalid)
        val badMsg = ((badOutcome as RunLaunchResult.Invalid).diagnostics.first().message as UiText.Verbatim).value
        assertTrue(badMsg.contains(PiConfigErrorCode.CONFIG_INVALID_ENUM))
        assertEquals(0, badRunner.startedPlans.size)
    }

    @Test
    fun sqliteTelemetryHookDynamicallyReadsSyncedStampsWithoutStaleClosure() = runTest(testDispatcher) {
        val baseDef = coastalDefinition()
        val defWithBaseActionTask = baseDef.copy(
            tasks = baseDef.tasks + TaskDefinition(
                name = "BaseOnlyCustom",
                entry = "BaseOnlyCustomEntry",
                label = "仅基础流水线含自定义动作",
                description = null,
                groups = emptyList(),
                optionNames = emptyList(),
                // 任务自身 pipelineOverride 不声明 custom_action，全靠 syncSessionStamps 后才识别 expectsAck=true
                pipelineOverride = JsonObject(emptyMap()),
                controllers = listOf("petit_android"),
                resources = emptyList(),
                defaultCheck = true,
            ),
        )
        val cfgId = RunConfigurationId("sync-stamps-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "动态戳记刷新",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-1",
                            ),
                            ConfiguredTask(
                                taskName = "BaseOnlyCustom",
                                enabled = true,
                                instanceId = "inst-2",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val (logStore, _) = fakeLogStore(testScheduler)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 100L,
        )
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(defWithBaseActionTask, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = listOf(hook),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )
        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (execId, dispatchedPlan) = runner.startedPlans.single()

        // 模拟 basePipelineNodes 在 syncSessionStamps 阶段把 inst-2 标记为 expectsAck=true
        val baseNodes = mapOf(
            "BaseOnlyCustomEntry" to (Json.parseToJsonElement(
                """{"action":"Custom","custom_action":"BaseOnlyCustomAction","custom_action_param":{"mode":"x"}}""",
            ) as JsonObject),
        )
        val syncedStamps = RunPlanBuilder.buildTaskConfigStamps(
            sessionId = execId,
            plan = dispatchedPlan,
            basePipelineNodes = baseNodes,
        )
        assertTrue(syncedStamps[0].expectsAck)
        assertTrue(syncedStamps[1].expectsAck)
        PiConfigAckBus.syncSessionStamps(execId, syncedStamps)

        // 先让 inst-1 收到合法 ACK：Hook 必须动态读取最新 syncedStamps 并为 inst-2 武装超时
        val stamp1 = syncedStamps[0]
        val ack1 = PiConfigAck(
            schemaVersion = 2,
            sessionId = execId,
            taskInstanceId = stamp1.taskInstanceId,
            taskName = stamp1.taskName,
            action = stamp1.action,
            sequence = stamp1.sequence,
            appliedConfigHash = stamp1.configHash,
            semanticHash = stamp1.semanticHash,
            accepted = true,
            actualValues = Json.parseToJsonElement(stamp1.expectedSemanticJson) as JsonObject,
            appliedSummary = "ok",
        )
        assertTrue(PiConfigAckBus.onAckLine(buildAckLine(ack1), sourceExecutionId = execId))
        runCurrent()
        assertEquals(0, runner.failureStops.size)

        // 推进超过 100ms 而 inst-2 仍无 ACK -> 必须触发 CONFIG_ACK_TIMEOUT
        advanceTimeBy(120L)
        runCurrent()
        assertEquals(1, runner.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_ACK_TIMEOUT, runner.failureStops.single().first)
        assertTrue(runner.failureStops.single().second.contains("inst-2"))
    }

    @Test
    fun sqliteTelemetryHookWithRunnerPortArmsTimeoutPerTaskStartAvoidingLongPredecessorFalseTimeout() = runTest(testDispatcher) {
        val def = coastalDefinition()
        val cfgId = RunConfigurationId("runner-port-ack-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "生产按任务起跑武装超时",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-long-1",
                            ),
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-next-2",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val (logStore, _) = fakeLogStore(testScheduler)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 100L,
            runnerPort = runner,
        )
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = listOf(hook),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )
        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (execId, _) = runner.startedPlans.single()
        val stamps = PiConfigAckBus.currentStamps(execId)
        assertEquals(2, stamps.size)

        // 任务 1 启动并很快回执 ACK
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "Task 1",
                event = RunnerEvent.Progress(
                    taskName = "PetitCoastalFishing",
                    completed = 0,
                    total = 2,
                    taskInstanceId = "inst-long-1",
                ),
            ),
        )
        runCurrent()
        val stamp1 = stamps[0]
        assertTrue(
            PiConfigAckBus.onAckLine(
                buildAckLine(
                    PiConfigAck(
                        schemaVersion = 2,
                        sessionId = execId,
                        taskInstanceId = stamp1.taskInstanceId,
                        taskName = stamp1.taskName,
                        action = stamp1.action,
                        sequence = stamp1.sequence,
                        appliedConfigHash = stamp1.configHash,
                        semanticHash = stamp1.semanticHash,
                        accepted = true,
                        actualValues = Json.parseToJsonElement(stamp1.expectedSemanticJson) as JsonObject,
                        appliedSummary = "ok",
                    ),
                ),
                sourceExecutionId = execId,
            ),
        )
        // 任务 1 持续执行 500ms（5 倍于 ackTimeoutMs）：绝不能对尚未启动的任务 2 误报超时
        advanceTimeBy(500L)
        runCurrent()
        assertEquals(0, runner.failureStops.size)

        // 任务 2 真正起跑后 120ms 未收到 ACK -> 精准触发任务 2 的 CONFIG_ACK_TIMEOUT
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "Task 2",
                event = RunnerEvent.Progress(
                    taskName = "PetitCoastalFishing",
                    completed = 1,
                    total = 2,
                    taskInstanceId = "inst-next-2",
                ),
            ),
        )
        runCurrent()
        advanceTimeBy(120L)
        runCurrent()
        assertEquals(1, runner.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_ACK_TIMEOUT, runner.failureStops.single().first)
        assertTrue(runner.failureStops.single().second.contains("inst-next-2"))
    }

    @Test
    fun redeemCodesDeclarativePreconditionAbortNeverTriggersConfigAckTimeoutOrBlocksNextTask() = runTest(testDispatcher) {
        val baseDef = coastalDefinition()
        val redeemTaskDef = TaskDefinition(
            name = "PetitRedeemCodes",
            entry = "PetitRedeemCodes",
            label = "礼包码兑换",
            description = null,
            groups = emptyList(),
            optionNames = emptyList(),
            pipelineOverride = Json.parseToJsonElement(
                """{"PetitRedeemCodes_RunLoop":{"action":"Custom","custom_action":"PetitRedeemCodes","custom_action_param":{"use_builtin":true}}}""",
            ).jsonObject,
            controllers = listOf("petit_android"),
            resources = emptyList(),
            defaultCheck = true,
        )
        val def = baseDef.copy(tasks = listOf(redeemTaskDef) + baseDef.tasks)
        val cfgId = RunConfigurationId("redeem-precondition-cfg")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "礼包码前置失败与后续任务",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitRedeemCodes",
                                enabled = true,
                                instanceId = "inst-redeem-1",
                            ),
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf(
                                    "CoastalFish_PatrolOnly" to OptionValue.SingleCase("on"),
                                    "CoastalFish_UseMap" to OptionValue.SingleCase("off"),
                                ),
                                instanceId = "inst-coastal-2",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            ),
        )
        val runner = CapturingRunnerPort()
        val (logStore, _) = fakeLogStore(testScheduler)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 100L,
            runnerPort = runner,
        )
        val launcher = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = listOf(hook),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )

        assertEquals(RunLaunchResult.Started, launcher.launch(RunTrigger.Manual))
        val (execId, _) = runner.startedPlans.single()
        val stamps = PiConfigAckBus.currentStamps(execId)
        assertEquals(2, stamps.size)
        assertTrue(stamps[0].expectsAck)
        assertTrue(stamps[1].expectsAck)

        // 1. PetitRedeemCodes 启动，但停留在前置声明式节点（如 PetitUi_OpenPhoneMenu）超过 ackTimeoutMs
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.Progress(
                    taskName = "PetitRedeemCodes",
                    completed = 0,
                    total = 2,
                    taskInstanceId = "inst-redeem-1",
                ),
            ),
        )
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.Callback(
                    message = MaaMsg.NODE_PIPELINE_NODE_STARTING,
                    details = """{"name":"PetitUi_OpenPhoneMenu"}""",
                ),
            ),
        )
        advanceTimeBy(150L)
        runCurrent()
        assertEquals("未进入 PetitRedeemCodes_RunLoop 时绝不可误报 CONFIG_ACK_TIMEOUT", 0, runner.failureStops.size)

        // 2. 声明式前置守卫中止并上报真实任务失败（未进入 C++ RunLoop）
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.Callback(
                    message = MaaMsg.NODE_PIPELINE_NODE_STARTING,
                    details = """{"name":"PetitUi_AbortAfterGuard"}""",
                ),
            ),
        )
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.TaskFinished(
                    index = 0,
                    success = false,
                    taskInstanceId = "inst-redeem-1",
                ),
            ),
        )
        advanceTimeBy(200L)
        runCurrent()
        assertEquals("声明式前置失败收口后绝不触发 CONFIG_ACK_TIMEOUT", 0, runner.failureStops.size)

        // 3. 后续任务 seq=2 正常回执必须判 Verified，绝不因前置失败未发 ACK 而误报 CONFIG_ACK_OUT_OF_ORDER
        runner.emitEvent(
            RunnerEventEnvelope(
                executionId = execId,
                taskLabel = "海岸巡逻",
                event = RunnerEvent.Progress(
                    taskName = "PetitCoastalFishing",
                    completed = 1,
                    total = 2,
                    taskInstanceId = "inst-coastal-2",
                ),
            ),
        )
        runCurrent()
        val stamp2 = stamps[1]
        assertTrue(
            PiConfigAckBus.onAckLine(
                buildAckLine(
                    PiConfigAck(
                        schemaVersion = 2,
                        sessionId = execId,
                        taskInstanceId = stamp2.taskInstanceId,
                        taskName = stamp2.taskName,
                        action = stamp2.action,
                        sequence = stamp2.sequence,
                        appliedConfigHash = stamp2.configHash,
                        semanticHash = stamp2.semanticHash,
                        accepted = true,
                        actualValues = Json.parseToJsonElement(stamp2.expectedSemanticJson) as JsonObject,
                        appliedSummary = "ok",
                    ),
                ),
                sourceExecutionId = execId,
            ),
        )
        advanceTimeBy(200L)
        runCurrent()
        assertEquals(0, runner.failureStops.size)
        runner.finishNormally()
        runCurrent()

        // 4. 反向检验：一旦真正进入 PetitRedeemCodes_RunLoop 却未在超时内回执，仍必须准确触发 CONFIG_ACK_TIMEOUT
        val runner2 = CapturingRunnerPort()
        val (logStore2, _) = fakeLogStore(testScheduler)
        val hook2 = SqliteRunTelemetryHook(
            logStore = logStore2,
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            ackTimeoutMs = 100L,
            runnerPort = runner2,
        )
        val launcher2 = RunLauncher(
            projectRepository = FakeProjectRepository(ProjectState.Ready(def, emptyList())),
            configurationStore = store,
            runnerPort = runner2,
            prechecks = emptyList(),
            hooks = listOf(hook2),
            runMode = { RunMode.BACKGROUND },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { (it as? UiText.Verbatim)?.value ?: "<res>" },
            releaseDispatcher = testDispatcher,
            requirePatrolOnlyLock = { true },
        )
        assertEquals(RunLaunchResult.Started, launcher2.launch(RunTrigger.Manual))
        val (execId2, _) = runner2.startedPlans.single()
        runner2.emitEvent(
            RunnerEventEnvelope(
                executionId = execId2,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.Progress(
                    taskName = "PetitRedeemCodes",
                    completed = 0,
                    total = 2,
                    taskInstanceId = "inst-redeem-1",
                ),
            ),
        )
        runner2.emitEvent(
            RunnerEventEnvelope(
                executionId = execId2,
                taskLabel = "礼包码兑换",
                event = RunnerEvent.Callback(
                    message = MaaMsg.NODE_PIPELINE_NODE_STARTING,
                    details = """{"name":"PetitRedeemCodes_RunLoop"}""",
                ),
            ),
        )
        advanceTimeBy(120L)
        runCurrent()
        assertEquals(1, runner2.failureStops.size)
        assertEquals(PiConfigErrorCode.CONFIG_ACK_TIMEOUT, runner2.failureStops.single().first)
    }
}
