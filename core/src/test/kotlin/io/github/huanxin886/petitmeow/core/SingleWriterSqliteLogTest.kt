package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.FrameStageTimings
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.QueueProgressSummary
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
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
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.joinAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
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
    fun `degraded write after schema init forces queryStructured and query to fall back to memory ring`() = runBlocking {
        var failStructuredWrites = false
        var dbStructuredQueryCalls = 0
        var dbLegacyQueryCalls = 0
        var dbCountCalls = 0
        val backend = object : StructuredSqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
            override fun insertBatch(events: List<LogEvent>) = Unit
            override fun query(filter: LogQueryFilter): List<LogEvent> {
                dbLegacyQueryCalls++
                return emptyList()
            }
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int {
                dbCountCalls++
                return 0
            }
            override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
                if (failStructuredWrites) throw IllegalStateException("SQLITE_FULL: disk full")
            }
            override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> {
                dbStructuredQueryCalls++
                return emptyList()
            }
            override fun countStructured(): Int = 0
            override fun pruneStructuredBeyond(maxRows: Int): Int = 0
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = Unit
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
            override fun close() = Unit
        }

        SingleWriterLogStore(backend = backend, baseDispatcher = Dispatchers.Default).use { store ->
            // 先让 schemaReady = true，再在后续写入触发磁盘满降级
            store.ensureInitialized()
            failStructuredWrites = true

            val event = StructuredLogEvent(
                appSessionId = store.appSessionId,
                executionId = "exec-degraded",
                eventId = "evt-disk-full-1",
                source = "runner",
                wallTime = "2026-12-26T00:00:00Z",
                wallTimeEpochMs = 10_000L,
                stage = "task",
                event = "task_finished",
                outcome = EventOutcome.SUCCEEDED,
                critical = true,
            )
            val appendRes = store.appendStructured(event)
            assertTrue(appendRes.accepted)
            assertTrue(appendRes.degradedToMemory)
            assertTrue(store.currentHealth().degraded)

            store.append(
                LogEvent(
                    timestampEpochMs = 10_001L,
                    sessionId = "exec-degraded",
                    taskId = "t1",
                    module = "runner",
                    level = LogLevel.INFO,
                    message = "in-memory-fallback-line",
                ),
            )

            // 降级后 ensureInitializedLocked 必须优先返回 false，直接回退内存环而非查空 SQLite
            val structured = store.queryStructured(StructuredEventFilter(executionId = "exec-degraded"))
            assertEquals(1, structured.size)
            assertEquals("evt-disk-full-1", structured.single().eventId)
            assertEquals("Must not query SQLite after backendDegraded=true", 0, dbStructuredQueryCalls)

            val legacy = store.query(LogQueryFilter(sessionId = "exec-degraded"))
            assertEquals(1, legacy.size)
            assertEquals("in-memory-fallback-line", legacy.single().message)
            assertEquals("Must not hit SQLite query() when degraded", 0, dbLegacyQueryCalls)

            assertEquals(0, store.totalPersistedCount())
            assertEquals("Must not hit SQLite countAll() when degraded", 0, dbCountCalls)
        }
    }

    @Test
    fun `read write and recovery methods rethrow CancellationException and JVM Error without degrading`() = runBlocking {
        val dir = Files.createTempDirectory("petit-rethrow-test").toFile()
        try {
            fun newThrowingStore(throwableFactory: () -> Throwable): SingleWriterLogStore {
                val backend = object : StructuredSqliteLogBackend {
                    override fun initializeSchema() = Unit
                    override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
                    override fun insertBatch(events: List<LogEvent>) { throw throwableFactory() }
                    override fun query(filter: LogQueryFilter): List<LogEvent> { throw throwableFactory() }
                    override fun pruneOldestBeyond(maxRows: Int): Int = 0
                    override fun countAll(): Int { throw throwableFactory() }
                    override fun insertStructuredBatch(events: List<StructuredLogEvent>) { throw throwableFactory() }
                    override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> { throw throwableFactory() }
                    override fun countStructured(): Int = 0
                    override fun pruneStructuredBeyond(maxRows: Int): Int = 0
                    override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) { throw throwableFactory() }
                    override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? { throw throwableFactory() }
                    override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> { throw throwableFactory() }
                    override fun close() = Unit
                }
                return SingleWriterLogStore(backend = backend, baseDispatcher = Dispatchers.Default)
            }

            suspend fun assertRethrown(expectedClass: Class<out Throwable>, block: suspend () -> Unit) {
                try {
                    block()
                    fail("Expected ${expectedClass.simpleName} to be rethrown")
                } catch (t: Throwable) {
                    assertTrue("Expected ${expectedClass.simpleName}, got ${t::class.java.simpleName}", expectedClass.isInstance(t))
                }
            }

            val sampleLog = LogEvent(
                timestampEpochMs = 1_000L,
                sessionId = "s1",
                taskId = "t1",
                module = "m",
                level = LogLevel.INFO,
                message = "msg",
            )
            val sampleStructured = StructuredLogEvent(
                appSessionId = "app-1",
                executionId = "s1",
                eventId = "e1",
                source = "test",
                wallTime = "2026-12-26T00:00:00Z",
                wallTimeEpochMs = 1_000L,
                stage = "task",
                event = "step",
            )
            val sampleSnap = AuthoritativeRunSnapshot(
                appSessionId = "app-1",
                executionId = "s1",
                sessionPhase = SessionLifecyclePhase.RUNNING,
                sessionOutcome = SessionOutcome.PENDING,
                queueSummary = QueueProgressSummary(planned = 1),
                updatedAtEpochMs = 1_000L,
                snapshotRevision = 1L,
            )

            for ((factory, expectedClass) in listOf(
                ({ CancellationException("cancelled") } to CancellationException::class.java),
                ({ AssertionError("fatal jvm error") } to AssertionError::class.java),
            )) {
                newThrowingStore(factory).use { store ->
                    assertRethrown(expectedClass) { store.append(sampleLog) }
                    assertRethrown(expectedClass) { store.appendStructured(sampleStructured) }
                    assertRethrown(expectedClass) { store.saveSnapshot(sampleSnap) }
                    assertRethrown(expectedClass) { store.markUnclosedSessionsInterrupted() }
                    assertRethrown(expectedClass) { store.query(LogQueryFilter(sessionId = "s1")) }
                    assertRethrown(expectedClass) { store.queryStructured(StructuredEventFilter(executionId = "s1")) }
                    assertRethrown(expectedClass) { store.queryLatestSnapshot(executionId = "s1") }
                    assertRethrown(expectedClass) { store.totalPersistedCount() }
                    assertRethrown(expectedClass) {
                        store.exportDiagnosticZip("s1", emptyList(), dir.resolve("rethrow-${expectedClass.simpleName}.zip"))
                    }
                    assertFalse("Rethrown ${expectedClass.simpleName} must not mark store degraded", store.currentHealth().degraded)
                }
            }
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `read and recovery methods serialize with close under backendLock without use-after-close`() = runBlocking {
        val dir = Files.createTempDirectory("petit-lock-close-").toFile()
        try {
            val useAfterCloseViolations = AtomicInteger(0)
            val concurrentOverlapViolations = AtomicInteger(0)
            for (round in 1..40) {
                val activeOps = AtomicInteger(0)
                val closedFlag = AtomicBoolean(false)
                val backend = object : StructuredSqliteLogBackend {
                    private fun <T> guarded(block: () -> T): T {
                        if (activeOps.incrementAndGet() > 1) concurrentOverlapViolations.incrementAndGet()
                        if (closedFlag.get()) useAfterCloseViolations.incrementAndGet()
                        try {
                            Thread.yield()
                            return block()
                        } finally {
                            activeOps.decrementAndGet()
                        }
                    }

                    override fun initializeSchema() = guarded { Unit }
                    override fun schemaVersion(): Int = guarded { LogSqlSchema.SCHEMA_VERSION_V2 }
                    override fun insertBatch(events: List<LogEvent>) = guarded { Unit }
                    override fun query(filter: LogQueryFilter): List<LogEvent> = guarded { emptyList() }
                    override fun pruneOldestBeyond(maxRows: Int): Int = guarded { 0 }
                    override fun countAll(): Int = guarded { 0 }
                    override fun insertStructuredBatch(events: List<StructuredLogEvent>) = guarded { Unit }
                    override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = guarded { emptyList() }
                    override fun countStructured(): Int = guarded { 0 }
                    override fun pruneStructuredBeyond(maxRows: Int): Int = guarded { 0 }
                    override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = guarded { Unit }
                    override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = guarded { null }
                    override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = guarded { emptyList() }
                    override fun close() {
                        if (activeOps.incrementAndGet() > 1) concurrentOverlapViolations.incrementAndGet()
                        try {
                            Thread.yield()
                            closedFlag.set(true)
                        } finally {
                            activeOps.decrementAndGet()
                        }
                    }
                }

                val store = SingleWriterLogStore(backend = backend, baseDispatcher = Dispatchers.Default)
                store.ensureInitialized()
                val readerJob = launch(Dispatchers.Default) {
                    store.query(LogQueryFilter(sessionId = "r-$round"))
                    store.queryStructured(StructuredEventFilter(executionId = "r-$round"))
                    store.queryLatestSnapshot(executionId = "r-$round")
                    store.totalPersistedCount()
                    store.markUnclosedSessionsInterrupted()
                    store.exportDiagnosticZip("r-$round", emptyList(), dir.resolve("diag-$round.zip"))
                }
                val closerJob = launch(Dispatchers.Default) {
                    Thread.yield()
                    store.close()
                }
                listOf(readerJob, closerJob).joinAll()
                assertNotNull(store.currentHealth())
            }
            assertEquals("Zero use-after-close violations allowed", 0, useAfterCloseViolations.get())
            assertEquals("Zero concurrent backendLock overlap violations allowed", 0, concurrentOverlapViolations.get())
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `production hysteresis pruning avoids per-write count and trims only beyond hysteresis band`() = runBlocking {
        assertEquals(256, SingleWriterLogStore.defaultPruneCheckInterval(50_000))
        assertEquals(1_000, SingleWriterLogStore.defaultPruneHysteresisRows(50_000))
        assertEquals(256, SingleWriterLogStore.defaultPruneCheckInterval(1_024))
        assertEquals(1_000, SingleWriterLogStore.defaultPruneHysteresisRows(1_024))
        assertEquals(1, SingleWriterLogStore.defaultPruneCheckInterval(1_023))
        assertEquals(0, SingleWriterLogStore.defaultPruneHysteresisRows(1_023))
        assertEquals(1, SingleWriterLogStore.defaultPruneCheckInterval(30))
        assertEquals(0, SingleWriterLogStore.defaultPruneHysteresisRows(30))
        assertEquals(100, SingleWriterLogStore.DEFAULT_MAX_CLOSED_SNAPSHOTS)

        // 1. 生产阈值（>= 1024）默认启用 256 行检查步长 + 1000 行迟滞带
        val legacyRows = mutableListOf<LogEvent>()
        val structuredRows = mutableListOf<StructuredLogEvent>()
        var countAllCalls = 0
        var pruneLegacyCalls = 0
        var countStructuredCalls = 0
        var pruneStructuredCalls = 0
        var nextLegacyId = 1L

        val prodBackend = object : StructuredSqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
            override fun insertBatch(events: List<LogEvent>) {
                for (e in events) legacyRows += e.copy(id = nextLegacyId++)
            }
            override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
            override fun pruneOldestBeyond(maxRows: Int): Int {
                pruneLegacyCalls++
                if (legacyRows.size <= maxRows) return 0
                val drop = legacyRows.size - maxRows
                repeat(drop) { legacyRows.removeAt(0) }
                return drop
            }
            override fun countAll(): Int {
                countAllCalls++
                return legacyRows.size
            }
            override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
                structuredRows += events
            }
            override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = emptyList()
            override fun pruneStructuredBeyond(maxRows: Int): Int {
                pruneStructuredCalls++
                if (structuredRows.size <= maxRows) return 0
                val drop = structuredRows.size - maxRows
                repeat(drop) { structuredRows.removeAt(0) }
                return drop
            }
            override fun countStructured(): Int {
                countStructuredCalls++
                return structuredRows.size
            }
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = Unit
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null
            override fun close() = Unit
        }

        SingleWriterLogStore(
            backend = prodBackend,
            baseDispatcher = Dispatchers.Default,
            maxPersistedRows = 1_024,
        ).use { store ->
            // 前 255 条写入绝不触发 COUNT(*) 或 prune
            repeat(255) { idx ->
                store.append(
                    LogEvent(
                        timestampEpochMs = 1_000L + idx,
                        sessionId = "s-hyst",
                        taskId = "t1",
                        module = "runner",
                        level = LogLevel.INFO,
                        message = "legacy-$idx",
                    ),
                )
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = store.appSessionId,
                        executionId = "s-hyst",
                        eventId = "s-evt-$idx",
                        source = "runner",
                        wallTime = "2026-12-26T00:00:00Z",
                        wallTimeEpochMs = 1_000L + idx,
                        stage = "task",
                        event = "tick",
                    ),
                )
            }
            assertEquals("Must not countAll before 256 writes", 0, countAllCalls)
            assertEquals("Must not prune legacy before threshold", 0, pruneLegacyCalls)
            assertEquals("Must not countStructured before 256 writes", 0, countStructuredCalls)
            assertEquals("Must not prune structured before threshold", 0, pruneStructuredCalls)

            // 第 256 条写入仅触发 1 次 COUNT(*)，未越过 1024 + 1000 上限不触发 prune
            store.append(
                LogEvent(
                    timestampEpochMs = 2_000L,
                    sessionId = "s-hyst",
                    taskId = "t1",
                    module = "runner",
                    level = LogLevel.INFO,
                    message = "legacy-255",
                ),
            )
            store.appendStructured(
                StructuredLogEvent(
                    appSessionId = store.appSessionId,
                    executionId = "s-hyst",
                    eventId = "s-evt-255",
                    source = "runner",
                    wallTime = "2026-12-26T00:00:01Z",
                    wallTimeEpochMs = 2_000L,
                    stage = "task",
                    event = "tick",
                ),
            )
            assertEquals(1, countAllCalls)
            assertEquals(0, pruneLegacyCalls)
            assertEquals(1, countStructuredCalls)
            assertEquals(0, pruneStructuredCalls)

            // 恰好写到 maxPersistedRows + pruneHysteresisRows (1024 + 1000 = 2024)：仍不裁剪
            val reachThresholdBatch = (1..1_768).map { idx ->
                LogEvent(
                    timestampEpochMs = 3_000L + idx,
                    sessionId = "s-hyst",
                    taskId = "t1",
                    module = "runner",
                    level = LogLevel.INFO,
                    message = "batch-edge-$idx",
                )
            }
            store.appendBatch(reachThresholdBatch)
            assertEquals(2, countAllCalls)
            assertEquals(0, pruneLegacyCalls)
            assertEquals(2_024, legacyRows.size)

            // 再写 256 行越过迟滞带上沿 -> 触发 1 次裁剪直接裁回 1024
            val exceedBatch = (1..256).map { idx ->
                LogEvent(
                    timestampEpochMs = 10_000L + idx,
                    sessionId = "s-hyst",
                    taskId = "t1",
                    module = "runner",
                    level = LogLevel.INFO,
                    message = "batch-over-$idx",
                )
            }
            store.appendBatch(exceedBatch)
            assertEquals(3, countAllCalls)
            assertEquals(1, pruneLegacyCalls)
            assertEquals(1_024, legacyRows.size)
        }

        // 2. 结构化事件显式迟滞参数（max=20, interval=5, hysteresis=4 -> 触发线 24）
        structuredRows.clear()
        countStructuredCalls = 0
        pruneStructuredCalls = 0
        SingleWriterLogStore(
            backend = prodBackend,
            baseDispatcher = Dispatchers.Default,
            maxPersistedRows = 20,
            pruneCheckInterval = 5,
            pruneHysteresisRows = 4,
        ).use { store ->
            repeat(24) { idx ->
                store.appendStructured(
                    StructuredLogEvent(
                        appSessionId = store.appSessionId,
                        executionId = "s-struct-hyst",
                        eventId = "sh-$idx",
                        source = "runner",
                        wallTime = "2026-12-26T00:00:00Z",
                        wallTimeEpochMs = 1_000L + idx,
                        stage = "task",
                        event = "tick",
                    ),
                )
            }
            assertEquals(4, countStructuredCalls)
            assertEquals(0, pruneStructuredCalls)
            assertEquals(24, structuredRows.size)

            // 第 25 条命中检查步长且 25 > 24 -> 裁剪回 20
            store.appendStructured(
                StructuredLogEvent(
                    appSessionId = store.appSessionId,
                    executionId = "s-struct-hyst",
                    eventId = "sh-24",
                    source = "runner",
                    wallTime = "2026-12-26T00:00:00Z",
                    wallTimeEpochMs = 2_000L,
                    stage = "task",
                    event = "tick",
                ),
            )
            assertEquals(5, countStructuredCalls)
            assertEquals(1, pruneStructuredCalls)
            assertEquals(20, structuredRows.size)
        }
    }

    @Test
    fun `closed snapshots prune to 100 on saveSnapshot and recovery without deleting PREPARING RUNNING or STOPPING`() = runBlocking {
        val unclosedPhases = setOf(
            SessionLifecyclePhase.PREPARING,
            SessionLifecyclePhase.RUNNING,
            SessionLifecyclePhase.STOPPING,
        )
        val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()
        var pruneClosedCalls = 0
        var lastMaxClosedArg = -1

        val backend = object : StructuredSqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
            override fun insertBatch(events: List<LogEvent>) = Unit
            override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = 0
            override fun insertStructuredBatch(events: List<StructuredLogEvent>) = Unit
            override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = emptyList()
            override fun pruneStructuredBeyond(maxRows: Int): Int = 0
            override fun countStructured(): Int = 0
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
                val key = snapshot.executionId?.takeIf { it.isNotBlank() } ?: "app:${snapshot.appSessionId}"
                val prev = snapshots[key]
                if (prev == null || snapshot.snapshotRevision >= prev.snapshotRevision) {
                    snapshots[key] = snapshot
                }
            }
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> =
                snapshots.values
                    .filter { it.sessionPhase in unclosedPhases && it.appSessionId != excludeAppSessionId }
                    .sortedByDescending { it.updatedAtEpochMs }
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
                snapshots.values.maxByOrNull { it.updatedAtEpochMs }
            override fun pruneClosedSnapshotsBeyond(maxClosedRows: Int): Int {
                pruneClosedCalls++
                lastMaxClosedArg = maxClosedRows
                val closedEntries = snapshots.entries.filter { it.value.sessionPhase !in unclosedPhases }
                if (closedEntries.size <= maxClosedRows) return 0
                val keepKeys = closedEntries
                    .sortedWith(
                        compareByDescending<Map.Entry<String, AuthoritativeRunSnapshot>> { it.value.updatedAtEpochMs }
                            .thenByDescending { it.value.snapshotRevision }
                            .thenByDescending { it.key },
                    )
                    .take(maxClosedRows)
                    .map { it.key }
                    .toSet()
                val toRemove = closedEntries.map { it.key }.filter { it !in keepKeys }
                for (k in toRemove) snapshots.remove(k)
                return toRemove.size
            }
            override fun close() = Unit
        }

        SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.Default,
            appSessionId = "app-current",
        ).use { store ->
            // 1. 写入 3 条时间极旧的活跃态快照：活跃写入不得触发关闭裁剪，且后续裁剪绝不得误删它们
            val activeSpecs = listOf(
                "active-preparing" to SessionLifecyclePhase.PREPARING,
                "active-running" to SessionLifecyclePhase.RUNNING,
                "active-stopping" to SessionLifecyclePhase.STOPPING,
            )
            activeSpecs.forEachIndexed { idx, (execId, phase) ->
                store.saveSnapshot(
                    AuthoritativeRunSnapshot(
                        appSessionId = "app-current",
                        executionId = execId,
                        sessionPhase = phase,
                        sessionOutcome = SessionOutcome.PENDING,
                        queueSummary = QueueProgressSummary(planned = 1),
                        updatedAtEpochMs = 1L + idx,
                        snapshotRevision = 1L,
                    ),
                )
            }
            assertEquals("Active snapshot writes must not trigger closed snapshot pruning", 0, pruneClosedCalls)

            // 2. 写入 105 条已闭合快照 -> 自动裁剪至 100 条，且保留最新 100 条与全部 3 条活跃快照
            for (idx in 1..105) {
                store.saveSnapshot(
                    AuthoritativeRunSnapshot(
                        appSessionId = "app-current",
                        executionId = "closed-$idx",
                        sessionPhase = SessionLifecyclePhase.ENDED,
                        sessionOutcome = SessionOutcome.COMPLETED,
                        queueSummary = QueueProgressSummary(planned = 1, succeeded = 1),
                        updatedAtEpochMs = 10_000L + idx,
                        snapshotRevision = 2L,
                    ),
                )
            }
            assertEquals(105, pruneClosedCalls)
            assertEquals(100, lastMaxClosedArg)
            for ((execId, _) in activeSpecs) {
                assertTrue("Active snapshot $execId must never be pruned", snapshots.containsKey(execId))
            }
            val closedRemaining = snapshots.values.filter { it.sessionPhase !in unclosedPhases }
            assertEquals(100, closedRemaining.size)
            assertFalse("Oldest closed snapshot must be pruned", snapshots.containsKey("closed-1"))
            assertFalse("5th oldest closed snapshot must be pruned", snapshots.containsKey("closed-5"))
            assertTrue("6th closed snapshot must remain", snapshots.containsKey("closed-6"))
            assertTrue("Newest closed snapshot must remain", snapshots.containsKey("closed-105"))

            // 3. 冷启恢复将上一进程遗留未闭合会话标为 INTERRUPTED(ENDED) 后也必须触发关闭裁剪并守住 100 上限
            snapshots["stale-prev-run"] = AuthoritativeRunSnapshot(
                appSessionId = "app-previous",
                executionId = "stale-prev-run",
                sessionPhase = SessionLifecyclePhase.RUNNING,
                sessionOutcome = SessionOutcome.PENDING,
                queueSummary = QueueProgressSummary(planned = 1),
                updatedAtEpochMs = 5_000L,
                snapshotRevision = 3L,
            )
            val beforeRecoveryPruneCalls = pruneClosedCalls
            val recovered = store.markUnclosedSessionsInterrupted(
                currentAppSessionId = "app-current",
                nowEpochMs = 999_999L,
            )
            assertEquals(1, recovered.size)
            assertEquals(beforeRecoveryPruneCalls + 1, pruneClosedCalls)
            assertEquals(100, lastMaxClosedArg)
            assertTrue("Recovered interrupted snapshot must be kept", snapshots.containsKey("stale-prev-run"))
            assertFalse("6th closed snapshot should be evicted to keep 100 closed", snapshots.containsKey("closed-6"))
            assertEquals(100, snapshots.values.count { it.sessionPhase !in unclosedPhases })
            for ((execId, _) in activeSpecs) {
                assertTrue("Active snapshot $execId must survive recovery prune", snapshots.containsKey(execId))
            }
        }
    }

    @Test
    fun `checkpointWalOnIdle skips unopened store, swallows normal errors without markDegraded, and rethrows fatal errors`() = runBlocking {
        var initCalls = 0
        var checkpointCalls = 0
        var structuredInserts = 0
        var checkpointAction: () -> Boolean = { true }

        val backend = object : StructuredSqliteLogBackend {
            override fun initializeSchema() {
                initCalls++
            }
            override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
            override fun insertBatch(events: List<LogEvent>) = Unit
            override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = 0
            override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
                structuredInserts += events.size
            }
            override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = emptyList()
            override fun pruneStructuredBeyond(maxRows: Int): Int = 0
            override fun countStructured(): Int = structuredInserts
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = Unit
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null
            override fun checkpointWalTruncate(): Boolean {
                checkpointCalls++
                return checkpointAction()
            }
            override fun close() = Unit
        }

        SingleWriterLogStore(backend = backend, baseDispatcher = Dispatchers.Default).use { store ->
            // 未建库前调用绝不反向初始化或执行 checkpoint
            assertFalse(store.checkpointWalOnIdle())
            assertEquals(0, initCalls)
            assertEquals(0, checkpointCalls)
            assertFalse(store.currentHealth().degraded)

            // 初始化后正常返回 true
            store.ensureInitialized()
            assertEquals(1, initCalls)
            assertTrue(store.checkpointWalOnIdle())
            assertEquals(1, checkpointCalls)
            assertFalse(store.currentHealth().degraded)

            // 普通运行时异常吞掉返回 false，严禁调用 markDegraded，且后续写入仍正常落库
            checkpointAction = { throw IllegalStateException("SQLITE_BUSY: database is locked") }
            assertFalse(store.checkpointWalOnIdle())
            assertEquals(2, checkpointCalls)
            assertFalse("checkpointWalOnIdle error must never degrade store", store.currentHealth().degraded)

            val writeRes = store.appendStructured(
                StructuredLogEvent(
                    appSessionId = store.appSessionId,
                    executionId = "exec-after-busy",
                    eventId = "evt-still-healthy",
                    source = "runner",
                    wallTime = "2026-12-26T00:00:00Z",
                    wallTimeEpochMs = 1_000L,
                    stage = "session",
                    event = "healthy_check",
                ),
            )
            assertTrue(writeRes.accepted)
            assertFalse(writeRes.degradedToMemory)
            assertEquals(1, structuredInserts)

            // CancellationException 与 Error 必须重抛且不标降级
            checkpointAction = { throw CancellationException("cancelled during checkpoint") }
            try {
                store.checkpointWalOnIdle()
                fail("Expected CancellationException to be rethrown")
            } catch (_: CancellationException) {
                // expected
            }
            assertFalse(store.currentHealth().degraded)

            checkpointAction = { throw AssertionError("fatal checkpoint error") }
            try {
                store.checkpointWalOnIdle()
                fail("Expected AssertionError to be rethrown")
            } catch (_: AssertionError) {
                // expected
            }
            assertFalse(store.currentHealth().degraded)

            // 关闭后不再触发底层 checkpoint
            val callsBeforeClose = checkpointCalls
            checkpointAction = { true }
            store.close()
            assertFalse(store.checkpointWalOnIdle())
            assertEquals(callsBeforeClose, checkpointCalls)
        }

        // 已降级存储直接返回 false，不再碰后端
        var degradedCheckpointCalls = 0
        val failingWriteBackend = object : StructuredSqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun schemaVersion(): Int = LogSqlSchema.SCHEMA_VERSION_V2
            override fun insertBatch(events: List<LogEvent>) = Unit
            override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = 0
            override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
                throw IllegalStateException("SQLITE_FULL")
            }
            override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> = emptyList()
            override fun pruneStructuredBeyond(maxRows: Int): Int = 0
            override fun countStructured(): Int = 0
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = Unit
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null
            override fun checkpointWalTruncate(): Boolean {
                degradedCheckpointCalls++
                return true
            }
            override fun close() = Unit
        }
        SingleWriterLogStore(backend = failingWriteBackend, baseDispatcher = Dispatchers.Default).use { degradedStore ->
            degradedStore.ensureInitialized()
            degradedStore.appendStructured(
                StructuredLogEvent(
                    appSessionId = degradedStore.appSessionId,
                    executionId = "exec-fail",
                    eventId = "evt-fail",
                    source = "runner",
                    wallTime = "2026-12-26T00:00:00Z",
                    wallTimeEpochMs = 1_000L,
                    stage = "session",
                    event = "write_fail",
                ),
            )
            assertTrue(degradedStore.currentHealth().degraded)
            assertFalse(degradedStore.checkpointWalOnIdle())
            assertEquals(0, degradedCheckpointCalls)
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
