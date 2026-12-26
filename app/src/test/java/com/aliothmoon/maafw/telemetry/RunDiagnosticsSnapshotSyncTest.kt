package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.notification.RunProgressSnapshots
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import kotlin.io.path.createTempDirectory

/**
 * 验证“一次判定，多个展示面”：
 * 任务卡、悬浮窗、通知（[RunProgressSnapshots]）、诊断报告（[RunDiagnosticsStore]）与导出 `progress.json`
 * 均读取完全相同的 `snapshotRevision`，无“加半格”与假百分比，终态与首因零矛盾。
 */
class RunDiagnosticsSnapshotSyncTest {

    private lateinit var tempDir: File

    @Before
    fun setUp() {
        tempDir = createTempDirectory("diag-snapshot-sync").toFile()
    }

    @After
    fun tearDown() {
        tempDir.deleteRecursively()
    }

    @Test
    fun `task card, floating window, notification, diagnostics report, and exported progress share exact snapshotRevision`() {
        var now = 1_765_526_000_000L
        val aggregator = RunProgressAggregator(appSessionId = "app-sync-1", clock = { now += 1_000L; now })
        aggregator.beginRun(
            executionId = "run-sync-1",
            attemptId = "att-sync-1",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game", providesWorldReady = true),
                PlannedTaskSpec("patrol-1", "PetitCoastalFishing", "Coastal Patrol", requiresWorldReady = true),
            ),
        )
        aggregator.onTaskStarted("run-sync-1", "start-1", taskAttempt = 1)
        // 等待 HUD 150s/300s：不展示假百分比 50%，不加半格
        aggregator.updateCurrentTaskProgress(
            executionId = "run-sync-1",
            taskInstanceId = "start-1",
            progress = CurrentTaskProgress.BoundedWait(
                stage = "world_ready",
                waitedMs = 150_000L,
                timeoutMs = 300_000L,
                lastValidStage = "title_enter",
            ),
        )
        val waitingSnap = aggregator.currentSnapshot()
        val waitingProjection = RunProgressSnapshots.projectSurface(waitingSnap)
        assertEquals(waitingSnap.snapshotRevision, waitingProjection.snapshotRevision)
        assertEquals(waitingSnap.snapshotRevision, waitingProjection.notification.snapshotRevision)
        assertEquals(0, waitingProjection.notification.progress)
        assertFalse("Must not render fake percentage", waitingProjection.notification.contentText.contains("%"))
        assertTrue(waitingProjection.notification.contentText.contains("150s/300s"))

        // HUD 超时失败 + 后继 BLOCKED + 结束轮次
        aggregator.onTaskSettled(
            executionId = "run-sync-1",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "ev-primary-hud",
            stage = "world_ready",
            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            evidence = mapOf("framework" to "SUCCEEDED", "hudConfirmed" to "false", "timeoutMs" to "300000"),
            postTimeoutInputEvidenceCount = 0,
        )
        aggregator.onTaskSettled(
            executionId = "run-sync-1",
            taskInstanceId = "patrol-1",
            taskAttempt = 0,
            status = TaskLifecycleStatus.BLOCKED,
            eventId = "ev-blocked-patrol",
            stage = "dispatch",
            errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
            causeEventId = "ev-primary-hud",
        )
        val finalSnap = aggregator.endRun("run-sync-1", SessionOutcome.FAILED)

        // 展示面 1 & 2 & 3：任务卡 / 悬浮窗 / 通知统一投影
        val surface = RunProgressSnapshots.projectSurface(finalSnap)
        // 展示面 4：诊断报告持久化
        val store = RunDiagnosticsStore(File(tempDir, "runs"))
        val savedFile = store.saveFromAuthoritativeSnapshot(finalSnap, backend = "SHIZUKU", displayMode = "VIRTUAL")
        assertNotNull(savedFile)
        val loadedReport = store.loadReport("run-sync-1")!!
        // 展示面 5：导出 progress.json
        val progressJson = Json.parseToJsonElement(DiagnosticExportFormatter.encodeProgressJson(finalSnap)).jsonObject

        // 全部展示面 snapshotRevision 完全一致
        val expectedRev = finalSnap.snapshotRevision
        assertEquals(expectedRev, surface.snapshotRevision)
        assertEquals(expectedRev, surface.notification.snapshotRevision)
        assertEquals(expectedRev, loadedReport.snapshotRevision)
        assertEquals(expectedRev, progressJson["snapshotRevision"]!!.jsonPrimitive.long)

