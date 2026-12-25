package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.FrameStageTimings
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.nio.file.Files
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.zip.ZipFile
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.joinAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

private class ConcurrencyAssertingLogBackend : SqliteLogBackend {
    private val rows = mutableListOf<LogEvent>()
    private val activeWriters = AtomicInteger(0)
    private var nextId = 1L
    var initialized = false
        private set

    override fun initializeSchema() {
        assertEquals("Concurrent writer detected during init", 1, activeWriters.incrementAndGet())
        try {
            initialized = true
        } finally {
            activeWriters.decrementAndGet()
        }
    }

    override fun insertBatch(events: List<LogEvent>) {
        assertEquals("Single-writer invariant violated", 1, activeWriters.incrementAndGet())
        try {
            for (e in events) {
                rows += e.copy(id = nextId++)
            }
        } finally {
            activeWriters.decrementAndGet()
        }
    }

    override fun query(filter: LogQueryFilter): List<LogEvent> {
        val built = LogSqlSchema.buildSelect(filter)
        assertEquals("SQL placeholder count must match bound args", built.sql.count { it == '?' }, built.args.size)

        return rows.asSequence()
            .filter { it.level.severity >= filter.minLevel.severity }
            .filter { filter.sessionId == null || it.sessionId == filter.sessionId }
            .filter { filter.taskId == null || it.taskId == filter.taskId }
            .filter { filter.modules.isEmpty() || it.module in filter.modules }
            .filter { filter.keyword.isNullOrBlank() || it.message.contains(filter.keyword, ignoreCase = true) }
            .filter { filter.minTotalFrameMs == null || it.timings.totalMs >= filter.minTotalFrameMs }
            .filter { filter.fromEpochMs == null || it.timestampEpochMs >= filter.fromEpochMs }
            .filter { filter.toEpochMs == null || it.timestampEpochMs <= filter.toEpochMs }
            .sortedWith(compareBy<LogEvent> { it.timestampEpochMs }.thenBy { it.id })
            .drop(filter.offset.coerceAtLeast(0))
            .take(filter.limit.coerceIn(1, 5_000))
            .toList()
    }

    override fun pruneOldestBeyond(maxRows: Int): Int {
        assertEquals("Single-writer invariant violated on prune", 1, activeWriters.incrementAndGet())
        try {
            if (rows.size <= maxRows) return 0
            val keepIds = rows.sortedByDescending { it.id }.take(maxRows).map { it.id }.toSet()
            val before = rows.size
            rows.removeAll { it.id !in keepIds }
            return before - rows.size
        } finally {
            activeWriters.decrementAndGet()
        }
    }

    override fun countAll(): Int = rows.size

    override fun close() = Unit
}

/**
 * 严格校验 `backendLock` 串行不变量的测试后端：
 * 任何读/写操作若在 `close()` 之后或与 `close()` 并发进入，立即记录违规并抛异常（模拟 Android SQLite use-after-close）。
 */
private class CloseCheckingStructuredBackend : StructuredSqliteLogBackend {
    private val closed = AtomicBoolean(false)
    private val activeOps = AtomicInteger(0)
    private val rows = mutableListOf<LogEvent>()
    private val structuredRows = mutableListOf<StructuredLogEvent>()
    private val snapshots = LinkedHashMap<String, AuthoritativeRunSnapshot>()
    val firstViolation = AtomicReference<Throwable?>(null)

    private inline fun <T> guardedOp(op: String, block: () -> T): T {
        if (activeOps.incrementAndGet() != 1) {
            val err = IllegalStateException("Concurrent access with close/other op during $op")
            firstViolation.compareAndSet(null, err)
            activeOps.decrementAndGet()
            throw err
        }
        try {
            if (closed.get()) {
                val err = IllegalStateException("SQLite backend use-after-close during $op")
                firstViolation.compareAndSet(null, err)
                throw err
            }
            return block()
        } finally {
            activeOps.decrementAndGet()
        }
    }

    override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2

    override fun initializeSchema() = guardedOp("initializeSchema") {}

    override fun insertBatch(events: List<LogEvent>) {
        guardedOp("insertBatch") {
            rows.addAll(events)
        }
    }

    override fun query(filter: LogQueryFilter): List<LogEvent> = guardedOp("query") {
        rows.take(filter.limit.coerceIn(1, 5_000))
    }

    override fun pruneOldestBeyond(maxRows: Int): Int = guardedOp("pruneOldestBeyond") { 0 }

    override fun countAll(): Int = guardedOp("countAll") { rows.size }

