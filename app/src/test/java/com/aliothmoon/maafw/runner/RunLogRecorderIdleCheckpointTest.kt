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
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import java.io.File
import java.util.concurrent.atomic.AtomicLong
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 验证 [RunLogRecorder.end] 的空闲 WAL 截断顺序与多会话并发保护：
 * 1. 单会话正常结束进入空闲时，先落库终态快照与 `session_ended`，随后才执行 `checkpointWalOnIdle()`；
 * 2. 多个会话重叠存在时，结束非最后一个会话不触发 WAL 截断，直到全部会话空闲才触发；
 * 3. `end()` 挂起写入期间若有新会话 `begin()` 抢入，复检 `sessions.isEmpty()` 立即取消本次 WAL 截断；
 * 4. WAL 截断抛出普通异常绝不将日志存储或权威快照标记为降级。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class RunLogRecorderIdleCheckpointTest {

    private lateinit var logDir: File
    private val clockMs = AtomicLong(10_000L)

    private class RecordingWalBackend(
        @Volatile var failCheckpoint: Boolean = false,
    ) : StructuredSqliteLogBackend {
        val operations = mutableListOf<String>()
        var checkpointCalls = 0
            private set

        override fun initializeSchema() = Unit
        override fun schemaVersion(): Int = 2
        override fun insertBatch(events: List<LogEvent>) = Unit
        override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
        override fun pruneOldestBeyond(maxRows: Int): Int = 0
        override fun countAll(): Int = 0

        override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
            for (event in events) {
                operations += "structured:${event.executionId}:${event.event}"
            }
        }

        override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = emptyList()
        override fun pruneStructuredBeyond(maxRows: Int): Int = 0
        override fun countStructured(): Int = 0

        override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
            operations += "snapshot:${snapshot.executionId}:${snapshot.sessionPhase.name}"
        }

        override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
        override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null

        override fun pruneClosedSnapshotsBeyond(maxClosedRows: Int): Int {
            operations += "prune_closed:$maxClosedRows"
            return 0
        }

        override fun checkpointWalTruncate(): Boolean {
            checkpointCalls++
            operations += "wal_checkpoint"
            if (failCheckpoint) {
                throw IllegalStateException("SQLITE_BUSY: wal checkpoint blocked")
            }
            return true
        }

        override fun close() = Unit
    }

    @Before
    fun setUp() {
        logDir = createTempDirectory("recorder-idle-wal").toFile()
        AppPaths.setForTest(logDir = logDir)
    }

    @After
    fun tearDown() {
        AppPaths.resetForTest()
        MaaDispatchers.resetForTest()
        logDir.deleteRecursively()
    }

    private fun TestScope.createRecorder(
        runner: RunnerPort,
        structuredStore: SingleWriterLogStore,
    ): RunLogRecorder {
        val dispatcher = StandardTestDispatcher(testScheduler)
        MaaDispatchers.setForTest(io = dispatcher)
        return RunLogRecorder(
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
            clock = { clockMs.addAndGet(1_000L) },
            progressAggregator = RunProgressAggregator("app-idle-wal", clock = { clockMs.get() }),
            structuredStore = structuredStore,
        )
    }

    private fun samplePlan(taskName: String = "PetitStartApp"): RunPlan = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.3.7",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("official", listOf("resource"), label = "official"),
        runConfigurationId = RunConfigurationId("cfg-idle-wal"),
        tasks = listOf(
            RuntimeTask(
                taskName = taskName,
                entry = taskName,
                pipelineOverrides = emptyList(),
                label = taskName,
                taskInstanceId = "$taskName#1",
            ),
        ),
    )

    @Test
    fun `idle end triggers checkpointWalOnIdle strictly after final snapshot and session_ended writes`() = runTest {
        val backend = RecordingWalBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(testScheduler),
            appSessionId = "app-idle-wal",
        )
        store.use {
            val runner = RecordingEventRunnerPort()
            val recorder = createRecorder(runner, store)
            // 先让 FocusDispatcher / RunLogRecorder 订阅 SharedFlow
            testScheduler.runCurrent()

            recorder.begin(samplePlan(), "exec-idle-1")
            testScheduler.runCurrent()
            assertEquals("Active session must not trigger idle WAL checkpoint", 0, backend.checkpointCalls)

            val result = ExecutionResult.Completed(emptyList())
            runner.emit(RunnerEvent.ExecutionFinished(result), "exec-idle-1")
            testScheduler.runCurrent()
            recorder.end("exec-idle-1", RunEndReason.Ran(result))
            testScheduler.runCurrent()

            assertEquals(1, backend.checkpointCalls)
            val finalSnapIdx = backend.operations.indexOf("snapshot:exec-idle-1:ENDED")
            val sessionEndedIdx = backend.operations.indexOf("structured:exec-idle-1:session_ended")
            val checkpointIdx = backend.operations.indexOf("wal_checkpoint")

            assertTrue("Final ENDED snapshot must be persisted", finalSnapIdx >= 0)
            assertTrue("session_ended must be persisted after final snapshot", sessionEndedIdx > finalSnapIdx)
            assertTrue("WAL checkpoint must run strictly after session_ended", checkpointIdx > sessionEndedIdx)
        }
    }

    @Test
    fun `overlapping sessions skip checkpoint until last active session ends`() = runTest {
        val backend = RecordingWalBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(testScheduler),
            appSessionId = "app-idle-wal",
        )
        store.use {
            val runner = RecordingEventRunnerPort()
            val recorder = createRecorder(runner, store)
            testScheduler.runCurrent()

            recorder.begin(samplePlan("TaskA"), "exec-a")
            recorder.begin(samplePlan("TaskB"), "exec-b")
            testScheduler.runCurrent()

            val completed = ExecutionResult.Completed(emptyList())
            runner.emit(RunnerEvent.ExecutionFinished(completed), "exec-a")
            testScheduler.runCurrent()
            recorder.end("exec-a", RunEndReason.Ran(completed))
            testScheduler.runCurrent()

            assertEquals("Must not checkpoint while exec-b is still active", 0, backend.checkpointCalls)
            assertTrue(backend.operations.contains("structured:exec-a:session_ended"))

            runner.emit(RunnerEvent.ExecutionFinished(completed), "exec-b")
            testScheduler.runCurrent()
            recorder.end("exec-b", RunEndReason.Ran(completed))
            testScheduler.runCurrent()

            assertEquals("Final idle transition must trigger exactly one WAL checkpoint", 1, backend.checkpointCalls)
            val execBSnapIdx = backend.operations.indexOf("snapshot:exec-b:ENDED")
            val execBEndedIdx = backend.operations.indexOf("structured:exec-b:session_ended")
            val checkpointIdx = backend.operations.lastIndexOf("wal_checkpoint")
            assertTrue("Final snapshot for exec-b must be persisted", execBSnapIdx >= 0)
            assertTrue("session_ended for exec-b must follow final snapshot", execBEndedIdx > execBSnapIdx)
            assertTrue("WAL checkpoint must follow last session_ended", checkpointIdx > execBEndedIdx)
        }
    }

    @Test
    fun `new session starting before queued end writes complete aborts idle checkpoint`() = runTest {
        val backend = RecordingWalBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(testScheduler),
            appSessionId = "app-idle-wal",
        )
        store.use {
            val runner = RecordingEventRunnerPort()
            val recorder = createRecorder(runner, store)
            testScheduler.runCurrent()

            recorder.begin(samplePlan("Task1"), "exec-race-1")
            testScheduler.runCurrent()

            // NotRun 不等待 drained，end() 返回时其尾部 SQLite 顺序协程已入队但尚未执行
            recorder.end("exec-race-1", RunEndReason.NotRun(NotRunCause.Cancelled, null))
            // 新会话抢在尾部写入完成前启动，sessions 重新非空
            recorder.begin(samplePlan("Task2"), "exec-race-2")
            testScheduler.runCurrent()

            assertEquals("Re-check of sessions.isEmpty() must skip checkpoint when new session started", 0, backend.checkpointCalls)

            recorder.end("exec-race-2", RunEndReason.NotRun(NotRunCause.Cancelled, null))
            testScheduler.runCurrent()
            assertEquals(1, backend.checkpointCalls)
        }
    }

    @Test
    fun `checkpoint error during idle end never marks store or authoritative snapshot degraded`() = runTest {
        val backend = RecordingWalBackend(failCheckpoint = true)
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = StandardTestDispatcher(testScheduler),
            appSessionId = "app-idle-wal",
        )
        store.use {
            val runner = RecordingEventRunnerPort()
            val recorder = createRecorder(runner, store)
            testScheduler.runCurrent()

            recorder.begin(samplePlan(), "exec-busy-wal")
            testScheduler.runCurrent()
            recorder.end("exec-busy-wal", RunEndReason.NotRun(NotRunCause.Cancelled, null))
            testScheduler.runCurrent()

            assertEquals(1, backend.checkpointCalls)
            assertFalse("Store health must remain healthy after WAL checkpoint failure", store.currentHealth().degraded)
            assertFalse(
                "Authoritative snapshot diagnostics must remain healthy after WAL checkpoint failure",
                recorder.authoritativeSnapshot.value.diagnosticsHealth.degraded,
            )
        }
    }

    private companion object {
        val EMPTY_DEF = ProjectDefinition(
            name = "PetitMeow",
            version = "0.3.7",
            controllers = listOf(ControllerDefinition()),
            resources = emptyList(),
            tasks = emptyList(),
            groups = emptyList(),
            options = emptyMap(),
            templates = emptyList(),
        )
    }
}
