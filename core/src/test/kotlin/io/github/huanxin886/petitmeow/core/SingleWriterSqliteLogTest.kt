package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.FrameStageTimings
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.QueueProgressSummary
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
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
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
}
