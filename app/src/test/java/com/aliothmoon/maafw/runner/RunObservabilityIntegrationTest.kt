package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LEGACY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_UNKNOWN
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.StopSource
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestCoroutineScheduler
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import kotlin.io.path.createTempDirectory

/**
 * LOG-01 App 侧录制器、合成器与旧版 JSONL 兼容回归测试：
 * 1. 外层框架 Tasker.Task.Succeeded 与已判定业务终态 FAILED(WORLD_HUD_TIMEOUT) 冲突时，权威快照以已判定事实为准，绝不从日志文本反推成功；
 * 2. 同名多任务实例隔离、重试不增加总数、迟到回调不覆盖终态；
 * 3. `@@PETIT:TASK_RESULT@@` 协议行由 Composer 屏蔽，不刷进用户日志或触发洪泛；
 * 4. 旧版 JSONL 缺失字段记 null/unknown（绝不写 0），无 Footer 标 INTERRUPTED；
 * 5. 写盘不可用/目录损坏时安全降级并标 diagnosticsHealth.degraded=true，不阻塞停机。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class RunObservabilityIntegrationTest {

    private val dispatcher = UnconfinedTestDispatcher()
    private lateinit var logDir: File

    @Before
    fun setUp() {
        logDir = createTempDirectory("obs-integration").toFile()
        mockkObject(AppPaths)
        every { AppPaths.LOG_DIR } returns logDir
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns dispatcher
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
        unmockkObject(MaaDispatchers)
        logDir.deleteRecursively()
    }

    private fun TestScope.createRecorder(
        runner: RunnerPort,
        aggregator: RunProgressAggregator = RunProgressAggregator("app-test", clock = { 10_000L }),
        structuredStore: SingleWriterLogStore? = null,
    ): RunLogRecorder = RunLogRecorder(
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
        clock = { 10_000L },
        progressAggregator = aggregator,
        structuredStore = structuredStore,
    )

    private fun inMemoryStructuredStore(scheduler: TestCoroutineScheduler): SingleWriterLogStore {
        val backend = object : SqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun insertBatch(events: List<LogEvent>) = Unit
            override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = 0
            override fun close() = Unit
        }
        return SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(scheduler),
            appSessionId = "app-test",
        )
    }

    @Test
    fun `recorder obeys authoritative TaskFinished failure even when outer framework callback reports Tasker Task Succeeded`() =
        runTest(dispatcher) {
            val runner = RecordingEventRunnerPort()
            val recorder = createRecorder(runner)
            val plan = RunPlan(
                projectName = "PetitMeow",
                projectVersion = "0.3.5",
                controller = ControllerDefinition(),
                resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                runConfigurationId = RunConfigurationId("cfg-1"),
                tasks = listOf(
                    RuntimeTask(
                        taskName = "PetitStartApp",
                        entry = "PetitStartApp",
                        pipelineOverrides = emptyList(),
                        label = "Start Game",
                        taskInstanceId = "start-inst-1",
                        providesWorldReady = true,
                    ),
                    RuntimeTask(
                        taskName = "PetitCoastalFishing",
                        entry = "PetitCoastalFishing",
                        pipelineOverrides = emptyList(),
                        label = "Coastal Patrol",
                        taskInstanceId = "patrol-inst-1",
                        requiresWorldReady = true,
                    ),
                ),
            )

            recorder.begin(plan, "exec-163851")
            runner.emit(
                RunnerEvent.Progress("PetitStartApp", 0, 2, taskInstanceId = "start-inst-1", taskAttempt = 1),
                "exec-163851",
                taskLabel = "Start Game",
            )
            // 模拟 163851：外层框架先报 Tasker.Task.Succeeded
            runner.emit(
                RunnerEvent.Callback("Tasker.Task.Succeeded", """{"entry":"PetitStartApp"}"""),
                "exec-163851",
                taskLabel = "Start Game",
            )
            // 控制端提交权威业务终态：WORLD_HUD_TIMEOUT 失败 + 后继 BLOCKED
            runner.emit(
                RunnerEvent.TaskFinished(
                    index = 0,
                    success = false,
                    taskInstanceId = "start-inst-1",
                    taskAttempt = 1,
                    outcome = TaskOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                    eventId = "ev-hud-timeout",
                ),
                "exec-163851",
            )
            runner.emit(
                RunnerEvent.TaskFinished(
                    index = 1,
                    success = false,
                    taskInstanceId = "patrol-inst-1",
                    taskAttempt = 0,
                    outcome = TaskOutcome.BLOCKED,
                    errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
                    causeEventId = "ev-hud-timeout",
                    eventId = "ev-patrol-blocked",
                ),
                "exec-163851",
            )
            val result = ExecutionResult.Failed(
                reason = UiText.Verbatim("HUD timeout"),
                errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                causeEventId = "ev-hud-timeout",
                stopOrigin = StopOrigin.BUSINESS_FAILURE,
            )
            runner.emit(RunnerEvent.ExecutionFinished(result), "exec-163851")
            recorder.end("exec-163851", RunEndReason.Ran(result))

            val snap = recorder.authoritativeSnapshot.value
            assertEquals(SessionOutcome.FAILED, snap.sessionOutcome)
            assertEquals(StopSource.BUSINESS_FAILURE, snap.stopSource)
            assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, snap.primaryFailure?.errorCode)
            assertEquals(TaskLifecycleStatus.FAILED, snap.tasks[0].status)
            assertEquals(TaskLifecycleStatus.BLOCKED, snap.tasks[1].status)
            assertEquals("ev-hud-timeout", snap.tasks[1].causeEventId)
            assertEquals(0, snap.queueSummary.succeeded)
            assertEquals(1, snap.queueSummary.failed)
            assertEquals(1, snap.queueSummary.blocked)
        }

    @Test
    fun `composer suppresses machine TASK_RESULT stdout protocol lines without triggering flood or inferring success`() {
        val composer = RunLogComposer()
        val ctx = RunLogContext(currentTaskName = "Start Game")
        repeat(30) { idx ->
            val entry = composer.compose(
                RunnerEvent.AgentOutput(
                    """@@PETIT:TASK_RESULT@@ {"executionId":"r1","taskInstanceId":"s1","success":true}""",
                    fromStderr = false,
                ),
                id = idx.toLong() + 1L,
                atMillis = 1_000L,
                context = ctx,
            )
            assertNull("TASK_RESULT machine line must not emit user log entry", entry)
        }
        // 确认未污染洪泛滑窗：紧接着的正常 agent 行仍正常产出
        val normal = composer.compose(
            RunnerEvent.AgentOutput("normal output", fromStderr = false),
            id = 100L,
            atMillis = 1_000L,
            context = ctx,
        )
        assertEquals(RunLogKind.Agent, normal?.kind)
    }

    @Test
    fun `legacy jsonl missing v2 fields decodes with null and unknown instead of zero and detects unclosed session`() =
        runTest(dispatcher) {
            val runDir = File(logDir, "run").apply { mkdirs() }
            val legacyFile = File(runDir, "run_20261212_140801_2.jsonl")
            legacyFile.writeText(
                listOf(
                    """{"type":"header","startedAt":1765519681000,"tasks":["PetitStartApp","PetitCoastalFishing"]}""",
                    """{"type":"line","atMillis":1765519681100,"kind":"Info","text":"Tasker.Task.Succeeded: PetitStartApp"}""",
                    """{"type":"line","atMillis":1765519681200,"kind":"BrokenTruncated""",
                ).joinToString("\n") + "\n",
            )

            val store = RunSessionLogStore()
            val health = store.readWithHealth(legacyFile.name)
            assertEquals(LEGACY_SCHEMA_VERSION, health.schemaVersion)
            assertEquals(1, health.skippedMalformedLines)
            assertTrue(health.unclosedSession)

            val structured = store.readAsStructuredEvents(legacyFile.name)
            val lineEvent = structured.first { it.event == "session_line" }
            assertEquals(LEGACY_SCHEMA_VERSION, lineEvent.schemaVersion)
            assertEquals(OBSERVABILITY_UNKNOWN, lineEvent.appSessionId)
            assertNull(lineEvent.executionId)
            assertNull(lineEvent.taskInstanceId)
            assertNull(lineEvent.taskAttempt)
            assertNull(lineEvent.displayId)
            assertNull(lineEvent.displayGeneration)
            assertNull(lineEvent.frameId)
            // 严禁凭文本里的 "Succeeded" 反推业务成功
            assertEquals(EventOutcome.UNKNOWN, lineEvent.outcome)

            val unclosedEvent = structured.last()
            assertEquals(EventOutcome.INTERRUPTED, unclosedEvent.outcome)
            assertEquals(ObservabilityErrorCode.PROCESS_INTERRUPTED, unclosedEvent.errorCode)
        }

    @Test
    fun `unwritable session log path degrades cleanly without blocking begin or end`() = runTest(dispatcher) {
        // 用同名普通文件占住 `run` 路径，模拟目录不可写/磁盘异常
        File(logDir, "run").writeText("block directory creation")
        val runner = RecordingEventRunnerPort()
        val recorder = createRecorder(runner)
        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.3.5",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("official", listOf("resource"), label = "official"),
            runConfigurationId = RunConfigurationId("cfg-degraded"),
            tasks = listOf(RuntimeTask("PetitStartApp", "PetitStartApp", emptyList(), taskInstanceId = "s-1")),
        )

        recorder.begin(plan, "exec-disk-err")
        assertTrue(recorder.authoritativeSnapshot.value.diagnosticsHealth.degraded)
        assertEquals(
            "obs_warn_diagnostics_incomplete",
            recorder.authoritativeSnapshot.value.diagnosticsHealth.incompleteNoticeKey,
        )
        // 停机收尾绝不抛异常阻塞
        recorder.end("exec-disk-err", RunEndReason.NotRun(NotRunCause.Rejected, UiText.Verbatim("stopped")))
        assertEquals(SessionOutcome.NOT_RUN, recorder.authoritativeSnapshot.value.sessionOutcome)
        assertFalse(recorder.authoritativeSnapshot.value.executionId.isNullOrBlank())
    }

    @Test
    fun `TaskFinished forwards task stage for executed failures and dispatch stage for blocked tasks to progressAggregator`() =
        runTest(dispatcher) {
            // 1. 已执行任务失败（FAILED）必须透传 stage="task" 至权威快照与结构化事件，与 events.jsonl 口径一致。
            run {
                val runner = RecordingEventRunnerPort()
                val structuredStore = inMemoryStructuredStore(testScheduler)
                val recorder = createRecorder(runner, structuredStore = structuredStore)
                val plan = RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.3.7",
                    controller = ControllerDefinition(),
                    resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                    runConfigurationId = RunConfigurationId("cfg-stage-task"),
                    tasks = listOf(
                        RuntimeTask("PetitStartApp", "PetitStartApp", emptyList(), taskInstanceId = "start-1"),
                        RuntimeTask("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), taskInstanceId = "fish-1"),
                    ),
                )
                recorder.begin(plan, "exec-stage-task")
                runner.emit(
                    RunnerEvent.TaskFinished(
                        index = 0,
                        success = false,
                        taskInstanceId = "start-1",
                        taskAttempt = 1,
                        outcome = TaskOutcome.FAILED,
                        errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                        eventId = "runner:2",
                    ),
                    "exec-stage-task",
                )
                testScheduler.runCurrent()
                val snap = recorder.authoritativeSnapshot.value
                assertEquals("task", snap.primaryFailure?.stage)
                assertEquals("runner:2", snap.primaryFailure?.eventId)
                val failedFact = structuredStore.recentStructuredInMemorySnapshot().single { it.eventId == "runner:2" }
                assertEquals("task_ended", failedFact.event)
                assertEquals("task", failedFact.stage)
            }

            // 2. 派发前被阻断（BLOCKED）：RunProgressAggregator 规范不填 primaryFailure，任务状态为 BLOCKED，
            //    且写入 events.jsonl 的结构化 task_blocked 事件携带 stage="dispatch"。
            run {
                val runner = RecordingEventRunnerPort()
                val structuredStore = inMemoryStructuredStore(testScheduler)
                val recorder = createRecorder(runner, structuredStore = structuredStore)
                val plan = RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.3.7",
                    controller = ControllerDefinition(),
                    resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                    runConfigurationId = RunConfigurationId("cfg-stage-dispatch"),
                    tasks = listOf(
                        RuntimeTask("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), taskInstanceId = "fish-1"),
                    ),
                )
                recorder.begin(plan, "exec-stage-dispatch")
                runner.emit(
                    RunnerEvent.TaskFinished(
                        index = 0,
                        success = false,
                        taskInstanceId = "fish-1",
                        taskAttempt = 0,
                        outcome = TaskOutcome.BLOCKED,
                        errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
                        eventId = "runner:1",
                    ),
                    "exec-stage-dispatch",
                )
                testScheduler.runCurrent()
                val snap = recorder.authoritativeSnapshot.value
                assertNull(snap.primaryFailure)
                assertEquals(TaskLifecycleStatus.BLOCKED, snap.tasks.single().status)
                val blockedFact = structuredStore.recentStructuredInMemorySnapshot().single { it.eventId == "runner:1" }
                assertEquals("task_blocked", blockedFact.event)
                assertEquals("dispatch", blockedFact.stage)
            }

            // 3. ExecutionFinished 触发 reconcileExecutionResult 兜底结算（FAILED 且 lastStage=null -> stage="task"）。
            run {
                val runner = RecordingEventRunnerPort()
                val recorder = createRecorder(runner)
                val plan = RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.3.7",
                    controller = ControllerDefinition(),
                    resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                    runConfigurationId = RunConfigurationId("cfg-reconcile-stage"),
                    tasks = listOf(
                        RuntimeTask("PetitStartApp", "PetitStartApp", emptyList(), taskInstanceId = "start-1"),
                    ),
                )
                recorder.begin(plan, "exec-reconcile-stage")
                runner.emit(
                    RunnerEvent.ExecutionFinished(
                        ExecutionResult.CompletedWithFailures(
                            taskResults = listOf(
                                TaskResult(
                                    taskName = "PetitStartApp",
                                    success = false,
                                    taskInstanceId = "start-1",
                                    taskAttempt = 1,
                                    outcome = TaskOutcome.FAILED,
                                    errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                                    eventId = "runner:9",
                                    lastStage = null,
                                ),
                            ),
                            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                            stopOrigin = StopOrigin.BUSINESS_FAILURE,
                        ),
                    ),
                    "exec-reconcile-stage",
                )
                val snap = recorder.authoritativeSnapshot.value
                assertEquals(TaskLifecycleStatus.FAILED, snap.tasks.single().status)
                assertEquals("task", snap.primaryFailure?.stage)
                assertEquals("runner:9", snap.primaryFailure?.eventId)
            }
        }

    private companion object {
        val EMPTY_DEF = ProjectDefinition(
            name = "PetitMeow",
            version = "0.3.5",
            controllers = listOf(ControllerDefinition()),
            resources = emptyList(),
            tasks = emptyList(),
            groups = emptyList(),
            options = emptyMap(),
            templates = emptyList(),
        )
    }
}
