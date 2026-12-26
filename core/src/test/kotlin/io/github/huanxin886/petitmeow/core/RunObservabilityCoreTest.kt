package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.ErrorRetryPolicy
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StopSource
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import java.io.IOException
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

private class InMemoryStructuredBackend(
    private val failOnInit: Boolean = false,
    @Volatile var failOnStructuredWrite: Boolean = false,
    private val blockFirstNonCriticalWrite: CountDownLatch? = null,
    private val releaseBlockedWrite: CountDownLatch? = null,
) : StructuredSqliteLogBackend {
    val legacyRows = mutableListOf<LogEvent>()
    val structuredRows = linkedMapOf<String, StructuredLogEvent>()
    val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()
    private var nextLegacyId = 1L
    private var version = 1
    private var blockedOnce = false

    override fun initializeSchema() {
        if (failOnInit) throw IOException("simulated sqlite init failure: disk full")
        version = LogSqlSchema.SCHEMA_VERSION_V2
    }

    override fun schemaVersion(): Int = version

    override fun insertBatch(events: List<LogEvent>) {
        if (failOnStructuredWrite) throw IOException("ENOSPC: disk full")
        for (e in events) legacyRows += e.copy(id = nextLegacyId++)
    }

    override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
        if (failOnStructuredWrite) throw IOException("ENOSPC: disk full")
        for (e in events) {
            if (!e.critical && !blockedOnce && blockFirstNonCriticalWrite != null && releaseBlockedWrite != null) {
                blockedOnce = true
                blockFirstNonCriticalWrite.countDown()
                releaseBlockedWrite.await(5, TimeUnit.SECONDS)
            }
            structuredRows.putIfAbsent(e.eventId, e)
        }
    }

    override fun query(filter: LogQueryFilter): List<LogEvent> = legacyRows
        .filter { filter.sessionId == null || it.sessionId == filter.sessionId }
        .filter { it.level.severity >= filter.minLevel.severity }
        .drop(filter.offset)
        .take(filter.limit)

    override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = structuredRows.values
        .asSequence()
        .filter { filter.appSessionId == null || it.appSessionId == filter.appSessionId }
        .filter { filter.executionId == null || it.executionId == filter.executionId }
        .filter { filter.taskInstanceId == null || it.taskInstanceId == filter.taskInstanceId }
        .filter { filter.stage == null || it.stage == filter.stage }
        .filter { filter.errorCode == null || it.errorCode == filter.errorCode }
        .filter { !filter.onlyCritical || it.critical }
        .sortedWith(compareBy<StructuredLogEvent> { it.seq ?: Long.MAX_VALUE })
        .drop(filter.offset)
        .take(filter.limit)
        .toList()

    override fun pruneOldestBeyond(maxRows: Int): Int {
        if (legacyRows.size <= maxRows) return 0
        val dropCount = legacyRows.size - maxRows
        repeat(dropCount) { legacyRows.removeAt(0) }
        return dropCount
    }

    override fun pruneStructuredBeyond(maxRows: Int): Int {
        if (structuredRows.size <= maxRows) return 0
        val kept = structuredRows.values.sortedWith(
            compareByDescending<StructuredLogEvent> { it.critical }.thenByDescending { it.seq ?: 0L },
        ).take(maxRows).map { it.eventId }.toSet()
        val before = structuredRows.size
        structuredRows.keys.retainAll(kept)
        return before - structuredRows.size
    }

    override fun countAll(): Int = legacyRows.size
    override fun countStructured(): Int = structuredRows.size

    override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
        if (failOnStructuredWrite) throw IOException("ENOSPC: snapshot write failed")
        val key = snapshot.executionId ?: "app:${snapshot.appSessionId}"
        val existing = snapshots[key]
        if (existing == null || snapshot.snapshotRevision >= existing.snapshotRevision) {
            snapshots[key] = snapshot
        }
    }

    override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> =
        snapshots.values.filter {
            it.appSessionId != excludeAppSessionId && it.sessionPhase != SessionLifecyclePhase.ENDED
        }

    override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
        snapshots.values
            .filter { executionId == null || it.executionId == executionId }
            .filter {
                !onlyFailed || it.sessionOutcome in setOf(
                    SessionOutcome.FAILED,
                    SessionOutcome.COMPLETED_WITH_FAILURES,
                    SessionOutcome.NOT_RUN,
                    SessionOutcome.INTERRUPTED,
                )
            }
            .maxByOrNull { it.updatedAtEpochMs }

    override fun close() = Unit
}

class RunObservabilityCoreTest {

