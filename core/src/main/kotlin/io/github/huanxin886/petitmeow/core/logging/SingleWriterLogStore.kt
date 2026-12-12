package io.github.huanxin886.petitmeow.core.logging

import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.charset.StandardCharsets
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json

/**
 * Single-writer structured log engine owned exclusively by `:app` (`MaaFwApp` main process).
 * Serializes all SQLite mutations onto a parallelism-1 dispatcher while serving live UI tail reads from RAM.
 */
@OptIn(ExperimentalCoroutinesApi::class)
class SingleWriterLogStore(
    private val backend: SqliteLogBackend,
    baseDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val inMemoryRingCapacity: Int = 512,
    private val maxPersistedRows: Int = 50_000,
) : AutoCloseable {

    private val writerLane: CoroutineDispatcher = baseDispatcher.limitedParallelism(1)
    private val ringLock = Any()
    private val recentRing = ArrayDeque<LogEvent>(inMemoryRingCapacity)
    private val jsonLineCodec = Json {
        encodeDefaults = true
        explicitNulls = false
    }

    private val _liveEvents = MutableSharedFlow<LogEvent>(
        extraBufferCapacity = 256,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val liveEvents: SharedFlow<LogEvent> = _liveEvents.asSharedFlow()

    @Volatile
    private var schemaReady = false

    suspend fun ensureInitialized() {
        if (schemaReady) return
        withContext(writerLane) {
            if (!schemaReady) {
                backend.initializeSchema()
                schemaReady = true
            }
        }
    }

    suspend fun append(event: LogEvent) {
        appendBatch(listOf(event))
    }

    suspend fun appendBatch(events: List<LogEvent>) {
        if (events.isEmpty()) return
        ensureInitialized()
        synchronized(ringLock) {
            for (event in events) {
                if (recentRing.size >= inMemoryRingCapacity) {
                    recentRing.removeFirst()
                }
                recentRing.addLast(event)
            }
        }
        for (event in events) {
            _liveEvents.tryEmit(event)
        }
        withContext(writerLane) {
            backend.insertBatch(events)
            if (backend.countAll() > maxPersistedRows) {
                backend.pruneOldestBeyond(maxPersistedRows)
            }
        }
    }

    suspend fun recordDispatchedStamp(
        stamp: PiRunConfigStamp,
        timestampEpochMs: Long = System.currentTimeMillis(),
    ): LogEvent {
        val event = LogEvent(
            timestampEpochMs = timestampEpochMs,
            sessionId = stamp.sessionId,
            taskId = stamp.taskName,
            module = MODULE_CONFIG_DISPATCH,
            level = LogLevel.INFO,
            message = "Dispatched PI V2 override entry=${stamp.entryNode} hash=${stamp.configHash}",
            configHash = stamp.configHash,
            extraJson = stamp.canonicalOverrideJson,
        )
        append(event)
        return event
    }

    suspend fun recordVerifiedConfigAck(
        stamp: PiRunConfigStamp,
        ack: PiConfigAck,
        timestampEpochMs: Long = System.currentTimeMillis(),
    ): LogEvent {
        PiPipelineDeepMerger.verifyAckOrThrow(stamp, ack)
        val ackEvent = LogEvent(
            timestampEpochMs = timestampEpochMs,
            sessionId = stamp.sessionId,
            taskId = stamp.taskName,
            module = MODULE_CONFIG_ACK,
            level = LogLevel.INFO,
            message = "Verified PI V2 ConfigAck hash=${ack.appliedConfigHash} summary=${ack.appliedSummary}",
            configHash = ack.appliedConfigHash,
        )
        append(ackEvent)
        return ackEvent
    }

    fun recentInMemorySnapshot(): List<LogEvent> = synchronized(ringLock) {
        recentRing.toList()
    }

    suspend fun query(filter: LogQueryFilter): List<LogEvent> = withContext(writerLane) {
        if (!schemaReady) {
            backend.initializeSchema()
            schemaReady = true
        }
        backend.query(filter)
    }

    suspend fun totalPersistedCount(): Int = withContext(writerLane) {
        if (!schemaReady) {
            backend.initializeSchema()
            schemaReady = true
        }
        backend.countAll()
    }

    suspend fun exportDiagnosticZip(
        sessionId: String,
        stamps: List<PiRunConfigStamp>,
        outputZipFile: File,
    ): File = withContext(writerLane) {
        if (!schemaReady) {
            backend.initializeSchema()
            schemaReady = true
        }
        val events = backend.query(
            LogQueryFilter(
                sessionId = sessionId,
                limit = 5_000,
            ),
        )
        outputZipFile.parentFile?.mkdirs()
        ZipOutputStream(BufferedOutputStream(FileOutputStream(outputZipFile))).use { zos ->
            zos.putNextEntry(ZipEntry("active_pi_overrides.json"))
            val stampsJson = jsonLineCodec.encodeToString(
                kotlinx.serialization.builtins.ListSerializer(PiRunConfigStamp.serializer()),
                stamps,
            )
            zos.write(LogRedactor.redactText(stampsJson).toByteArray(StandardCharsets.UTF_8))
            zos.closeEntry()

            zos.putNextEntry(ZipEntry("events.jsonl"))
            for (rawEvent in events) {
                val clean = LogRedactor.redactEvent(rawEvent)
                val line = jsonLineCodec.encodeToString(LogEvent.serializer(), clean) + "\n"
                zos.write(line.toByteArray(StandardCharsets.UTF_8))
            }
            zos.closeEntry()
        }
        outputZipFile
    }

    override fun close() {
        backend.close()
    }

    companion object {
        const val MODULE_CONFIG_DISPATCH: String = "pi.config.dispatch"
        const val MODULE_CONFIG_ACK: String = "pi.config.ack"
    }
}