    override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
        guardedOp("insertStructuredBatch") {
            structuredRows.addAll(events)
        }
    }

    override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = guardedOp("queryStructured") {
        structuredRows.take(filter.limit.coerceIn(1, 5_000))
    }

    override fun pruneStructuredBeyond(maxRows: Int): Int = guardedOp("pruneStructuredBeyond") { 0 }

    override fun countStructured(): Int = guardedOp("countStructured") { structuredRows.size }

    override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = guardedOp("upsertSessionSnapshot") {
        val key = snapshot.executionId ?: "app:${snapshot.appSessionId}"
        snapshots[key] = snapshot
    }

    override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> =
        guardedOp("queryUnclosedSessionSnapshots") {
            snapshots.values.filter { it.appSessionId != excludeAppSessionId }
        }

    override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
        guardedOp("queryLatestSnapshot") {
            snapshots.values.lastOrNull { executionId.isNullOrBlank() || it.executionId == executionId }
        }

    override fun close() {
        if (activeOps.incrementAndGet() != 1) {
            val err = IllegalStateException("close() raced with active backend operation")
            firstViolation.compareAndSet(null, err)
        }
        try {
            closed.set(true)
        } finally {
            activeOps.decrementAndGet()
        }
    }
}

class SingleWriterSqliteLogTest {

    @Test
    fun `sql schema builds parameterized multi-condition queries and composite WAL indexes`() {
        assertTrue(LogSqlSchema.ddlStatements.any { it.contains("idx_logs_session_ts") })
        assertTrue(LogSqlSchema.ddlStatements.any { it.contains("idx_logs_total_ms") })

        val built = LogSqlSchema.buildSelect(
            LogQueryFilter(
                sessionId = "run-99",
                modules = setOf("vision.ort", "vision.neon"),
                minLevel = LogLevel.WARN,
                keyword = "throttle",
                minTotalFrameMs = 16.6,
                limit = 50,
                offset = 10,
            ),
        )
        assertTrue(built.sql.contains("session_id = ?"))
        assertTrue(built.sql.contains("module IN (?,?)"))
        assertTrue(built.sql.contains("total_ms >= ?"))
        assertEquals(built.sql.count { it == '?' }, built.args.size)
    }

