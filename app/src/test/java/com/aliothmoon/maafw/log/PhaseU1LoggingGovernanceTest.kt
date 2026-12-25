package com.aliothmoon.maafw.log

import android.util.Log
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.remote.RemoteBootTrace
import com.aliothmoon.maafw.remote.resolveAgentLogLevel
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.PassthroughFocusContentResolver
import com.aliothmoon.maafw.runner.RecordingEventRunnerPort
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogComposer
import com.aliothmoon.maafw.runner.RunLogContext
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunNote
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunSessionRecord
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RuntimeTask
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskOutcome
import com.aliothmoon.maafw.schedule.ScheduleTriggerLog
import com.aliothmoon.maafw.schedule.TriggerFailureReason
import com.aliothmoon.maafw.schedule.TriggerLogEntry
import com.aliothmoon.maafw.schedule.TriggerResult
import com.aliothmoon.maafw.third.Ln
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import kotlin.io.path.createTempDirectory

/**
 * Phase U1 日志治理与安全收口专项回归测试：
 * 1. [RemoteBootTrace] 超阈值轮转到 `.1` 备份而非直接删空；
 * 2. [ScheduleTriggerLog] 原子删除与原子裁剪（不留临时文件且数据完整）；
 * 3. [RunSessionLogStore] 最大份数与总字节上限自动裁剪；
 * 4. [RunLogRecorder] 填充 `RunSessionRecord.Line` 5 个观测字段且单条 `entry.text` 只渲染一次；
 * 5. [AppLogWriter] 队列满累计 `droppedCount()` 并在恢复写入时写出汇总提示；
 * 6. [RunLogComposer] 洪泛抑制记录 `suppressedCount` 并在恢复时附带聚合计数；
 * 7. [resolveAgentLogLevel] 依据 stderr 与 `@@PETIT:ERR|WARN|DEBUG@@` 前缀保留原始日志级别；
 * 8. [ServiceBootLogger] 异步单写者 + `flushBlocking` 落盘可见性与全量脱敏。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU1LoggingGovernanceTest {

    private lateinit var tempDir: File

    @Before
    fun setUp() {
        tempDir = createTempDirectory("phase-u1-log-gov").toFile()
    }

    @After
    fun tearDown() {
        RemoteBootTrace.configureForTest(null)
        ServiceBootLogger.resetForTest(externalDebugDir = null, internalFallbackDir = null)
        unmockkObject(AppPaths, MaaDispatchers)
        tempDir.deleteRecursively()
    }

    @Test
    fun `RemoteBootTrace rotates to dot-1 backup instead of deleting when exceeding limit`() {
        val trace = File(tempDir, "debug/service_boot_debug.log")
        val backup = File(tempDir, "debug/service_boot_debug.log.1")
        RemoteBootTrace.configureForTest(traceFile = trace, maxBytes = 128L)

        RemoteBootTrace.mark("STAGE_1", "first_payload_" + "a".repeat(120))
        assertTrue(trace.isFile)
        assertFalse(backup.exists())

        // 第二次写入触发超限轮转：第一轮现场必须保留在 .1 中
        RemoteBootTrace.mark("STAGE_2", "second_payload")
        assertTrue("Expected rotated .1 backup to exist", backup.isFile)
        assertTrue("Backup must retain first-round stage", backup.readText().contains("STAGE_1"))
        assertTrue("Active file must contain new stage", trace.readText().contains("STAGE_2"))
        assertFalse("Active file should start fresh after rotation", trace.readText().contains("STAGE_1"))
    }

    @Test
    fun `RemoteBootTrace short-circuits file writes when external storage directory is null`() {
        assertEquals(null, RemoteBootTrace.resolveDefaultTraceFile(null))
        assertEquals(null, RemoteBootTrace.resolveDefaultTraceFile(File("")))

        val resolved = RemoteBootTrace.resolveDefaultTraceFile(tempDir)
        assertTrue(resolved != null && resolved.absolutePath.startsWith(tempDir.absolutePath))

        // JVM 单测默认无外部目录 override：调用 mark 不得抛异常，也不得在工作目录下创建相对路径 Android/data/...
        val strayRelativeFile = File(
            "Android/data/${com.aliothmoon.maafw.BuildConfig.APPLICATION_ID}/files/${com.aliothmoon.maafw.constant.AppFiles.DEBUG_DIR}/service_boot_debug.log",
        )
        val existedBefore = strayRelativeFile.exists()
        RemoteBootTrace.configureForTest(traceFile = null)
        RemoteBootTrace.mark("JVM_NULL_EXTERNAL_DIR", "must_not_create_stray_file")
        if (!existedBefore) {
            assertFalse(
                "RemoteBootTrace must not create relative Android/data file when external storage is null",
                strayRelativeFile.exists(),
            )
            assertFalse(
                "RemoteBootTrace must not create relative Android directory in working tree",
                File("Android").exists(),
            )
        }
    }

    @Test
    fun `ScheduleTriggerLog performs atomic rewrite on delete and trim without leftover temp files`() = runTest {
        val logDir = File(tempDir, "sched_log").apply { mkdirs() }
        mockkObject(AppPaths, MaaDispatchers)
        every { AppPaths.LOG_DIR } returns logDir
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined

        val log = ScheduleTriggerLog(maxBytes = 350L, keepLines = 3)
        repeat(6) { idx ->
            log.append(
                TriggerLogEntry(
                    strategyId = "s-$idx",
                    strategyName = "rule-$idx",
                    scheduledAt = 1_000L + idx,
                    actualAt = 1_010L + idx,
                    result = TriggerResult.FAILED_START,
                    failureReason = TriggerFailureReason.EXPIRED,
                    detail = "entry-$idx-payload",
                ),
            )
        }

        val afterTrim = log.readAll()
        assertEquals("Trim should keep the newest 3 entries", 3, afterTrim.size)
        assertEquals(listOf("s-5", "s-4", "s-3"), afterTrim.map { it.strategyId })

        log.delete(afterTrim[1].stableId)
        val afterDelete = log.readAll()
        assertEquals(listOf("s-5", "s-3"), afterDelete.map { it.strategyId })

        val leftovers = logDir.listFiles().orEmpty().filter { ".tmp" in it.name || it.name.endsWith(".bak") }
        assertTrue("Atomic rewrite with maintainBackup=false must leave no tmp/bak files: $leftovers", leftovers.isEmpty())
    }

    @Test
    fun `RunSessionLogStore cleanup enforces maxFiles and maxTotalBytes alongside TTL`() = runTest {
        val logDir = File(tempDir, "session_log").apply { mkdirs() }
        mockkObject(AppPaths, MaaDispatchers)
        every { AppPaths.LOG_DIR } returns logDir
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined

        val store = RunSessionLogStore()
        val now = System.currentTimeMillis()
        // 写入 6 份全部在 30 天 TTL 内的会话文件，每份约 600 字节
        repeat(6) { idx ->
            val startedAt = now - (6 - idx) * 10_000L
            val writer = checkNotNull(store.open(startedAt, listOf("task-$idx")))
            writer.write(
                listOf(
                    RunSessionRecord.Line(startedAt + 1L, RunLogKind.Info, "payload-$idx-" + "x".repeat(480)),
                ),
            )
            writer.close()
        }
        assertEquals(6, store.list().size)

        // 1. 按最大份数裁剪到 4 份（删除最老 2 份）
        val deletedByCount = store.cleanup(keepDays = 30, maxFiles = 4, maxTotalBytes = 32L * 1024 * 1024)
        assertEquals(2, deletedByCount)
        assertEquals(4, store.list().size)

        // 2. 按总字节上限裁剪（每份 ~600B，上限 1300B 仅保留最新 2 份）
        val singleSize = store.list().first().sizeBytes
        val deletedByBytes = store.cleanup(keepDays = 30, maxFiles = 100, maxTotalBytes = singleSize * 2 + 16)
        assertEquals(2, deletedByBytes)
        val remaining = store.list()
        assertEquals(2, remaining.size)
        assertTrue(remaining.sumOf { it.sizeBytes } <= singleSize * 2 + 16)
    }

    @Test
    fun `RunLogRecorder populates 5 observability fields on session lines and renders text only once`() {
        val dispatcher = UnconfinedTestDispatcher()
        runTest(dispatcher) {
            val logDir = File(tempDir, "recorder_log").apply { mkdirs() }
            mockkObject(AppPaths, MaaDispatchers)
            every { AppPaths.LOG_DIR } returns logDir
            every { MaaDispatchers.IO } returns dispatcher

            val runner = RecordingEventRunnerPort()
            val renderCalls = AtomicInteger(0)
            val recorder = RunLogRecorder(
                focusDispatcher = FocusDispatcher(
                    projectRepository = FakeProjectRepository(
                        ProjectState.Ready(
                            ProjectDefinition(
                                name = "demo",
                                version = "1",
                                controllers = listOf(ControllerDefinition()),
                                resources = emptyList(),
                                tasks = emptyList(),
                                groups = emptyList(),
                                options = emptyMap(),
                                templates = emptyList(),
                            ),
                            emptyList(),
                        ),
                    ),
                    resolver = PassthroughFocusContentResolver,
                    runnerPort = runner,
                    scope = backgroundScope,
                ),
                store = RunSessionLogStore(),
                renderText = { text ->
                    renderCalls.incrementAndGet()
                    (text as? UiText.Verbatim)?.value ?: "<res>"
                },
                includeDetails = { false },
                scope = backgroundScope,
                clock = { 1_766_000_000_000L },
            )

            val plan = RunPlan(
                projectName = "demo",
                projectVersion = "1",
                controller = ControllerDefinition(),
                resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                runConfigurationId = RunConfigurationId("cfg-1"),
                tasks = listOf(
                    RuntimeTask(
                        taskName = "PetitFishing",
                        entry = "PetitFishing",
                        pipelineOverrides = emptyList(),
                        label = "Fishing",
                        taskInstanceId = "fish-inst-1",
                    ),
                ),
            )

            recorder.begin(plan, "exec-u1")
            runner.emit(
                RunnerEvent.Progress("PetitFishing", 0, 1, taskInstanceId = "fish-inst-1", taskAttempt = 2),
                "exec-u1",
                taskLabel = "Fishing",
            )
            // 验证单条 essential 行（Progress）进 UI 与落盘只触发一次 renderText
            assertEquals("Single entry should renderText once for both UI and session log", 1, renderCalls.get())

            // 模拟被 Agent 停止的任务：Tasker.Task.Failed(cancelled) 挂起，直到 TaskFinished 产出带 5 字段的行
            runner.emit(
                RunnerEvent.Callback("Tasker.Task.Failed", """{"entry":"PetitFishing","status":6000,"reason":"cancelled"}"""),
                "exec-u1",
                taskLabel = "Fishing",
            )
            runner.emit(
                RunnerEvent.TaskFinished(
                    index = 0,
                    success = false,
                    cancelled = false,
                    taskInstanceId = "fish-inst-1",
                    taskAttempt = 2,
                    outcome = TaskOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
                    causeEventId = "ev-root-cause-1",
                    eventId = "ev-tf-1",
                ),
                "exec-u1",
                taskLabel = "Fishing",
            )
            val failedResult = ExecutionResult.Failed(
                reason = UiText.Verbatim("Model failed"),
                errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
                causeEventId = "ev-root-cause-1",
                stopOrigin = StopOrigin.BUSINESS_FAILURE,
            )
            runner.emit(RunnerEvent.ExecutionFinished(failedResult), "exec-u1")
            recorder.end("exec-u1", RunEndReason.Ran(failedResult))

            val sessionFile = File(logDir, "run").listFiles()!!.single()
            val lenient = Json { ignoreUnknownKeys = true }
            val lines = sessionFile.readLines()
                .filter { it.isNotBlank() }
                .map { lenient.decodeFromString(RunSessionRecord.serializer(), it) }
                .filterIsInstance<RunSessionRecord.Line>()

            val progressLine = lines.first()
            assertEquals("fish-inst-1", progressLine.taskInstanceId)
            assertEquals(2, progressLine.taskAttempt)
            assertEquals(EventOutcome.STARTED.name, progressLine.outcome)

            val stoppedTaskLine = lines[1]
            assertEquals("fish-inst-1", stoppedTaskLine.taskInstanceId)
            assertEquals(2, stoppedTaskLine.taskAttempt)
            assertEquals(ObservabilityErrorCode.MODEL_INFER_FAILED, stoppedTaskLine.errorCode)
            assertEquals("ev-root-cause-1", stoppedTaskLine.causeEventId)
            assertEquals(EventOutcome.FAILED.name, stoppedTaskLine.outcome)

            val failedNoteLine = lines[2]
            assertEquals("fish-inst-1", failedNoteLine.taskInstanceId)
            assertEquals(2, failedNoteLine.taskAttempt)
            assertEquals(ObservabilityErrorCode.MODEL_INFER_FAILED, failedNoteLine.errorCode)
            assertEquals("ev-root-cause-1", failedNoteLine.causeEventId)
            assertEquals(EventOutcome.FAILED.name, failedNoteLine.outcome)
        }
    }

    @Test
    fun `AppLogWriter tracks droppedCount on overflow and emits summary notice on recovery`() = runTest {
        val logDir = File(tempDir, "app_log").apply { mkdirs() }
        val testDispatcher = StandardTestDispatcher(testScheduler)
        val writer = AppLogWriter(
            dispatcher = testDispatcher,
            logDirProvider = { logDir },
            queueCapacity = 2,
        )
        try {
            // 在消费者尚未调度前连发 5 条：前 2 条入缓冲，后 3 条溢出计入 droppedCount
            repeat(5) { idx ->
                writer.submit(Log.INFO, "TestTag", "msg-$idx")
            }
            assertEquals(3L, writer.droppedCount())

            // 推进协程执行消费者，恢复写入时必须输出汇总丢弃提示
            testScheduler.advanceUntilIdle()

            val logFile = File(logDir, "app.log")
            assertTrue(logFile.isFile)
            val content = logFile.readText()
            assertTrue("Expected overflow drop summary in app.log: $content", "Dropped 3 log entries" in content)
            assertTrue("Expected totalDropped=3 in app.log: $content", "totalDropped=3" in content)
            assertTrue("Expected buffered entry msg-0", "msg-0" in content)
        } finally {
            writer.closeForTest()
        }
    }

    @Test
    fun `RunLogComposer tracks suppressedCount during flood and emits aggregated recovery notice`() {
        val composer = RunLogComposer(onMetric = null)
        val ctx = RunLogContext(currentTaskName = "TestTask")
        var id = 0L

        repeat(14) { idx ->
            val entry = composer.compose(RunnerEvent.AgentOutput("line-$idx", fromStderr = false), ++id, 0L, ctx)
            assertEquals(RunLogKind.Agent, entry?.kind)
        }
        // 第 15 条触发洪泛，后续 3 条被抑制
        val floodWarn = composer.compose(RunnerEvent.AgentOutput("line-14", fromStderr = false), ++id, 0L, ctx)
        assertEquals(RunLogKind.Warning, floodWarn?.kind)
        repeat(3) { idx ->
            val suppressed = composer.compose(RunnerEvent.AgentOutput("extra-$idx", fromStderr = false), ++id, 100L, ctx)
            assertEquals(null, suppressed)
        }
        assertEquals(4, composer.currentSuppressedCount)

        // 窗口过期后恢复：必须携带被抑制计数 4 并重置内部计数
        val recovered = composer.compose(RunnerEvent.AgentOutput("after", fromStderr = false), ++id, 2_500L, ctx)
        assertNotNull(recovered)
        assertEquals(RunLogKind.Warning, recovered!!.kind)
        assertEquals(
            UiText.Resource(R.string.run_log_agent_flood_recovered_with_count, listOf(4)),
            recovered.text,
        )
        assertEquals(0, composer.currentSuppressedCount)
    }

    @Test
    fun `ExecAgentHost preserves original log severity for stderr and PETIT level prefixes`() {
        assertEquals(Ln.Level.ERROR, resolveAgentLogLevel("anything", fromStderr = true))
        assertEquals(Ln.Level.ERROR, resolveAgentLogLevel("@@PETIT:ERR@@ fatal failure", fromStderr = false))
        assertEquals(Ln.Level.WARN, resolveAgentLogLevel("  @@PETIT:WARN@@ low fps", fromStderr = false))
        assertEquals(Ln.Level.DEBUG, resolveAgentLogLevel("@@PETIT:DEBUG@@ probe detail", fromStderr = false))
        assertEquals(Ln.Level.INFO, resolveAgentLogLevel("@@PETIT:INFO@@ normal step", fromStderr = false))
        assertEquals(Ln.Level.INFO, resolveAgentLogLevel("@@PETIT:OK@@ step done", fromStderr = false))
        assertEquals(Ln.Level.INFO, resolveAgentLogLevel("plain stdout line", fromStderr = false))
    }

    @Test
    fun `ServiceBootLogger async single-writer flushes via flushBlocking and redacts via UnifiedRedactor`() {
        val extDir = File(tempDir, "boot_ext")
        val intDir = File(tempDir, "boot_int")
        ServiceBootLogger.resetForTest(externalDebugDir = extDir, internalFallbackDir = intDir)

        ServiceBootLogger.event(
            "TEST_ASYNC",
            "ip=192.168.1.20:5555 email=user@example.com code=XBGD2026TEST path=/sdcard/a/b.log",
        )
        ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "test_event",
            evidence = mapOf(
                "raw_ocr" to "SensitiveScreen",
                "note" to "adb://10.0.0.2:5555 uid=100234567",
            ),
            critical = true,
        )
        assertTrue(ServiceBootLogger.flushBlocking())

        val files = ServiceBootLogger.diagnosticFiles()
        assertEquals(2, files.size)
        val combined = files.joinToString("\n") { it.readText() }
        listOf(
            "192.168.1.20",
            "user@example.com",
            "XBGD2026TEST",
            "/sdcard/a/b.log",
            "SensitiveScreen",
            "adb://10.0.0.2:5555",
            "100234567",
        ).forEach { secret ->
            assertFalse("ServiceBootLogger leaked [$secret]: $combined", secret in combined)
        }
    }

    @Test
    fun `RunLogRecorder clears prior task errorCode on task switch and ignores late TaskFinished overwrite`() {
        val dispatcher = UnconfinedTestDispatcher()
        runTest(dispatcher) {
            val logDir = File(tempDir, "recorder_cross_task").apply { mkdirs() }
            mockkObject(AppPaths, MaaDispatchers)
            every { AppPaths.LOG_DIR } returns logDir
            every { MaaDispatchers.IO } returns dispatcher

            val runner = RecordingEventRunnerPort()
            val recorder = RunLogRecorder(
                focusDispatcher = FocusDispatcher(
                    projectRepository = FakeProjectRepository(
                        ProjectState.Ready(
                            ProjectDefinition(
                                name = "demo",
                                version = "1",
                                controllers = listOf(ControllerDefinition()),
                                resources = emptyList(),
                                tasks = emptyList(),
                                groups = emptyList(),
                                options = emptyMap(),
                                templates = emptyList(),
                            ),
                            emptyList(),
                        ),
                    ),
                    resolver = PassthroughFocusContentResolver,
                    runnerPort = runner,
                    scope = backgroundScope,
                ),
                store = RunSessionLogStore(),
                renderText = { text -> (text as? UiText.Verbatim)?.value ?: "<res>" },
                includeDetails = { false },
                scope = backgroundScope,
                clock = { 1_766_000_000_000L },
            )

            val plan = RunPlan(
                projectName = "demo",
                projectVersion = "1",
                controller = ControllerDefinition(),
                resource = ResourceDefinition("official", listOf("resource"), label = "official"),
                runConfigurationId = RunConfigurationId("cfg-2"),
                tasks = listOf(
                    RuntimeTask("TaskA", "TaskA", emptyList(), label = "TaskA", taskInstanceId = "task-a"),
                    RuntimeTask("TaskB", "TaskB", emptyList(), label = "TaskB", taskInstanceId = "task-b"),
                ),
            )

            recorder.begin(plan, "exec-cross")
            // 1. TaskA 失败带 errorCode=MODEL_INFER_FAILED
            runner.emit(
                RunnerEvent.Progress("TaskA", 0, 2, taskInstanceId = "task-a", taskAttempt = 1),
                "exec-cross",
                taskLabel = "TaskA",
            )
            runner.emit(
                RunnerEvent.TaskFinished(
                    index = 0,
                    success = false,
                    taskInstanceId = "task-a",
                    taskAttempt = 1,
                    outcome = TaskOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.MODEL_INFER_FAILED,
                    eventId = "ev-a-fail",
                ),
                "exec-cross",
                taskLabel = "TaskA",
            )

            // 2. 切到 TaskB：必须清空上一任务 errorCode
            runner.emit(
                RunnerEvent.Progress("TaskB", 1, 2, taskInstanceId = "task-b", taskAttempt = 1),
                "exec-cross",
                taskLabel = "TaskB",
            )
            // 3. TaskA 的晚到回调（late = true）到达：绝不得覆写当前 TaskB 的 activeTraceContext
            runner.emit(
                RunnerEvent.TaskFinished(
                    index = 0,
                    success = false,
                    taskInstanceId = "task-a",
                    taskAttempt = 1,
                    outcome = TaskOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                    eventId = "ev-a-late",
                    late = true,
                ),
                "exec-cross",
                taskLabel = "TaskA",
            )
            recorder.note("exec-cross", RunNote.Info, UiText.Verbatim("task-b-running-note"))

            // 4. 整轮以无显式 errorCode 的 Failed 结束，验证不会从 TaskA 残留串入 errorCode
            val failedNoCode = ExecutionResult.Failed(
                reason = UiText.Verbatim("Generic end failure"),
                errorCode = null,
                stopOrigin = StopOrigin.BUSINESS_FAILURE,
            )
            runner.emit(RunnerEvent.ExecutionFinished(failedNoCode), "exec-cross")
            recorder.end("exec-cross", RunEndReason.Ran(failedNoCode))

            val sessionFile = File(logDir, "run").listFiles()!!.single()
            val lenient = Json { ignoreUnknownKeys = true }
            val lines = sessionFile.readLines()
                .filter { it.isNotBlank() }
                .map { lenient.decodeFromString(RunSessionRecord.serializer(), it) }
                .filterIsInstance<RunSessionRecord.Line>()

            val noteLine = lines.first { it.text == "task-b-running-note" }
            assertEquals("task-b", noteLine.taskInstanceId)
            assertEquals(1, noteLine.taskAttempt)
            assertEquals(null, noteLine.errorCode)

            val endFailLine = lines.first { it.text == "Generic end failure" }
            assertEquals("task-b", endFailLine.taskInstanceId)
            assertEquals(1, endFailLine.taskAttempt)
            assertEquals("TaskA errorCode must not bleed into TaskB", null, endFailLine.errorCode)
        }
    }

    @Test
    fun `RunSessionLogStore cleanup protects active open session file even when maxFiles is zero`() = runTest {
        val logDir = File(tempDir, "session_active_guard").apply { mkdirs() }
        mockkObject(AppPaths, MaaDispatchers)
        every { AppPaths.LOG_DIR } returns logDir
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined

        val store = RunSessionLogStore()
        val now = System.currentTimeMillis()
        val closedWriter = checkNotNull(store.open(now - 20_000L, listOf("closed-task")))
        closedWriter.close()

        val activeWriter = checkNotNull(store.open(now - 10_000L, listOf("active-task")))
        try {
            assertEquals(2, store.list().size)
            val deletedWhileActive = store.cleanup(keepDays = 0, maxFiles = 0, maxTotalBytes = 0L)
            assertEquals("Only closed session should be deleted while active session stays open", 1, deletedWhileActive)
            val remaining = store.list()
            assertEquals(1, remaining.size)
        } finally {
            activeWriter.close()
        }

        // 关闭后即可正常参与裁剪
        assertEquals(1, store.cleanup(keepDays = 30, maxFiles = 0, maxTotalBytes = 0L))
        assertTrue(store.list().isEmpty())
    }
}
