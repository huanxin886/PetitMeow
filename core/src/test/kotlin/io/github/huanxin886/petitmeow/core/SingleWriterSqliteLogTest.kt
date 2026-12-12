package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.FrameStageTimings
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.nio.file.Files
import java.util.concurrent.atomic.AtomicInteger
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
}