    @Test
    fun `single writer serializes concurrent producers records PI ConfigAck and exports redacted zip`() = runBlocking {
        val dir = Files.createTempDirectory("petit-sqlite-test").toFile()
        try {
            val backend = ConcurrencyAssertingLogBackend()
            val store = SingleWriterLogStore(
                backend = backend,
                baseDispatcher = Dispatchers.Default,
                inMemoryRingCapacity = 16,
                maxPersistedRows = 30,
            )
            store.use {
                val overrideObj = Json.parseToJsonElement(
                    """{"PetitCoastalFishing":{"custom_action_param":{"patrol_minutes":30}}}""",
                ) as JsonObject
                val stamp = PiPipelineDeepMerger.stampTaskOverride(
                    sessionId = "run-42",
                    taskName = "PetitCoastalFishing",
                    entryNode = "PetitCoastalFishing",
                    mergedOverrides = listOf(overrideObj),
                )
                val ack = PiConfigAck(
                    sessionId = "run-42",
                    taskName = "PetitCoastalFishing",
                    appliedConfigHash = stamp.configHash,
                    ortAllowSpinningDisabled = true,
                    appliedSummary = "patrol_minutes=30",
                )
                val ackLog = store.recordVerifiedConfigAck(stamp, ack, timestampEpochMs = 1_000L)
                assertTrue(backend.initialized)
                assertEquals(SingleWriterLogStore.MODULE_CONFIG_ACK, ackLog.module)
                assertEquals(stamp.configHash, ackLog.configHash)

                val jobs = (1..8).map { worker ->
                    launch(Dispatchers.Default) {
                        for (step in 1..5) {
                            val idx = (worker - 1) * 5 + step
                            store.append(
                                LogEvent(
                                    timestampEpochMs = 1_000L + idx,
                                    sessionId = "run-42",
                                    taskId = "PetitCoastalFishing",
                                    module = if (idx % 4 == 0) "vision.ort" else "vision.neon",
                                    level = if (idx == 40) LogLevel.WARN else LogLevel.INFO,
                                    message = "Player uid: 102863335 frame=$idx token=Bearer secret_abc1234567890",
                                    timings = FrameStageTimings(
                                        captureMs = 1.5,
                                        cvGateMs = 0.4,
                                        inferMs = if (idx % 4 == 0) 14.0 else 0.0,
                                        actionMs = 0.6,
                                    ),
                                    configHash = stamp.configHash,
                                ),
                            )
                        }
                    }
                }
                jobs.joinAll()

                assertEquals(30, store.totalPersistedCount())
                assertEquals(16, store.recentInMemorySnapshot().size)

                val slowInferFrames = store.query(
                    LogQueryFilter(
                        sessionId = "run-42",
                        modules = setOf("vision.ort"),
                        minTotalFrameMs = 15.0,
                    ),
                )
                assertTrue(slowInferFrames.isNotEmpty())
                assertTrue(slowInferFrames.all { it.module == "vision.ort" && it.timings.totalMs >= 15.0 })

                val zipFile = dir.resolve("diag.zip")
                store.exportDiagnosticZip(sessionId = "run-42", stamps = listOf(stamp), outputZipFile = zipFile)
                assertTrue(zipFile.isFile && zipFile.length() > 0L)

                ZipFile(zipFile).use { zf ->
                    val jsonl = zf.getInputStream(zf.getEntry("events.jsonl")).bufferedReader().readText()
                    assertFalse("Player UID must be redacted", jsonl.contains("102863335"))
                    assertFalse("Bearer token must be redacted", jsonl.contains("secret_abc1234567890"))
                    assertTrue(jsonl.contains("[REDACTED_UID]"))
                    assertTrue(jsonl.contains("[REDACTED_SECRET]"))
                }
            }
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `concurrent close and queries never hit closed backend or throw`() = runBlocking {
        repeat(15) { round ->
            val backend = CloseCheckingStructuredBackend()
            val store = SingleWriterLogStore(
                backend = backend,
                baseDispatcher = Dispatchers.Default,
                inMemoryRingCapacity = 32,
                maxPersistedRows = 100,
                appSessionId = "app-round-$round",
            )
            store.append(
                LogEvent(
                    timestampEpochMs = 1_000L + round,
                    sessionId = "exec-$round",
                    taskId = "TaskA",
                    module = "runner",
                    level = LogLevel.INFO,
                    message = "seed-$round",
                ),
            )
            store.appendStructured(
                StructuredLogEvent(
                    appSessionId = "app-round-$round",
                    executionId = "exec-$round",
                    eventId = "ev-seed-$round",
                    source = "runner",
                    wallTime = "2026-12-25T00:00:00Z",
                    wallTimeEpochMs = 1_000L + round,
                    stage = "run",
                    event = "started",
                    outcome = EventOutcome.STARTED,
                ),
            )
            val snapshot = RunProgressAggregator("app-round-$round").currentSnapshot()
            store.saveSnapshot(snapshot)

            val startGate = CountDownLatch(1)
            val workers = listOf(
                launch(Dispatchers.Default) {
                    startGate.await(2, TimeUnit.SECONDS)
                    repeat(20) { i ->
                        store.query(LogQueryFilter(sessionId = "exec-$round", limit = 20))
                        store.queryStructured(StructuredEventFilter(executionId = "exec-$round", limit = 20))
                        store.queryLatestSnapshot(executionId = "exec-$round")
                        store.totalPersistedCount()
                        if (i % 5 == 0) {
                            store.markUnclosedSessionsInterrupted(currentAppSessionId = "other-app-$round")
                        }
                    }
                },
                launch(Dispatchers.Default) {
                    startGate.await(2, TimeUnit.SECONDS)
                    repeat(20) { i ->
                        store.append(
                            LogEvent(
                                timestampEpochMs = 2_000L + i,
                                sessionId = "exec-$round",
                                taskId = "TaskA",
                                module = "runner",
                                level = LogLevel.INFO,
                                message = "msg-$i",
                            ),
                        )
                    }
                },
                launch(Dispatchers.Default) {
                    startGate.await(2, TimeUnit.SECONDS)
                    store.close()
                },
            )
            startGate.countDown()
            workers.joinAll()

            // 关闭后继续调用全部查询/恢复接口均应安全回退内存态，绝不触碰已关闭后端
            val postQuery = store.query(LogQueryFilter(sessionId = "exec-$round", limit = 10))
            assertTrue(postQuery.isNotEmpty())
            val postStructured = store.queryStructured(StructuredEventFilter(executionId = "exec-$round", limit = 10))
            assertTrue(postStructured.isNotEmpty())
            store.queryLatestSnapshot(executionId = "exec-$round")
            assertEquals(0, store.totalPersistedCount())
            assertTrue(store.markUnclosedSessionsInterrupted().isEmpty())

            val violation = backend.firstViolation.get()
            assertEquals("Round $round detected backend lock/use-after-close violation: $violation", null, violation)
        }
    }
}