    @Test
    fun `duplicate task names with distinct instance ids stay isolated and settle once`() {
        var now = 1_000L
        val agg = RunProgressAggregator(appSessionId = "app-s1", clock = { now++ })
        agg.beginRun(
            executionId = "run-1",
            attemptId = "att-1",
            plannedTasks = listOf(
                PlannedTaskSpec("patrol-a", "PetitCoastalFishing", "Coastal Patrol #1"),
                PlannedTaskSpec("patrol-b", "PetitCoastalFishing", "Coastal Patrol #2"),
            ),
        )

        agg.onTaskStarted("run-1", "patrol-a", taskAttempt = 1)
        val mid = agg.currentSnapshot()
        assertEquals(1, mid.queueSummary.currentTaskOneBasedIndex)
        assertEquals("patrol-a", mid.queueSummary.currentTaskInstanceId)
        assertEquals(0, mid.queueSummary.settledCount)
        // 无“加半格”：运行中但未结算时千分比为 0
        assertEquals(0, mid.queueSummary.settledPermille())

        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "patrol-a",
            taskAttempt = 1,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "e-1",
        )
        agg.onTaskStarted("run-1", "patrol-b", taskAttempt = 1)
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "patrol-b",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "e-2",
            errorCode = ObservabilityErrorCode.PATROL_PIER_ENTRY,
            evidence = mapOf("lap" to "1"),
        )

        val snap = agg.currentSnapshot()
        assertEquals(2, snap.queueSummary.planned)
        assertEquals(2, snap.queueSummary.started)
        assertEquals(1, snap.queueSummary.succeeded)
        assertEquals(1, snap.queueSummary.failed)
        assertEquals(2, snap.queueSummary.settledCount)
        assertEquals(1000, snap.queueSummary.settledPermille())
        assertEquals(TaskLifecycleStatus.SUCCEEDED, snap.tasks[0].status)
        assertEquals(TaskLifecycleStatus.FAILED, snap.tasks[1].status)
        assertEquals(ObservabilityErrorCode.PATROL_PIER_ENTRY, snap.primaryFailure?.errorCode)
    }

    @Test
    fun `retry does not inflate planned total and late stale callbacks do not overwrite terminal state`() {
        var now = 2_000L
        val agg = RunProgressAggregator(appSessionId = "app-s2", clock = { now++ })
        agg.beginRun(
            executionId = "run-1",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game"),
                PlannedTaskSpec("patrol-1", "PetitCoastalFishing", "Coastal Patrol"),
            ),
        )

        // attempt 1 失败
        agg.onTaskStarted("run-1", "start-1", taskAttempt = 1)
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "e-fail-1",
            errorCode = ObservabilityErrorCode.CAPTURE_STALE,
            evidence = mapOf("frameId" to "12", "ageMs" to "8500"),
        )
        // attempt 2 重试同一实例：不增加总数
        agg.onTaskStarted("run-1", "start-1", taskAttempt = 2)
        // attempt 1 的迟到回调到达：必须标为迟到且不覆盖 attempt 2
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.CANCELLED,
            eventId = "e-late-1",
        )
        assertEquals(TaskLifecycleStatus.RUNNING, agg.currentSnapshot().tasks[0].status)
        assertEquals(1, agg.currentSnapshot().tasks[0].lateCallbacks.size)
        assertEquals("stale_attempt_result", agg.currentSnapshot().tasks[0].lateCallbacks.single().reason)

        // attempt 2 成功结算；之后再收到重复结算回调不可篡改终态
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "start-1",
            taskAttempt = 2,
            status = TaskLifecycleStatus.SUCCEEDED,
            eventId = "e-ok-2",
        )
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "start-1",
            taskAttempt = 2,
            status = TaskLifecycleStatus.FAILED,
            eventId = "e-dup-2",
        )

        val snap = agg.currentSnapshot()
        assertEquals(2, snap.queueSummary.planned)
        assertEquals(1, snap.queueSummary.started)
        assertEquals(1, snap.queueSummary.succeeded)
        assertEquals(0, snap.queueSummary.failed)
        assertEquals(TaskLifecycleStatus.SUCCEEDED, snap.tasks[0].status)
        assertEquals(2, snap.tasks[0].currentAttempt)
        assertEquals(1, snap.tasks[0].retryCount)
        assertEquals(2, snap.tasks[0].lateCallbacks.size)

        // 开启下一轮 run-2 后，run-1 的迟到结果落入 run-1 归档记录，绝不污染 run-2
        agg.endRun("run-1", SessionOutcome.COMPLETED_WITH_FAILURES)
        agg.beginRun(
            executionId = "run-2",
            plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
        )
        agg.onTaskStarted("run-2", "start-1", taskAttempt = 1)
        agg.onTaskSettled(
            executionId = "run-1",
            taskInstanceId = "start-1",
            taskAttempt = 2,
            status = TaskLifecycleStatus.FAILED,
            eventId = "e-old-run-late",
        )

        assertEquals("run-2", agg.currentSnapshot().executionId)
        assertEquals(TaskLifecycleStatus.RUNNING, agg.currentSnapshot().tasks[0].status)
        assertTrue(agg.currentSnapshot().tasks[0].lateCallbacks.isEmpty())
        val run1Archive = agg.snapshotForExecution("run-1")
        assertNotNull(run1Archive)
        assertEquals(3, run1Archive!!.tasks[0].lateCallbacks.size)
        assertEquals("stale_execution", run1Archive.tasks[0].lateCallbacks.last().reason)
    }

    @Test
    fun `bounded wait and unbounded progress never emit fake percentage and patrol counts ordered closure only`() {
        val waitHud = CurrentTaskProgress.BoundedWait(
            stage = "world_ready",
            waitedMs = 150_000L,
            timeoutMs = 300_000L,
            lastValidStage = "title_enter",
        )
        assertNull("150s/300s HUD wait must never be reported as 50%", waitHud.percent)

        val unbounded = CurrentTaskProgress.Unbounded(
            status = "patrolling",
            elapsedMs = 45_000L,
            lastValidProgress = "pier_checkpoint",
        )
        assertNull(unbounded.percent)

        val determinate = CurrentTaskProgress.Determinate(completedUnits = 2, totalUnits = 5)
        assertEquals(40, determinate.percent)

        // OCR 未命中跳过不计为点击成功
        val custom = CurrentTaskProgress.CustomAction(
            currentStepOneBased = 4,
            totalSteps = 5,
            stepKind = "wait_unique_ocr",
            waitedMs = 1_100L,
            timeoutMs = 3_000L,
            actualInjections = 0,
            confirmedInjections = 0,
            ocrSkippedCount = 1,
        )
        assertEquals(0, custom.actualInjections)
        assertEquals(0, custom.confirmedInjections)
        assertEquals(1, custom.ocrSkippedCount)
    }

    @Test
    fun `primary business failure cannot be overwritten by user cancel or display rebuild`() {
        val agg = RunProgressAggregator(appSessionId = "app-s3", clock = { 5_000L })
        agg.beginRun(
            executionId = "run-fail",
            plannedTasks = listOf(
                PlannedTaskSpec("start-1", "PetitStartApp", "Start Game", providesWorldReady = true),
                PlannedTaskSpec("patrol-1", "PetitCoastalFishing", "Patrol", requiresWorldReady = true),
            ),
        )
        agg.onTaskStarted("run-fail", "start-1", taskAttempt = 1)
        agg.onTaskSettled(
            executionId = "run-fail",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            status = TaskLifecycleStatus.FAILED,
            eventId = "e-hud-timeout",
            stage = "world_ready",
            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            evidence = mapOf("framework" to "SUCCEEDED", "hudConfirmed" to "false", "timeoutMs" to "300000"),
            postTimeoutInputEvidenceCount = 0,
        )
        agg.onTaskSettled(
            executionId = "run-fail",
            taskInstanceId = "patrol-1",
            taskAttempt = 0,
            status = TaskLifecycleStatus.BLOCKED,
            eventId = "e-patrol-blocked",
            stage = "dispatch",
            errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
            causeEventId = "e-hud-timeout",
        )
        // 后续触发停止/取消与屏幕重建，均不能把失败轮次改写成 CANCELLED 或 COMPLETED
        agg.onStopRequested("run-fail", StopSource.USER_CANCEL)
        agg.updateDisplaySummary(DisplaySnapshotSummary(displayId = 3, displayGeneration = 2L))
        val ended = agg.endRun("run-fail", SessionOutcome.CANCELLED)

        assertEquals(SessionLifecyclePhase.ENDED, ended.sessionPhase)
        assertEquals(SessionOutcome.FAILED, ended.sessionOutcome)
        assertEquals(StopSource.BUSINESS_FAILURE, ended.stopSource)
        assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, ended.primaryFailure?.errorCode)
        assertEquals("e-hud-timeout", ended.tasks[1].causeEventId)
        assertEquals(0, ended.tasks[1].currentAttempt)
    }

    @Test
    fun `sqlite store degrades safely on init failure and disk full without throwing`() = runBlocking {
        val brokenInitStore = SingleWriterLogStore(
            backend = InMemoryStructuredBackend(failOnInit = true),
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-broken",
        )
        brokenInitStore.use { store ->
            val res = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-broken",
                    executionId = "run-err",
                    eventId = "e-crit-1",
                    source = "runner",
                    sourceSeq = 1L,
                    wallTime = "2026-12-12T10:05:00+08:00",
                    wallTimeEpochMs = 1_700_000_000_000L,
                    stage = "world_ready",
                    event = "task_ended",
                    outcome = EventOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                    critical = true,
                ),
            )
            assertTrue(res.accepted)
            assertTrue(res.degradedToMemory)
            assertTrue(store.currentHealth().degraded)
            assertEquals("obs_warn_diagnostics_incomplete", store.currentHealth().incompleteNoticeKey)
            val fallbackEvents = store.queryStructured(StructuredEventFilter(executionId = "run-err"))
            assertEquals(1, fallbackEvents.size)
            assertEquals("e-crit-1", fallbackEvents.single().eventId)
        }

        val diskFullStore = SingleWriterLogStore(
            backend = InMemoryStructuredBackend(failOnStructuredWrite = true),
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-full",
        )
        diskFullStore.use { store ->
            val res = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-full",
                    executionId = null,
                    eventId = "e-auth-1",
                    source = "auth",
                    sourceSeq = 1L,
                    wallTime = "2026-12-12T10:05:00+08:00",
                    wallTimeEpochMs = 1_700_000_000_000L,
                    stage = "auth",
                    event = "auth_failed",
                    outcome = EventOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.AUTH_BINDER_PENDING,
                    critical = true,
                ),
            )
            assertTrue(res.accepted)
            assertTrue(res.degradedToMemory)
            assertTrue(store.currentHealth().degraded)
            assertEquals(1, store.recentStructuredInMemorySnapshot().size)
        }
    }

    @Test
    fun `queue overload drops non-critical metrics with counter while critical terminal events always pass`() = runBlocking {
        val writeEntered = CountDownLatch(1)
        val releaseWrite = CountDownLatch(1)
        val backend = InMemoryStructuredBackend(
            blockFirstNonCriticalWrite = writeEntered,
            releaseBlockedWrite = releaseWrite,
        )
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.IO,
            maxPendingNonCritical = 1,
            appSessionId = "app-overload",
        )
        store.use {
            val firstMetric = async(Dispatchers.IO) {
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = "app-overload",
                        executionId = "run-q",
                        eventId = "m-1",
                        source = "metrics",
                        sourceSeq = 1L,
                        wallTime = "2026-12-12T10:05:00+08:00",
                        stage = "capture",
                        event = "fps_sample",
                        critical = false,
                    ),
                    isMetric = true,
                )
            }
            assertTrue("First metric should enter backend write", writeEntered.await(3, TimeUnit.SECONDS))

            // 队列已达上限 1：第二条普通指标应被立刻丢弃并记 droppedMetricsCount，不阻塞
            val dropped = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-overload",
                    executionId = "run-q",
                    eventId = "m-2",
                    source = "metrics",
                    sourceSeq = 2L,
                    wallTime = "2026-12-12T10:05:01+08:00",
                    stage = "capture",
                    event = "fps_sample",
                    critical = false,
                ),
                isMetric = true,
            )
            assertTrue(dropped.droppedByOverload)
            assertFalse(dropped.accepted)
            assertEquals(1L, store.currentHealth().droppedMetricsCount)
            assertTrue(store.currentHealth().degraded)

            // 关键终态事件走可靠通路，绝不因过载被丢弃
            val criticalJob = async(Dispatchers.IO) {
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = "app-overload",
                        executionId = "run-q",
                        eventId = "crit-stop",
                        source = "runner",
                        sourceSeq = 1L,
                        wallTime = "2026-12-12T10:05:02+08:00",
                        stage = "session",
                        event = "stop_requested",
                        outcome = EventOutcome.FAILED,
                        errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                        critical = true,
                    ),
                )
            }

            releaseWrite.countDown()
            assertTrue(firstMetric.await().accepted)
            val critResult = criticalJob.await()
            assertTrue(critResult.accepted)
            assertFalse(critResult.droppedByOverload)
            assertTrue(backend.structuredRows.containsKey("crit-stop"))
            assertFalse(backend.structuredRows.containsKey("m-2"))
        }
    }

    @Test
    fun `idempotent dedup, sourceSeq gap detection, cold-start interrupted recovery, and legacy v1 fallback work`() = runBlocking {
        val backend = InMemoryStructuredBackend()
        // 预先植入旧版 v1 `run_logs` 记录与一条上一进程未闭合会话
        backend.legacyRows += LogEvent(
            id = 7L,
            timestampEpochMs = 1_700_000_000_000L,
            sessionId = "legacy-run-1",
            taskId = "PetitStartApp",
            module = "runner.lifecycle",
            level = LogLevel.WARN,
            message = "Legacy run note without structured columns",
        )
        backend.snapshots["prev-run-9"] = AuthoritativeRunSnapshot(
            snapshotRevision = 4L,
            appSessionId = "prev-app-session",
            executionId = "prev-run-9",
            sessionPhase = SessionLifecyclePhase.RUNNING,
            sessionOutcome = SessionOutcome.PENDING,
            updatedAtEpochMs = 1_700_000_000_000L,
        )

        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "new-app-session",
        )
        store.use {
            // 1. 幂等去重与 sourceSeq 缺口检测
            val r1 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "new-app-session",
                    eventId = "ev-1",
                    source = "auth",
                    sourceSeq = 1L,
                    wallTime = "2026-12-12T10:00:00+08:00",
                    stage = "auth",
                    event = "auth_check",
                ),
            )
            val dup = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "new-app-session",
                    eventId = "ev-1",
                    source = "auth",
                    sourceSeq = 1L,
                    wallTime = "2026-12-12T10:00:00+08:00",
                    stage = "auth",
                    event = "auth_check",
                ),
            )
            val gap = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "new-app-session",
                    eventId = "ev-3",
                    source = "auth",
                    sourceSeq = 3L,
                    wallTime = "2026-12-12T10:00:02+08:00",
                    stage = "auth",
                    event = "auth_callback",
                ),
            )
            assertTrue(r1.accepted)
            assertTrue(dup.deduplicated)
            assertTrue(gap.accepted)
            assertTrue(gap.sourceSeqGapDetected)
            assertEquals(2L, gap.expectedSourceSeq)

            // 2. 冷启未闭合会话标 INTERRUPTED
            val recovered = store.markUnclosedSessionsInterrupted(nowEpochMs = 1_700_000_050_000L)
            assertEquals(1, recovered.size)
            assertEquals(SessionLifecyclePhase.ENDED, recovered.single().sessionPhase)
            assertEquals(SessionOutcome.INTERRUPTED, recovered.single().sessionOutcome)
            assertTrue(recovered.single().unclosedFromPreviousProcess)

            // 3. 兼容读取旧版 v1 `run_logs`：缺失字段严格为 null / unknown，绝不写 0
            val legacyEvents = store.queryStructured(
                StructuredEventFilter(executionId = "legacy-run-1"),
                includeLegacyFallback = true,
            )
            assertEquals(1, legacyEvents.size)
            val legacy = legacyEvents.single()
            assertEquals(1, legacy.schemaVersion)
            assertEquals("unknown", legacy.appSessionId)
            assertNull(legacy.taskAttempt)
            assertNull(legacy.displayId)
            assertNull(legacy.displayGeneration)
            assertNull(legacy.frameId)
            assertNull(legacy.elapsedMs)
            assertEquals(EventOutcome.UNKNOWN, legacy.outcome)
        }
    }

    @Test
    fun `privacy redactor and config whitelist strip credentials, tokens, raw ocr, uid, and device addresses`() {
        val rawConfig = mapOf(
            "backend" to "SHIZUKU",
            "resolutionPreset" to "1080P",
            "patrolOnly" to "true",
            "lock_pin" to "123456",
            "shizuku_token" to "shz_secret_token_9999",
            "api_key" to "sk-live-abcdef1234567890",
            "raw_ocr" to "PlayerName Lv.99 Coin 99999",
            "player_uid" to "102863335",
            "device_address" to "192.168.1.42:5555",
            "custom_unlisted_dump" to "do_not_export_me",
        )
        val filtered = ObservabilityRedactor.filterConfigWhitelist(rawConfig, configHash = "abc123")
        assertEquals(setOf("backend", "resolutionPreset", "patrolOnly"), filtered.fields.keys)
        assertEquals(7, filtered.omittedKeyCount)
        val configJson = DiagnosticExportFormatter.encodeConfigJson(filtered)
        listOf("123456", "shz_secret_token_9999", "sk-live-abcdef1234567890", "PlayerName", "102863335", "192.168.1.42", "do_not_export_me")
            .forEach { secret ->
                assertFalse("Config export leaked $secret", configJson.contains(secret))
            }

        val rawEvidence = mapOf(
            "framework" to "SUCCEEDED",
            "raw_ocr" to "Sensitive Full Screen Text",
            "ocr_text" to "Also Sensitive",
            "shizuku_token" to "tok_1234567890",
            "unlock_pin" to "987654",
            "device_address" to "10.0.0.8:5555",
            "note" to "connected adb://192.168.1.8:5555 uid: 102863335 pin=246810 api_key=sk-1234567890abcdef",
        )
        val sanitized = ObservabilityRedactor.sanitizeEvidence(rawEvidence)
        assertEquals(setOf("framework", "note"), sanitized.keys)
        val note = sanitized["note"]!!
        listOf("192.168.1.8", "5555", "102863335", "246810", "sk-1234567890abcdef").forEach { leaked ->
            assertFalse("Sanitized note leaked $leaked: $note", note.contains(leaked))
        }
    }

    @Test
    fun `error code catalog resolves all core codes, marks LOG_DIR_UNWRITABLE degradable, and preserves unknown codes`() {
        val required = listOf(
            ObservabilityErrorCode.AUTH_BINDER_PENDING,
            ObservabilityErrorCode.AUTH_CALLBACK_TIMEOUT,
            ObservabilityErrorCode.PI_ROOT_UNAVAILABLE,
            ObservabilityErrorCode.PI_ENTRY_UNREADABLE,
            ObservabilityErrorCode.LOG_DIR_UNWRITABLE,
            ObservabilityErrorCode.DISPLAY_TARGET_MISMATCH,
            ObservabilityErrorCode.CAPTURE_STALE,
            ObservabilityErrorCode.FRAME_WHITE_PERSISTENT,
            ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            ObservabilityErrorCode.DEPENDENCY_NOT_READY,
            ObservabilityErrorCode.RESULT_MISSING,
            ObservabilityErrorCode.PATROL_INLAND_EXIT,
            ObservabilityErrorCode.PATROL_PIER_ENTRY,
            ObservabilityErrorCode.OCR_NOT_FOUND,
            ObservabilityErrorCode.OCR_AMBIGUOUS,
        )
        required.forEach { code ->
            assertNotNull("Missing error code $code", ObservabilityErrorCode.lookup(code))
        }
        assertTrue(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.LOG_DIR_UNWRITABLE))
        assertEquals(ErrorRetryPolicy.DEGRADE_AND_CONTINUE, ObservabilityErrorCode.lookup(ObservabilityErrorCode.IME_POLICY_UNTRUSTED_SKIPPED)?.retryPolicy)
        assertFalse(ObservabilityErrorCode.isDegradableOnly(ObservabilityErrorCode.PI_ROOT_UNAVAILABLE))

        val unknown = ObservabilityErrorCode.describe("FUTURE_AGENT_CODE_99", moduleHint = "patrol", evidence = mapOf("k" to "v"))
        assertFalse(unknown.known)
        assertEquals("FUTURE_AGENT_CODE_99", unknown.code)
        assertEquals("patrol", unknown.module)
        assertEquals("v", unknown.evidence["k"])

        // 验证无任务（executionId=null）仍能渲染授权诊断摘要
        val agg = RunProgressAggregator("app-auth-only", clock = { 9_000L })
        agg.recordAuthAttempt(
            attemptId = "att-1",
            stage = "auth",
            outcome = EventOutcome.FAILED,
            errorCode = ObservabilityErrorCode.AUTH_BINDER_PENDING,
            evidence = mapOf("backend" to "SHIZUKU", "binderPing" to "false"),
            wallTime = "2026-12-12T16:41:48+08:00",
        )
        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.AuthAndBoot,
            snapshot = agg.currentSnapshot(),
            events = emptyList(),
            health = agg.currentSnapshot().diagnosticsHealth,
        )
        assertTrue(summary.contains("execution_id: null"))
        assertTrue(summary.contains("AUTH_BINDER_PENDING"))
    }

    @Test
    fun `sourceSeq watermarks are isolated per appSessionId and executionId so run 2 seq 1 failures are never dropped`() = runBlocking {
        val backend = InMemoryStructuredBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-multi-run",
        )
        store.use {
            // Run 1 emits sourceSeq 1 and 2 on source="runner"
            val r1s1 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-multi-run",
                    executionId = "exec-1",
                    eventId = "ev-r1-1",
                    source = "runner",
                    sourceSeq = 1L,
                    wallTime = "2026-12-14T10:00:00+08:00",
                    stage = "task",
                    event = "task_ended",
                    outcome = EventOutcome.SUCCEEDED,
                ),
            )
            val r1s2 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-multi-run",
                    executionId = "exec-1",
                    eventId = "ev-r1-2",
                    source = "runner",
                    sourceSeq = 2L,
                    wallTime = "2026-12-14T10:00:05+08:00",
                    stage = "task",
                    event = "task_ended",
                    outcome = EventOutcome.SUCCEEDED,
                ),
            )
            // Run 2 starts fresh at sourceSeq=1 with a critical failure event: must be accepted, never deduplicated
            val r2s1 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-multi-run",
                    executionId = "exec-2",
                    eventId = "ev-r2-1-fail",
                    source = "runner",
                    sourceSeq = 1L,
                    wallTime = "2026-12-14T10:01:00+08:00",
                    stage = "task",
                    event = "task_ended",
                    outcome = EventOutcome.FAILED,
                    errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                    critical = true,
                ),
            )
            // Within Run 2, duplicate sourceSeq=1 is still rejected and gap 1 -> 3 still sets gapDetected
            val r2dup = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-multi-run",
                    executionId = "exec-2",
                    eventId = "ev-r2-1-dup",
                    source = "runner",
                    sourceSeq = 1L,
                    wallTime = "2026-12-14T10:01:01+08:00",
                    stage = "task",
                    event = "task_ended",
                ),
            )
            val r2gap = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-multi-run",
                    executionId = "exec-2",
                    eventId = "ev-r2-3",
                    source = "runner",
                    sourceSeq = 3L,
                    wallTime = "2026-12-14T10:01:02+08:00",
                    stage = "task",
                    event = "task_ended",
                ),
            )
            // Different appSessionId with executionId=null also gets an isolated watermark
            val s2auth = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-other-session",
                    executionId = null,
                    eventId = "ev-other-auth-1",
                    source = "auth",
                    sourceSeq = 1L,
                    wallTime = "2026-12-14T10:02:00+08:00",
                    stage = "auth",
                    event = "auth_state_changed",
                ),
            )

            assertTrue(r1s1.accepted)
            assertTrue(r1s2.accepted)
            assertTrue("Run 2 sourceSeq=1 critical failure must not be swallowed", r2s1.accepted)
            assertFalse(r2s1.deduplicated)
            assertFalse(r2s1.sourceSeqGapDetected)
            assertTrue(backend.structuredRows.containsKey("ev-r2-1-fail"))
            assertTrue(r2dup.deduplicated)
            assertFalse(r2dup.accepted)
            assertTrue(r2gap.accepted)
            assertTrue(r2gap.sourceSeqGapDetected)
            assertEquals(2L, r2gap.expectedSourceSeq)
            assertTrue(s2auth.accepted)
        }
    }

    @Test
    fun `non-critical quota releases on cancellation before writerLane and snapshots never regress revision`() = runBlocking {
        val writeEntered = CountDownLatch(1)
        val releaseWrite = CountDownLatch(1)
        val backend = InMemoryStructuredBackend(
            blockFirstNonCriticalWrite = writeEntered,
            releaseBlockedWrite = releaseWrite,
        )
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.IO,
            maxPendingNonCritical = 2,
            appSessionId = "app-quota-cancel",
        )
        store.use {
            // 1. 第一条占住 writerLane（配额 1/2）
            val blocker = async(Dispatchers.IO) {
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = "app-quota-cancel",
                        executionId = "run-c",
                        eventId = "ev-block-1",
                        source = "metrics",
                        sourceSeq = 1L,
                        wallTime = "2026-12-15T10:00:00+08:00",
                        stage = "capture",
                        event = "fps_sample",
                        critical = false,
                    ),
                    isMetric = true,
                )
            }
            assertTrue(writeEntered.await(3, TimeUnit.SECONDS))

            // 2. 第二条进入排队（配额 2/2），在进入 writerLane 前被取消 -> 外层 finally 必须立即归还配额
            val queuedReserved = CompletableDeferred<Unit>()
            val observer = launch(Dispatchers.IO, start = CoroutineStart.UNDISPATCHED) {
                store.liveStructuredEvents.collect { ev ->
                    if (ev.eventId == "ev-queued-cancel") {
                        queuedReserved.complete(Unit)
                    }
                }
            }
            val queued = launch(Dispatchers.IO) {
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = "app-quota-cancel",
                        executionId = "run-c",
                        eventId = "ev-queued-cancel",
                        source = "metrics",
                        sourceSeq = 2L,
                        wallTime = "2026-12-15T10:00:01+08:00",
                        stage = "capture",
                        event = "fps_sample",
                        critical = false,
                    ),
                    isMetric = true,
                )
            }
            // 等待 queued 协程完成配额预留并进入 writerLane 排队，验证此时 2/2 配额已满（第 3 条直接被过载丢弃）
            withTimeout(3_000L) { queuedReserved.await() }
            observer.cancel()
            val overloadProbe = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-quota-cancel",
                    executionId = "run-c",
                    eventId = "ev-overload-probe",
                    source = "metrics",
                    sourceSeq = 20L,
                    wallTime = "2026-12-15T10:00:01+08:00",
                    stage = "capture",
                    event = "fps_sample",
                    critical = false,
                ),
                isMetric = true,
            )
            assertFalse(overloadProbe.accepted)
            assertTrue(overloadProbe.droppedByOverload)

            // 在放行 blocker 前先发起取消（保证 queued 在进入 writerLane 前即已被取消），
            // 再放行 blocker 释放 limitedParallelism(1) 单线程通道，避免 join 干等 blocker 5s 超时自锁
            queued.cancel()
            releaseWrite.countDown()
            queued.join()
            assertTrue(queued.isCancelled)

            // 放行第一条写入后，配额必须完全回零，连续写入 2 条新非关键事件都应被接纳而非永久过载
            assertTrue(blocker.await().accepted)
            assertFalse(backend.structuredRows.containsKey("ev-queued-cancel"))

            val after1 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-quota-cancel",
                    executionId = "run-c",
                    eventId = "ev-after-1",
                    source = "metrics",
                    sourceSeq = 3L,
                    wallTime = "2026-12-15T10:00:02+08:00",
                    stage = "capture",
                    event = "fps_sample",
                    critical = false,
                ),
                isMetric = true,
            )
            val after2 = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-quota-cancel",
                    executionId = "run-c",
                    eventId = "ev-after-2",
                    source = "metrics",
                    sourceSeq = 4L,
                    wallTime = "2026-12-15T10:00:03+08:00",
                    stage = "capture",
                    event = "fps_sample",
                    critical = false,
                ),
                isMetric = true,
            )
            assertTrue(after1.accepted)
            assertFalse(after1.droppedByOverload)
            assertTrue(after2.accepted)
            assertFalse(after2.droppedByOverload)
        }

        // 3. 内存降级场景下快照版本号严格防倒退（rev=5 先到，rev=3 后到不可覆盖）
        val degradedBackend = InMemoryStructuredBackend(failOnStructuredWrite = true)
        val degradedStore = SingleWriterLogStore(
            backend = degradedBackend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-snap-rev",
        )
        degradedStore.use {
            val newer = AuthoritativeRunSnapshot(
                snapshotRevision = 5L,
                appSessionId = "app-snap-rev",
                executionId = "exec-rev",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.COMPLETED,
                updatedAtEpochMs = 2_000L,
            )
            val stale = AuthoritativeRunSnapshot(
                snapshotRevision = 3L,
                appSessionId = "app-snap-rev",
                executionId = "exec-rev",
                sessionPhase = SessionLifecyclePhase.RUNNING,
                sessionOutcome = SessionOutcome.PENDING,
                updatedAtEpochMs = 3_000L,
            )
            degradedStore.saveSnapshot(newer)
            degradedStore.saveSnapshot(stale)

            val loaded = degradedStore.queryLatestSnapshot(executionId = "exec-rev")
            assertNotNull(loaded)
            assertEquals(5L, loaded!!.snapshotRevision)
            assertEquals(SessionLifecyclePhase.ENDED, loaded.sessionPhase)
            assertEquals(SessionOutcome.COMPLETED, loaded.sessionOutcome)
        }

        // 4. 跨会话 SQLite 写盘降级：Run 1 已落库，Run 2 写库失败仅留内存时，queryLatestSnapshot(null) 必须返回更新的 Run 2
        val crossSessionBackend = InMemoryStructuredBackend(failOnStructuredWrite = false)
        val crossSessionStore = SingleWriterLogStore(
            backend = crossSessionBackend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-cross-session",
        )
        crossSessionStore.use {
            val run1Db = AuthoritativeRunSnapshot(
                snapshotRevision = 2L,
                appSessionId = "app-cross-session",
                executionId = "exec-run-1-db",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.COMPLETED,
                updatedAtEpochMs = 1_000L,
            )
            crossSessionStore.saveSnapshot(run1Db)

            crossSessionBackend.failOnStructuredWrite = true
            val run2Mem = AuthoritativeRunSnapshot(
                snapshotRevision = 1L,
                appSessionId = "app-cross-session",
                executionId = "exec-run-2-mem",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                updatedAtEpochMs = 2_000L,
            )
            crossSessionStore.saveSnapshot(run2Mem)

            val latestAny = crossSessionStore.queryLatestSnapshot(executionId = null)
            assertNotNull(latestAny)
            assertEquals("exec-run-2-mem", latestAny!!.executionId)
            assertEquals(SessionOutcome.FAILED, latestAny.sessionOutcome)
            assertEquals(2_000L, latestAny.updatedAtEpochMs)
        }
    }

    @Test
    fun `new run_id and healthy frame recovery clear stale FRAME_WHITE_PERSISTENT in displaySummary`() {
        val agg = RunProgressAggregator(appSessionId = "app-stale-white", clock = { 10_000L })
        agg.beginRun(
            executionId = "run-1",
            plannedTasks = listOf(PlannedTaskSpec("t1", "PetitClaimMail", "Mail")),
        )
        agg.updateDisplaySummary(
            DisplaySnapshotSummary(
                displayId = 2,
                displayGeneration = 1L,
                frameId = 15L,
                frameAgeMs = 120L,
                readyForBusinessInput = false,
                errorCode = "FRAME_WHITE_PERSISTENT",
                unknownReason = "white_frame",
                flagTier = 1,
                displayGroupId = 0,
                effectiveFlags = "[PUBLIC, SUPPORTS_TOUCH]",
            ),
        )
        assertEquals("FRAME_WHITE_PERSISTENT", agg.currentSnapshot().displaySummary?.errorCode)

        // 1. 同轮帧健康恢复（readyForBusinessInput=true, errorCode=null）必须立即清零陈旧白屏码并保留屏元数据
        val recovered = agg.updateDisplaySummary(
            DisplaySnapshotSummary(
                displayId = 2,
                displayGeneration = 1L,
                frameId = 48L,
                frameAgeMs = 16L,
                readyForBusinessInput = true,
                errorCode = null,
            ),
        )
        assertEquals(null, recovered.displaySummary?.errorCode)
        assertEquals(true, recovered.displaySummary?.readyForBusinessInput)
        assertEquals(1, recovered.displaySummary?.flagTier)
        assertEquals(0, recovered.displaySummary?.displayGroupId)
        assertEquals("[PUBLIC, SUPPORTS_TOUCH]", recovered.displaySummary?.effectiveFlags)

        // 2. 再次写入白屏故障并结束 run-1，开启新 run-2 后上一轮陈旧 FRAME_WHITE_PERSISTENT 必须清零
        agg.updateDisplaySummary(
            DisplaySnapshotSummary(
                displayId = 2,
                displayGeneration = 1L,
                readyForBusinessInput = false,
                errorCode = "FRAME_WHITE_PERSISTENT",
            ),
        )
        agg.endRun("run-1", SessionOutcome.FAILED, errorCode = "FRAME_WHITE_PERSISTENT")
        val run2 = agg.beginRun(
            executionId = "run-2",
            plannedTasks = listOf(PlannedTaskSpec("t2", "PetitClaimFootprints", "Footprints")),
        )
        assertEquals("run-2", run2.executionId)
        assertEquals(null, run2.displaySummary?.errorCode)
        assertEquals(null, run2.displaySummary?.readyForBusinessInput)
        assertEquals(1, run2.displaySummary?.flagTier)
    }
}