        // 全部展示面结局与首因完全一致
        assertEquals(SessionLifecyclePhase.ENDED, surface.phase)
        assertEquals(SessionOutcome.FAILED, surface.outcome)
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, surface.primaryErrorCode)
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, surface.notification.primaryErrorCode)
        assertEquals(RunDiagnosticReport.OUTCOME_FAILED, loadedReport.outcome)
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, loadedReport.primaryErrorCode)
        assertEquals("ev-primary-hud", loadedReport.primaryCauseEventId)
        assertEquals(0, loadedReport.postTimeoutInputs)
        assertEquals(RunTaskDiagnostic.STATUS_FAILED, loadedReport.tasks[0].status)
        assertEquals(RunTaskDiagnostic.STATUS_BLOCKED, loadedReport.tasks[1].status)
        assertEquals("ev-primary-hud", loadedReport.tasks[1].causeEventId)
        assertEquals(ErrorHintKind.WHITE_SPLASH_TIMEOUT, RunDiagnosticsStore.classifyErrorHint(loadedReport.primaryErrorCode, null))
        assertNull(waitingSnap.primaryFailure)

        // 验证 TelemetryController 场景：即使本地拼装的报告误标 ok，按权威快照归并后仍强制继承权威 revision、FAILED 与 BLOCKED，并保留 FPS/步数
        val localStaleReport = RunDiagnosticReport(
            runId = "run-sync-1",
            startedAtMs = 1_765_526_000_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            backend = "SHIZUKU",
            displayMode = "VIRTUAL",
            fpsAvg = 29.5,
            tasks = listOf(
                RunTaskDiagnostic(
                    taskId = "PetitStartApp",
                    label = "Start Game",
                    group = "boot",
                    status = RunTaskDiagnostic.STATUS_OK,
                    stepCount = 7,
                    counters = mapOf("clicks" to 2.0),
                ),
            ),
        )
        val reconciled = localStaleReport.reconciledWithAuthoritativeSnapshot(finalSnap)
        assertEquals(expectedRev, reconciled.snapshotRevision)
        assertEquals(RunDiagnosticReport.OUTCOME_FAILED, reconciled.outcome)
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, reconciled.primaryErrorCode)
        assertEquals("ev-primary-hud", reconciled.primaryCauseEventId)
        assertEquals(29.5, reconciled.fpsAvg, 0.01)
        assertEquals(7, reconciled.tasks[0].stepCount)
        val legacy = localStaleReport.tasks.single()
        for (ambiguous in listOf(
            listOf(legacy, legacy),
            listOf(legacy.copy(taskInstanceId = "different-id", taskAttempt = 1)),
            listOf(legacy.copy(taskInstanceId = "start-1", taskAttempt = 2)),
        )) {
            val isolated = localStaleReport.copy(tasks = ambiguous).reconciledWithAuthoritativeSnapshot(finalSnap)
            assertEquals(0, isolated.tasks[0].stepCount)
            assertTrue(isolated.tasks[0].counters.isEmpty())
        }
        assertEquals(RunTaskDiagnostic.STATUS_FAILED, reconciled.tasks[0].status)
        assertEquals(RunTaskDiagnostic.STATUS_BLOCKED, reconciled.tasks[1].status)
    }

    @Test
    fun `unstarted PLANNED tasks map to STATUS_PLANNED rather than STATUS_RUNNING and never borrow local metrics`() {
        var now = 1_765_526_500_000L
        val aggregator = RunProgressAggregator(appSessionId = "app-planned-1", clock = { now += 1_000L; now })
        aggregator.beginRun(
            executionId = "run-planned-1",
            attemptId = "att-planned-1",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game", providesWorldReady = true),
                PlannedTaskSpec("reel-2", "PetitAutoReel", "Auto Reel"),
            ),
        )
        aggregator.onTaskStarted("run-planned-1", "start-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "run-planned-1",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.CANCELLED,
            eventId = "ev-user-cancel",
            stage = "running",
            errorCode = "TASK_CANCELLED",
        )
        // 第二项 PetitAutoReel 从未启动（保持 PLANNED, taskAttempt = 0），整轮因用户取消结束
        val finalSnap = aggregator.endRun("run-planned-1", SessionOutcome.CANCELLED)

        val projected = RunDiagnosticReport.fromAuthoritativeSnapshot(finalSnap, backend = "ROOT", displayMode = "FOREGROUND")
        assertEquals(RunDiagnosticReport.OUTCOME_CANCELLED, projected.outcome)
        assertEquals(RunTaskDiagnostic.STATUS_CANCELLED, projected.tasks[0].status)
        assertEquals(RunTaskDiagnostic.STATUS_PLANNED, projected.tasks[1].status)
        assertEquals(0, projected.tasks[1].taskAttempt)

        // 即使本地报告误填了同名任务的步数，reconciledWithAuthoritativeSnapshot 对 PLANNED 任务也不得借用
        val localWithStaleSecond = RunDiagnosticReport(
            runId = "run-planned-1",
            startedAtMs = 1_765_526_500_000L,
            outcome = RunDiagnosticReport.OUTCOME_CANCELLED,
            tasks = listOf(
                RunTaskDiagnostic(taskId = "PetitStartApp", status = RunTaskDiagnostic.STATUS_CANCELLED, stepCount = 5),
                RunTaskDiagnostic(taskId = "PetitAutoReel", status = RunTaskDiagnostic.STATUS_RUNNING, stepCount = 99),
            ),
        )
        val reconciled = localWithStaleSecond.reconciledWithAuthoritativeSnapshot(finalSnap)
        assertEquals(RunTaskDiagnostic.STATUS_PLANNED, reconciled.tasks[1].status)
        assertEquals(0, reconciled.tasks[1].stepCount)

        // 持久化回读后仍精确保持 "planned"
        val store = RunDiagnosticsStore(File(tempDir, "runs-planned"))
        store.saveReport(reconciled)
        val loaded = store.loadReport("run-planned-1")!!
        assertEquals(RunTaskDiagnostic.STATUS_PLANNED, loaded.tasks[1].status)
    }

    @Test
    fun `reconciledWithAuthoritativeSnapshot preserves all 8 local health fields and backfills droppedNonCriticalLogs`() {
        var now = 1_765_527_000_000L
        val aggregator = RunProgressAggregator(appSessionId = "app-health-sync", clock = { now += 1_000L; now })
        aggregator.beginRun(
            executionId = "run-health-sync",
            attemptId = "att-health-sync",
            plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
        )
        aggregator.onTaskStarted("run-health-sync", "start-1", taskAttempt = 1)
        aggregator.onTaskSettled(
            executionId = "run-health-sync",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "ev-ok",
            stage = "done",
        )
        aggregator.updateDiagnosticsHealth(
            DiagnosticsHealth(
                degraded = true,
                droppedNonCriticalCount = 11L,
                degradeReason = "queue_overflow",
            ),
        )
        val snapWithDrops = aggregator.endRun("run-health-sync", SessionOutcome.COMPLETED)

        val localWithMetrics = RunDiagnosticReport(
            runId = "run-health-sync",
            startedAtMs = 1_765_527_000_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            backend = "SHIZUKU",
            displayMode = "VIRTUAL",
            batteryPct = 76,
            charging = false,
            batteryTempC = 41.2f,
            thermalStatus = "MODERATE",
            availMemMb = 1536L,
            lowMemory = true,
            appLogDropped = 5L,
            droppedNonCriticalLogs = 2L,
        )

        // 1) 权威快照含非零 droppedNonCriticalCount -> 透传全部 7 个本地字段并回填 droppedNonCriticalLogs = 11L
        val reconciled = localWithMetrics.reconciledWithAuthoritativeSnapshot(snapWithDrops)
        assertEquals(76, reconciled.batteryPct)
        assertEquals(false, reconciled.charging)
        assertEquals(41.2f, reconciled.batteryTempC!!, 1e-4f)
        assertEquals("MODERATE", reconciled.thermalStatus)
        assertEquals(1536L, reconciled.availMemMb)
        assertEquals(true, reconciled.lowMemory)
        assertEquals(5L, reconciled.appLogDropped)
        assertEquals(11L, reconciled.droppedNonCriticalLogs)
        assertEquals(true, reconciled.diagnosticsIncomplete)

        // 直接从权威快照投影时同样填充非零 droppedNonCriticalLogs
        val projected = RunDiagnosticReport.fromAuthoritativeSnapshot(snapWithDrops)
        assertEquals(11L, projected.droppedNonCriticalLogs)

        // 2) 权威快照 droppedNonCriticalCount == 0L -> 严禁把本地已记录的 droppedNonCriticalLogs 或其他 7 字段洗成 null
        val zeroDropAgg = RunProgressAggregator(appSessionId = "app-health-zero", clock = { now += 1_000L; now })
        zeroDropAgg.beginRun(
            executionId = "run-health-sync",
            attemptId = "att-health-zero",
            plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
        )
        zeroDropAgg.onTaskStarted("run-health-sync", "start-1", taskAttempt = 1)
        zeroDropAgg.onTaskSettled(
            executionId = "run-health-sync",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "ev-ok-2",
            stage = "done",
        )
        val snapZeroDrops = zeroDropAgg.endRun("run-health-sync", SessionOutcome.COMPLETED)
        val reconciledZero = localWithMetrics.reconciledWithAuthoritativeSnapshot(snapZeroDrops)
        assertEquals(76, reconciledZero.batteryPct)
        assertEquals(false, reconciledZero.charging)
        assertEquals(41.2f, reconciledZero.batteryTempC!!, 1e-4f)
        assertEquals("MODERATE", reconciledZero.thermalStatus)
        assertEquals(1536L, reconciledZero.availMemMb)
        assertEquals(true, reconciledZero.lowMemory)
        assertEquals(5L, reconciledZero.appLogDropped)
        assertEquals(2L, reconciledZero.droppedNonCriticalLogs)
        assertNull(RunDiagnosticReport.fromAuthoritativeSnapshot(snapZeroDrops).droppedNonCriticalLogs)
    }
}
