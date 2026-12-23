package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * M1 全 37 任务 `@@PETIT:TASK_RESULT@@` 通道、幂等去重、SQLite 结构化事件落库与诊断摘要测试。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class TaskResultChannelM1Test {

    @get:Rule
    val temp = TemporaryFolder()

    private val dispatcher = UnconfinedTestDispatcher()
    private lateinit var logDir: File
    private lateinit var resultDir: File

    @Before
    fun setUp() {
        logDir = temp.newFolder("logs")
        resultDir = temp.newFolder("results")
        mockkObject(AppPaths)
        every { AppPaths.LOG_DIR } returns logDir
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns dispatcher
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
        unmockkObject(MaaDispatchers)
    }

    private class InMemoryStructuredBackend : StructuredSqliteLogBackend {
        val structuredEvents = mutableListOf<StructuredLogEvent>()
        val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()

        override fun initializeSchema() = Unit
        override fun schemaVersion(): Int = 2
        override fun insertBatch(events: List<LogEvent>) = Unit
        override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
        override fun pruneOldestBeyond(maxRows: Int): Int = 0
        override fun countAll(): Int = 0
        override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
            for (e in events) {
                if (structuredEvents.none { it.eventId == e.eventId }) {
                    structuredEvents += e
                }
            }
        }

        override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> =
            structuredEvents
                .filter { filter.executionId == null || it.executionId == filter.executionId }
                .filter { filter.taskInstanceId == null || it.taskInstanceId == filter.taskInstanceId }
                .take(filter.limit)

        override fun pruneStructuredBeyond(maxRows: Int): Int = 0
        override fun countStructured(): Int = structuredEvents.size
        override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
            snapshots[snapshot.executionId ?: "app:${snapshot.appSessionId}"] = snapshot
        }

        override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
        override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
            executionId?.let { snapshots[it] } ?: snapshots.values.lastOrNull()

        override fun close() = Unit
    }

    @Test
    fun `non-StartGame tasks emit snake_case TASK_RESULT through channel, coordinator, recorder, SQLite, and diagnostics`() =
        runTest(dispatcher) {
            val channel = AgentResultChannel(resultDir)
            val coordinator = RunDispatchCoordinator(executionId = "exec-37", frozenDisplayGeneration = 5L)

            val fishingSpec = DispatchTaskSpec(
                index = 0,
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                taskInstanceId = "fish-inst-1",
                taskAttempt = 1,
                providesWorldReady = false,
                requiresWorldReady = true,
            )
            val woodSpec = DispatchTaskSpec(
                index = 1,
                taskName = "PetitAutoWoodcutting",
                entry = "PetitAutoWoodcutting",
                taskInstanceId = "wood-inst-1",
                taskAttempt = 1,
                providesWorldReady = false,
                requiresWorldReady = true,
            )
            val mailSpec = DispatchTaskSpec(
                index = 2,
                taskName = "PetitClaimMail",
                entry = "PetitClaimMail",
                taskInstanceId = "mail-inst-1",
                taskAttempt = 1,
                providesWorldReady = false,
                requiresWorldReady = true,
            )

            // 1) 钓鱼任务发出精简 snake_case（不带 executionId），带 MODEL_INFER_FAILED + repeat_count=12 + maturity + detail
            val fishFile = channel.prepareForTask("exec-37", "fish-inst-1", 1, 5L, "PetitCoastalFishing", "PetitCoastalFishing")
            channel.onDirectAgentOutput(
                """@@PETIT:TASK_RESULT@@ {"action":"PetitCoastalFishing","ok":false,"error_code":"MODEL_INFER_FAILED","stage":"bite_detect","maturity":"stable","detail":"ort session failed","repeat_count":12}""",
            )
            val fishReceipt = channel.readReceipt("exec-37", "fish-inst-1", 1, fishFile, awaitIfMissing = false)
            assertNotNull(fishReceipt)
            val fishSettled = coordinator.settleExecutedTask(fishingSpec, MaaStatus.SUCCEEDED, fishReceipt, 5L)
            assertEquals(TaskOutcome.FAILED.name, fishSettled.outcome.outcome)
            assertEquals(ObservabilityErrorCode.MODEL_INFER_FAILED, fishSettled.outcome.errorCode)
            assertEquals("bite_detect", fishSettled.outcome.lastStage)
            assertEquals("PetitCoastalFishing", fishSettled.outcome.evidence["action"])
            assertEquals("stable", fishSettled.outcome.evidence["maturity"])
            assertEquals("ort session failed", fishSettled.outcome.evidence["detail"])
            assertEquals("12", fishSettled.outcome.evidence["repeat_count"])

            // 2) 砍树任务发出带显式 snake_case ID 的 GUARD_TOOL_BROKEN
            val woodFile = channel.prepareForTask("exec-37", "wood-inst-1", 1, 5L, "PetitAutoWoodcutting", "PetitAutoWoodcutting")
            channel.onDirectAgentOutput(
                """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-37","task_instance_id":"wood-inst-1","task_attempt":1,"display_generation":5,"action":"PetitAutoWoodcutting","ok":false,"error_code":"GUARD_TOOL_BROKEN","stage":"chop_loop","maturity":"new","detail":"axe durability 0"}""",
            )
            val woodReceipt = channel.readReceipt("exec-37", "wood-inst-1", 1, woodFile, awaitIfMissing = false)
            assertNotNull(woodReceipt)
            val woodSettled = coordinator.settleExecutedTask(woodSpec, MaaStatus.FAILED, woodReceipt, 5L)
            assertEquals(ObservabilityErrorCode.GUARD_TOOL_BROKEN, woodSettled.outcome.errorCode)
            assertEquals("new", woodSettled.outcome.evidence["maturity"])
            assertEquals("chop_loop", woodSettled.outcome.lastStage)

            // 3) 邮件任务成功但发生 MODEL_EP_FALLBACK（可降级告警）：任务保持 SUCCEEDED 并记录 degradedErrorCode
            val mailFile = channel.prepareForTask("exec-37", "mail-inst-1", 1, 5L, "PetitClaimMail", "PetitClaimMail")
            channel.onDirectAgentOutput(
                """@@PETIT:TASK_RESULT@@ {"action":"PetitClaimMail","ok":true,"error_code":"MODEL_EP_FALLBACK","stage":"ocr_scan","maturity":"stable","detail":"nnapi fallback to cpu"}""",
            )
            val mailReceipt = channel.readReceipt("exec-37", "mail-inst-1", 1, mailFile, awaitIfMissing = false)
            val mailSettled = coordinator.settleExecutedTask(mailSpec, MaaStatus.SUCCEEDED, mailReceipt, 5L)
            assertEquals(TaskOutcome.SUCCEEDED.name, mailSettled.outcome.outcome)
            assertNull(mailSettled.outcome.errorCode)
            assertEquals(ObservabilityErrorCode.MODEL_EP_FALLBACK, mailSettled.outcome.evidence["degradedErrorCode"])

            // 4) 全链路落入 RunLogRecorder -> SQLite structured_events & RunDiagnosticsStore 脱敏摘要
            val backend = InMemoryStructuredBackend()
            val store = SingleWriterLogStore(
                backend = backend,
                baseDispatcher = StandardTestDispatcher(testScheduler),
                appSessionId = "app-37",
            )
            val runner = RecordingEventRunnerPort()
            val aggregator = RunProgressAggregator("app-37", clock = { 20_000L })
            val recorder = RunLogRecorder(
                focusDispatcher = FocusDispatcher(
                    projectRepository = FakeProjectRepository(ProjectState.Ready(EMPTY_DEF, emptyList())),
                    resolver = PassthroughFocusContentResolver,
                    runnerPort = runner,
                    scope = backgroundScope,
                ),
                store = RunSessionLogStore(),
                renderText = { text -> (text as? UiText.Verbatim)?.value ?: "<res>" },
                includeDetails = { false },
                scope = backgroundScope,
                clock = { 20_000L },
                progressAggregator = aggregator,
                structuredStore = store,
            )
            val plan = RunPlan(
                projectName = "PetitMeow",
                projectVersion = "0.4.0",
                controller = ControllerDefinition(),
                resource = ResourceDefinition("default", listOf("resource")),
                runConfigurationId = RunConfigurationId("cfg-37"),
                tasks = listOf(
                    RuntimeTask(
                        taskName = "PetitCoastalFishing",
                        entry = "PetitCoastalFishing",
                        pipelineOverrides = emptyList(),
                        label = "Fishing",
                        taskInstanceId = "fish-inst-1",
                        taskAttempt = 1,
                    ),
                    RuntimeTask(
                        taskName = "PetitAutoWoodcutting",
                        entry = "PetitAutoWoodcutting",
                        pipelineOverrides = emptyList(),
                        label = "Woodcutting",
                        taskInstanceId = "wood-inst-1",
                        taskAttempt = 1,
                    ),
                    RuntimeTask(
                        taskName = "PetitClaimMail",
                        entry = "PetitClaimMail",
                        pipelineOverrides = emptyList(),
                        label = "Claim Mail",
                        taskInstanceId = "mail-inst-1",
                        taskAttempt = 1,
                    ),
                ),
            )
            recorder.begin(plan, "exec-37")
            for (settled in listOf(fishSettled.outcome, woodSettled.outcome, mailSettled.outcome)) {
                runner.emit(
                    RunnerEvent.TaskFinished(
                        index = settled.index,
                        success = settled.success,
                        cancelled = settled.cancelled,
                        taskInstanceId = settled.taskInstanceId,
                        taskAttempt = settled.taskAttempt,
                        outcome = TaskOutcome.fromWire(settled.outcome),
                        errorCode = settled.errorCode,
                        causeEventId = settled.causeEventId,
                        eventId = settled.eventId,
                        sourceSeq = settled.sourceSeq,
                        lastStage = settled.lastStage,
                        message = settled.message,
                        evidence = settled.evidence,
                    ),
                    executionId = "exec-37",
                )
            }
            advanceUntilIdle()

            val persisted = store.queryStructured(StructuredEventFilter(executionId = "exec-37"))
            val fishEvent = persisted.firstOrNull { it.taskInstanceId == "fish-inst-1" }
            val woodEvent = persisted.firstOrNull { it.taskInstanceId == "wood-inst-1" }
            val mailEvent = persisted.firstOrNull { it.taskInstanceId == "mail-inst-1" }
            assertNotNull(fishEvent)
            assertNotNull(woodEvent)
            assertNotNull(mailEvent)
            assertEquals(ObservabilityErrorCode.MODEL_INFER_FAILED, fishEvent!!.errorCode)
            assertEquals("bite_detect", fishEvent.stage)
            assertEquals(12, fishEvent.repeatCount)
            assertEquals("stable", fishEvent.evidence["maturity"])
            assertEquals("ort session failed", fishEvent.evidence["detail"])
            assertEquals(ObservabilityErrorCode.GUARD_TOOL_BROKEN, woodEvent!!.errorCode)
            assertEquals("chop_loop", woodEvent.stage)
            assertEquals("new", woodEvent.evidence["maturity"])
            assertEquals(ObservabilityErrorCode.MODEL_EP_FALLBACK, mailEvent!!.evidence["degradedErrorCode"])

            val snap = recorder.authoritativeSnapshot.value
            val report = RunDiagnosticReport.fromAuthoritativeSnapshot(snap, backend = "SHIZUKU")
            val text = RunDiagnosticsStore.formatRedactedTextSummary(report)
            assertTrue("primary_error_code must include (x12): $text", text.contains("primary_error_code: MODEL_INFER_FAILED (x12)"))
            assertTrue("task line must include (x12): $text", text.contains("error_code=MODEL_INFER_FAILED (x12)"))
            assertTrue("task reason must include detail: $text", text.contains("ort session failed"))
            store.close()
        }

    @Test
    fun `idempotent dedupe preserves specific business error over outer generic fallback in any arrival order`() {
        val channel = AgentResultChannel(resultDir)

        // 顺序 1：细粒度业务错误先到，外层通用兜底后到（不应覆写具体错误，且应补全外层携带的 maturity）
        val file1 = channel.prepareForTask("exec-dedupe", "fish-1", 1, 2L, "PetitCoastalFishing", "PetitCoastalFishing")
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-dedupe","task_instance_id":"fish-1","task_attempt":1,"display_generation":2,"action":"PetitCoastalFishing","ok":false,"error_code":"GUARD_TOOL_BROKEN","stage":"reel_cast","detail":"fishing rod broken","repeat_count":3}""",
        )
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-dedupe","task_instance_id":"fish-1","task_attempt":1,"display_generation":2,"action":"PetitCoastalFishing","ok":false,"error_code":"TASK_INTERNAL_ERROR","stage":"wrapper","maturity":"stable","fallback":true}""",
        )
        val r1 = channel.readReceipt("exec-dedupe", "fish-1", 1, file1, awaitIfMissing = false)
        assertNotNull(r1)
        assertFalse(r1!!.success)
        assertEquals(ObservabilityErrorCode.GUARD_TOOL_BROKEN, r1.errorCode)
        assertEquals("reel_cast", r1.lastStage)
        assertEquals("fishing rod broken", r1.detail)
        assertEquals("stable", r1.maturity)
        assertEquals(3, r1.repeatCount)

        // 顺序 2：外层无标记 C++ 默认兜底先落盘（含 stage="completed", errorCode=null），细粒度业务失败随后走 stdout 到达 -> 业务失败胜出
        val file2 = channel.prepareForTask("exec-dedupe", "wood-1", 1, 2L, "PetitAutoWoodcutting", "PetitAutoWoodcutting")!!
        file2.writeText(
            """{"schemaVersion":1,"executionId":"exec-dedupe","taskInstanceId":"wood-1","taskAttempt":1,"displayGeneration":2,"action":"PetitAutoWoodcutting","ok":true,"success":true,"outcome":"SUCCEEDED","error_code":"","errorCode":null,"stage":"completed","lastStage":"completed","maturity":"experimental","detail":"","message":"","elapsedMs":120}""",
            Charsets.UTF_8,
        )
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-dedupe","task_instance_id":"wood-1","task_attempt":1,"display_generation":2,"action":"PetitAutoWoodcutting","ok":false,"error_code":"GUARD_EAT_BLOCKED","stage":"stamina_guard","detail":"no food left"}""",
        )
        val r2 = channel.readReceipt("exec-dedupe", "wood-1", 1, file2, awaitIfMissing = false)
        assertNotNull(r2)
        assertFalse(r2!!.success)
        assertEquals(ObservabilityErrorCode.GUARD_EAT_BLOCKED, r2.errorCode)
        assertEquals("stamina_guard", r2.lastStage)
        assertEquals("experimental", r2.maturity)
        assertEquals(120L, r2.elapsedMs)
    }

    @Test
    fun `unscoped TASK_RESULT rejects mismatched action and batched output never leaks JSON to RunLogComposer`() {
        val channel = AgentResultChannel(resultDir)
        val file = channel.prepareForTask("exec-iso", "fish-1", 1, 3L, "PetitCoastalFishing", "PetitCoastalFishing")
        // 错 action 严禁绑定到当前活跃任务
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"action":"PetitAutoWoodcutting","ok":false,"error_code":"GUARD_TOOL_BROKEN"}""",
        )
        assertNull(channel.readReceipt("exec-iso", "fish-1", 1, file, awaitIfMissing = false))

        // 攒批多行 stdout 包含普通日志 + TASK_RESULT + 结构化 INFO：splitUserFacing 必须拆出并被 Composer 屏蔽
        val batched = RunnerEvent.AgentOutput(
            line = "raw stdout line\n@@PETIT:TASK_RESULT@@ {\"action\":\"PetitCoastalFishing\",\"ok\":true}\n@@PETIT:INFO@@ 钓鱼完成",
            fromStderr = false,
        )
        val parts = batched.splitUserFacing()
        assertEquals(3, parts.size)
        assertTrue(parts[1].line.startsWith(AgentResultChannel.TASK_RESULT_PREFIX))

        val composer = RunLogComposer()
        val composedTexts = parts.mapNotNull { part ->
            composer.compose(part, id = 1L, atMillis = 100L, context = RunLogContext(currentTaskName = "Fishing"))
        }
        assertEquals(2, composedTexts.size)
        assertTrue(composedTexts.none { it.text.toString().contains("TASK_RESULT") })
    }

    @Test
    fun `PetitStartGame RUN-01 dependency gate, RESULT_MISSING, and stale displayGeneration remain intact`() {
        val coordinator = RunDispatchCoordinator(
            executionId = "exec-run01",
            frozenDisplayGeneration = 7L,
            strictDisplayGeneration = true,
        )
        val startSpec = DispatchTaskSpec(
            index = 0,
            taskName = "PetitStartApp",
            entry = "PetitStartApp",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            providesWorldReady = true,
            requiresWorldReady = false,
            taskCategory = TaskCategory.WORLD_PROVIDER,
        )
        val fishSpec = DispatchTaskSpec(
            index = 1,
            taskName = "PetitCoastalFishing",
            entry = "PetitCoastalFishing",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            providesWorldReady = false,
            requiresWorldReady = true,
            taskCategory = TaskCategory.BUSINESS,
        )

        // 过期 displayGeneration 回执必须被忽略 -> 进游提供者缺回执判 RESULT_MISSING
        val staleReceipt = AgentTaskResultWire(
            executionId = "exec-run01",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            displayGeneration = 6L,
            action = "PetitStartGame",
            success = true,
            worldReady = true,
            hudConfirmed = true,
        )
        val settled = coordinator.settleExecutedTask(startSpec, MaaStatus.SUCCEEDED, staleReceipt, currentDisplayGeneration = 7L)
        assertEquals(TaskOutcome.RESULT_MISSING.name, settled.outcome.outcome)
        assertEquals(RunErrorCode.RESULT_MISSING, settled.outcome.errorCode)
        assertEquals("true", settled.outcome.evidence["staleReceiptIgnored"])
        assertFalse(coordinator.worldReadyConfirmed)

        // 后继主世界依赖任务必须直接 BLOCKED 并引用首因
        val decision = coordinator.evaluateBeforeDispatch(fishSpec, currentDisplayGeneration = 7L)
        assertTrue(decision is DispatchDecision.BlockTask)
        val blocked = (decision as DispatchDecision.BlockTask).outcome
        assertEquals(TaskOutcome.BLOCKED.name, blocked.outcome)
        assertEquals(RunErrorCode.DEPENDENCY_NOT_READY, blocked.errorCode)
        assertEquals(settled.outcome.eventId, blocked.causeEventId)
    }

    @Test
    fun `hard failure always beats degradable success or worldReady receipt and never mixes repeatCount across outcomes`() {
        // 场景 A：硬失败（无 stage/detail）vs 高分可降级告警成功（含 stage/detail/elapsedMs/repeatCount）
        val hardFailure = AgentTaskResultWire(
            executionId = "exec-pri",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            action = "PetitCoastalFishing",
            success = false,
            errorCode = ObservabilityErrorCode.GUARD_TOOL_BROKEN,
        )
        val degradableSuccess = AgentTaskResultWire(
            executionId = "exec-pri",
            taskInstanceId = "fish-1",
            taskAttempt = 1,
            action = "PetitCoastalFishing",
            success = true,
            errorCode = ObservabilityErrorCode.MODEL_EP_FALLBACK,
            lastStage = "ocr_scan",
            detail = "nnapi fallback to cpu",
            elapsedMs = 100L,
            repeatCount = 9,
        )
        val chosen1 = AgentTaskResultParser.chooseMoreSpecificReceipt(hardFailure, degradableSuccess)
        val chosen2 = AgentTaskResultParser.chooseMoreSpecificReceipt(degradableSuccess, hardFailure)
        for (chosen in listOf(chosen1, chosen2)) {
            assertFalse("Hard failure must beat degradable success", chosen.success)
            assertEquals(ObservabilityErrorCode.GUARD_TOOL_BROKEN, chosen.errorCode)
            assertNull("Must not merge repeatCount from opposite-outcome receipt", chosen.repeatCount)
            assertEquals(100L, chosen.elapsedMs)
        }

        // 场景 B：硬失败（仅 detail、无 errorCode）vs success=true + worldReady=true
        val detailOnlyFail = AgentTaskResultWire(
            executionId = "exec-pri",
            taskInstanceId = "fish-2",
            taskAttempt = 1,
            action = "PetitCoastalFishing",
            success = false,
            detail = "fishing rod broken",
        )
        val worldReadySuccess = AgentTaskResultWire(
            executionId = "exec-pri",
            taskInstanceId = "fish-2",
            taskAttempt = 1,
            action = "PetitCoastalFishing",
            success = true,
            worldReady = true,
            lastStage = "completed",
        )
        val chosen3 = AgentTaskResultParser.chooseMoreSpecificReceipt(detailOnlyFail, worldReadySuccess)
        assertFalse(chosen3.success)
        assertEquals("fishing rod broken", chosen3.detail)
    }

    @Test
    fun `readFileReceipt rejects invalid or cross-scope files and never overrides valid memory receipt`() {
        val channel = AgentResultChannel(resultDir)

        // 1. 半残作用域文件（有 execution_id 缺 task_instance_id）必须被拒收返回 null
        val file1 = channel.prepareForTask("exec-scope", "fish-1", 1, 5L, "PetitCoastalFishing", "PetitCoastalFishing")!!
        file1.writeText("""{"execution_id":"exec-scope","action":"PetitCoastalFishing","ok":false,"error_code":"GUARD_TOOL_BROKEN"}""", Charsets.UTF_8)
        assertNull(channel.readReceipt("exec-scope", "fish-1", 1, file1, awaitIfMissing = false))

        // 2. 无 ID 但错 action 的文件必须被拒收返回 null
        val file2 = channel.prepareForTask("exec-scope", "wood-1", 1, 5L, "PetitAutoWoodcutting", "PetitAutoWoodcutting")!!
        file2.writeText("""{"action":"PetitClaimMail","ok":false,"error_code":"GUARD_TOOL_BROKEN"}""", Charsets.UTF_8)
        assertNull(channel.readReceipt("exec-scope", "wood-1", 1, file2, awaitIfMissing = false))

        // 3. 错作用域/过期 displayGeneration 的高分文件不得挤掉合法内存回执
        val file3 = channel.prepareForTask("exec-scope", "mail-1", 1, 5L, "PetitClaimMail", "PetitClaimMail")!!
        file3.writeText(
            """{"execution_id":"exec-other","task_instance_id":"mail-1","task_attempt":1,"display_generation":5,"action":"PetitClaimMail","ok":false,"error_code":"GUARD_TOOL_BROKEN","stage":"cast","detail":"wrong exec"}""",
            Charsets.UTF_8,
        )
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-scope","task_instance_id":"mail-1","task_attempt":1,"display_generation":5,"action":"PetitClaimMail","ok":true,"stage":"done"}""",
        )
        val validMem = channel.readReceipt("exec-scope", "mail-1", 1, file3, awaitIfMissing = false)
        assertNotNull("Valid memory receipt must survive cross-scope file receipt", validMem)
        assertTrue(validMem!!.success)
        assertEquals("exec-scope", validMem.executionId)

        // 4. 过期 displayGeneration 文件同样不得挤掉合法代次内存回执
        val file4 = channel.prepareForTask("exec-scope", "fish-gen", 1, 8L, "PetitRiverFishing", "PetitRiverFishing")!!
        file4.writeText(
            """{"execution_id":"exec-scope","task_instance_id":"fish-gen","task_attempt":1,"display_generation":7,"action":"PetitRiverFishing","ok":false,"error_code":"GUARD_TOOL_BROKEN","stage":"cast","detail":"stale gen"}""",
            Charsets.UTF_8,
        )
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-scope","task_instance_id":"fish-gen","task_attempt":1,"display_generation":8,"action":"PetitRiverFishing","ok":true}""",
        )
        val genValid = channel.readReceipt("exec-scope", "fish-gen", 1, file4, awaitIfMissing = false)
        assertNotNull(genValid)
        assertEquals(8L, genValid!!.displayGeneration)
        assertTrue(genValid.success)
    }

    @Test
    fun `same-name multi-instance blocks late unscoped receipt while still accepting scoped receipts`() {
        val channel = AgentResultChannel(resultDir)

        // 同名实例 1：单次执行允许轻量无 ID 回执绑定
        val file1 = channel.prepareForTask("exec-multi", "fish-inst-1", 1, 2L, "PetitCoastalFishing", "PetitCoastalFishing")
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"action":"PetitCoastalFishing","ok":true}""",
        )
        val first = channel.readReceipt("exec-multi", "fish-inst-1", 1, file1, awaitIfMissing = false)
        assertNotNull(first)
        assertEquals("fish-inst-1", first!!.taskInstanceId)

        // 同名实例 2：切换后前实例迟到的无 ID 回执严禁错绑到 fish-inst-2
        val file2 = channel.prepareForTask("exec-multi", "fish-inst-2", 1, 2L, "PetitCoastalFishing", "PetitCoastalFishing")
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"action":"PetitCoastalFishing","ok":false,"error_code":"GUARD_TOOL_BROKEN"}""",
        )
        // 有界等待超时也必须安全返回 null 不死锁
        val startNs = System.nanoTime()
        assertNull(channel.readReceipt("exec-multi", "fish-inst-2", 1, file2, awaitIfMissing = true, maxWaitMs = 20L))
        assertTrue("Bounded wait must finish promptly", (System.nanoTime() - startNs) < 500_000_000L)

        // 同名实例 3：显式携带作用域 ID 的标准回执正常接收
        val file3 = channel.prepareForTask("exec-multi", "fish-inst-3", 1, 2L, "PetitCoastalFishing", "PetitCoastalFishing")
        channel.onDirectAgentOutput(
            """@@PETIT:TASK_RESULT@@ {"execution_id":"exec-multi","task_instance_id":"fish-inst-3","task_attempt":1,"display_generation":2,"action":"PetitCoastalFishing","ok":false,"error_code":"GUARD_BAIT_EXHAUSTED"}""",
        )
        val third = channel.readReceipt("exec-multi", "fish-inst-3", 1, file3, awaitIfMissing = false)
        assertNotNull(third)
        assertEquals("fish-inst-3", third!!.taskInstanceId)
        assertEquals(ObservabilityErrorCode.GUARD_BAIT_EXHAUSTED, third.errorCode)
    }

    @Test
    fun `diagnostics omit failure fields on succeeded tasks, attribute primary repeatCount accurately, and parseJson rejects malformed input`() {
        // 1. parseJson 畸形载荷与 repeat_count 边界
        assertNull(AgentTaskResultParser.parseJson(""))
        assertNull(AgentTaskResultParser.parseJson("{broken"))
        assertNull(AgentTaskResultParser.parseJson("[]"))
        assertNull(AgentTaskResultParser.parseJson("{}"))
        assertNull(AgentTaskResultParser.parseJson("""{"foo":"bar"}"""))
        val badRepeat = AgentTaskResultParser.parseJson(
            """{"action":"PetitClaimMail","ok":true,"repeat_count":-4}""",
        )
        assertNotNull(badRepeat)
        assertNull(badRepeat!!.repeatCount)
        assertNull(AgentTaskResultParser.parseJson("""{"action":"PetitClaimMail","ok":true,"repeat_count":0}""")!!.repeatCount)

        // 2. 成功任务即使 evidence 含 lastStage/detail，投影的 failureStage/errorMessage 也必须为 null；
        //    双任务同错误码时，首因任务无 repeatCount 不得借用后继任务的 (x12)
        val aggregator = RunProgressAggregator(appSessionId = "app-diag", clock = { 30_000L })
        aggregator.beginRun(
            executionId = "exec-diag",
            attemptId = "att-diag",
            plannedTasks = listOf(
                PlannedTaskSpec("ok-1", "PetitClaimMail", "Claim Mail"),
                PlannedTaskSpec("fail-1", "PetitCoastalFishing", "Fishing 1"),
                PlannedTaskSpec("fail-2", "PetitRiverFishing", "Fishing 2"),
            ),
        )
        aggregator.onTaskStarted("exec-diag", "ok-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "exec-diag",
            taskInstanceId = "ok-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "ev-ok-1",
            stage = "completed",
            evidence = mapOf("lastStage" to "completed", "detail" to "mail ok"),
        )
        aggregator.onTaskStarted("exec-diag", "fail-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "exec-diag",
            taskInstanceId = "fail-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "ev-fail-primary",
            stage = "bite_detect",
            errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
            evidence = mapOf("lastStage" to "bite_detect", "detail" to "single failure"),
        )
        aggregator.onTaskStarted("exec-diag", "fail-2", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "exec-diag",
            taskInstanceId = "fail-2",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "ev-fail-secondary",
            stage = "bite_detect",
            errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
            evidence = mapOf("lastStage" to "bite_detect", "detail" to "repeated failure", "repeat_count" to "12"),
        )
        val snapshot = aggregator.endRun("exec-diag", SessionOutcome.COMPLETED_WITH_FAILURES)
        val report = RunDiagnosticReport.fromAuthoritativeSnapshot(snapshot, backend = "SHIZUKU")

        val okDiag = report.tasks.first { it.taskInstanceId == "ok-1" }
        assertEquals(RunTaskDiagnostic.STATUS_OK, okDiag.status)
        assertNull("Succeeded task must not project failureStage", okDiag.failureStage)
        assertNull("Succeeded task must not project errorMessage", okDiag.errorMessage)

        val summary = RunDiagnosticsStore.formatRedactedTextSummary(report)
        assertTrue(
            "Primary error must NOT borrow secondary task's (x12): $summary",
            summary.contains("primary_error_code: MODEL_INFER_FAILED\n"),
        )
        assertTrue(
            "Secondary task line must still show (x12): $summary",
            summary.contains("- PetitRiverFishing: status=failed duration_ms=0 steps=0 error_code=MODEL_INFER_FAILED (x12)"),
        )
        assertFalse("Succeeded task must not print reason: mail ok", summary.contains("reason: mail ok"))
    }

    private companion object {
        val EMPTY_DEF = ProjectDefinition(
            name = "PetitMeow",
            version = "0.4.0",
            controllers = listOf(ControllerDefinition()),
            resources = emptyList(),
            tasks = emptyList(),
            groups = emptyList(),
            options = emptyMap(),
            templates = emptyList(),
        )
    }
}
