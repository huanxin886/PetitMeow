package com.aliothmoon.maafw.privileged

import android.content.Context
import android.os.Build
import android.os.Process
import android.os.SystemClock
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.remote.internal.PathDiagnosis
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.time.Instant
import java.time.OffsetDateTime
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.UUID
import java.util.concurrent.atomic.AtomicLong

/** AUTH-01 / PI-01 稳定错误码总表（与 core/logging 及 @logs 契约对齐） */
object AuthAndPiErrorCodes {
    const val AUTH_BINDER_PENDING = "AUTH_BINDER_PENDING"
    const val AUTH_DENIED = "AUTH_DENIED"
    const val AUTH_CALLBACK_TIMEOUT = "AUTH_CALLBACK_TIMEOUT"
    const val AUTH_REQUEST_ERROR = "AUTH_REQUEST_ERROR"
    const val AUTH_BACKEND_UNAVAILABLE = "AUTH_BACKEND_UNAVAILABLE"

    const val SERVICE_BIND_DENIED = "SERVICE_BIND_DENIED"
    const val SERVICE_BIND_TIMEOUT = "SERVICE_BIND_TIMEOUT"
    const val SERVICE_BIND_ERROR = "SERVICE_BIND_ERROR"
    const val SERVICE_BINDER_DIED = "SERVICE_BINDER_DIED"

    const val PI_ROOT_UNAVAILABLE = PathDiagnosis.ERROR_PI_ROOT_UNAVAILABLE
    const val PI_ENTRY_UNREADABLE = PathDiagnosis.ERROR_PI_ENTRY_UNREADABLE
    const val LOG_DIR_UNWRITABLE = PathDiagnosis.ERROR_LOG_DIR_UNWRITABLE
}

enum class AuthAttemptOutcome {
    GRANTED,
    ALREADY_GRANTED,
    RECOVERED_ON_TIMEOUT,
    RECOVERED_ON_FOREGROUND,
    BINDER_PENDING,
    DENIED,
    CALLBACK_TIMEOUT,
    REQUEST_ERROR,
    BACKEND_UNAVAILABLE,
    CANCELLED,
}

data class AuthAttemptResult(
    val attemptId: String,
    val backend: RemoteBackend,
    val granted: Boolean,
    val outcome: AuthAttemptOutcome,
    val errorCode: String? = null,
    val recovered: Boolean = false,
    val deduplicatedCount: Int = 0,
    val durationMs: Long = 0L,
    val eventId: String? = null,
    val nextAction: String? = null,
)

/**
 * 对齐文档 H.2.2 与 L-01 StructuredLogEvent 的主应用启动/授权/PI 诊断事件。
 * 所有缺失字段严格使用 null 或 "unknown"，不填 0；不依赖特权进程启动成功。
 */
@Serializable
data class BootDiagnosticEvent(
    val schemaVersion: Int = 2,
    val appSessionId: String,
    val attemptId: String? = null,
    val executionId: String? = null,
    val eventId: String,
    val source: String,
    val sourceSeq: Long,
    val wallTime: String,
    val wallTimeEpochMs: Long,
    val elapsedMs: Long,
    val durationMs: Long? = null,
    val stage: String,
    val event: String,
    val outcome: String? = null,
    val errorCode: String? = null,
    val causeEventId: String? = null,
    val evidence: Map<String, String> = emptyMap(),
    val nextAction: String? = null,
    val critical: Boolean = false,
)

/**
 * 主应用侧授权、服务绑定与 PI 诊断日志底座（AUTH-01 / PI-01）。
 *
 * 设计原因：
 * 1. OnePlus PLZ110 审计包在未拉起特权进程时几乎没有任何授权链路记录，因此日志必须在主应用进程内本地生成，
 *    绝不依赖特权进程启动成功或点击「开始任务」（executionId 可为空）。
 * 2. 黑鲨 KSR-A0 与存储受限场景中外部目录可能不可写，因此采用三级降级：
 *    外部 DEBUG_DIR -> 主应用内部 filesDir/debug -> 有界内存环（关键错误/终态事件优先保底），
 *    任何写盘异常都绝不抛出或阻塞授权、绑定与停止控制路径。
 */
object ServiceBootLogger {

    enum class StorageTier {
        EXTERNAL_PRIMARY,
        INTERNAL_FALLBACK,
        MEMORY_ONLY,
    }

    data class BootDiagnosticStatus(
        val appSessionId: String,
        val storageTier: StorageTier,
        val storageDegraded: Boolean,
        val degradedReason: String?,
        val droppedCount: Int,
        val bufferedEventCount: Int,
        val activeLogDirCategory: String,
    )

    private const val LEGACY_TEXT_FILE_NAME = "service_bind_debug.log"
    private const val STRUCTURED_EVENTS_FILE_NAME = "auth_boot_events.jsonl"
    private const val MAX_BYTES = 512 * 1024L
    private const val STREAM_BUFFER_BYTES = 8 * 1024
    private const val WRITE_QUEUE_CAPACITY = 512
    private const val DEFAULT_FLUSH_TIMEOUT_MS = 2_000L
    private const val DEFAULT_MAX_MEMORY_EVENTS = 256

    private val timeFmt = DateTimeFormatter.ofPattern("MM-dd HH:mm:ss.SSS")
    private val json = Json {
        encodeDefaults = true
        ignoreUnknownKeys = true
    }

    private data class StorageConfigSnapshot(
        val generation: Long,
        val externalDebugDir: File?,
        val internalFallbackDir: File?,
    )

    private sealed interface WriteCommand {
        data class Append(val config: StorageConfigSnapshot, val fileName: String, val content: String) : WriteCommand
        data class Flush(val ack: CompletableDeferred<Unit>) : WriteCommand
        data class CloseStreams(val maxGenerationToClose: Long, val ack: CompletableDeferred<Unit>) : WriteCommand
    }

    private class ManagedStream(
        val generation: Long,
        val dirPath: String,
        val file: File,
        val out: BufferedOutputStream,
        var writtenBytes: Long,
    )

    private val lock = Any()
    private val ioLock = Any()
    private val attemptSeq = AtomicLong(0L)
    private val writeGeneration = AtomicLong(0L)
    private val sourceSeqMap = HashMap<String, Long>()
    private val memoryBuffer = ArrayDeque<BootDiagnosticEvent>()
    private val openStreams = HashMap<String, ManagedStream>()

    @OptIn(ExperimentalCoroutinesApi::class)
    private val writeScope = CoroutineScope(SupervisorJob() + Dispatchers.IO.limitedParallelism(1))
    private val writeChannel = Channel<WriteCommand>(capacity = WRITE_QUEUE_CAPACITY)

    init {
        writeScope.launch {
            for (cmd in writeChannel) {
                var needsFlush = handleCommand(cmd)
                while (true) {
                    val next = writeChannel.tryReceive().getOrNull() ?: break
                    val nextDirty = handleCommand(next)
                    needsFlush = when (next) {
                        is WriteCommand.Append -> needsFlush || nextDirty
                        is WriteCommand.Flush, is WriteCommand.CloseStreams -> false
                    }
                }
                if (needsFlush) {
                    synchronized(ioLock) { flushOpenStreamsLocked() }
                }
            }
        }
    }

    @Volatile
    private var sessionId: String = newSessionId()

    /** `(generation, externalDebugDir, internalFallbackDir)` 原子发布快照，杜绝切目录竞态下新代日志误写旧目录 */
    @Volatile
    private var storageConfig: StorageConfigSnapshot = StorageConfigSnapshot(
        generation = 0L,
        externalDebugDir = null,
        internalFallbackDir = null,
    )

    @Volatile
    private var clockMsProvider: () -> Long = ::defaultMonotonicMs

    @Volatile
    private var maxMemoryEvents: Int = DEFAULT_MAX_MEMORY_EVENTS

    @Volatile
    private var storageTier: StorageTier = StorageTier.MEMORY_ONLY

    @Volatile
    private var storageDegraded: Boolean = false

    @Volatile
    private var degradedReason: String? = null

    @Volatile
    private var droppedCount: Int = 0

    private val _lastAuthAttempt = MutableStateFlow<AuthAttemptResult?>(null)
    val lastAuthAttempt: StateFlow<AuthAttemptResult?> = _lastAuthAttempt.asStateFlow()

    val appSessionId: String get() = sessionId

    fun init() {
        val extDir = runCatching { AppPaths.DEBUG_DIR }.getOrNull()
        init(externalDebugDir = extDir, internalFallbackDir = storageConfig.internalFallbackDir)
    }

    fun init(context: Context) {
        val extDir = runCatching { AppPaths.DEBUG_DIR }.getOrNull()
        val internalDir = runCatching { File(context.applicationContext.filesDir, "debug") }.getOrNull()
        init(externalDebugDir = extDir, internalFallbackDir = internalDir)
    }

    fun init(externalDebugDir: File?, internalFallbackDir: File? = null) {
        val previousGen = synchronized(lock) {
            val prev = storageConfig.generation
            val nextGen = writeGeneration.incrementAndGet()
            storageConfig = StorageConfigSnapshot(
                generation = nextGen,
                externalDebugDir = externalDebugDir,
                internalFallbackDir = internalFallbackDir,
            )
            refreshStorageTierLocked()
            prev
        }
        closeStreamsBlocking(maxGenerationToClose = previousGen)
        val pid = safePid()
        val device = safeDeviceSummary()
        event("SESSION", "app start session=$sessionId pid=$pid $device")
        record(
            source = "session",
            stage = "session",
            event = "app_session_started",
            outcome = "STARTED",
            evidence = mapOf(
                "pid" to pid.toString(),
                "storageTier" to storageTier.name,
                "storageDegraded" to storageDegraded.toString(),
            ),
            critical = true,
        )
    }

    fun nextAttemptId(prefix: String = "a"): String = "$prefix-${attemptSeq.incrementAndGet()}"

    fun publishAuthAttempt(result: AuthAttemptResult) {
        _lastAuthAttempt.value = result
    }

    /** 兼容既有文本日志调用点，经异步单写者落盘（队列满时自动同步兜底），绝不抛异常 */
    fun event(stage: String, msg: String = "") {
        val sanitizedMsg = redactValue(msg)
        val line: String
        val configSnapshot: StorageConfigSnapshot
        synchronized(lock) {
            val time = Instant.now().atZone(ZoneId.systemDefault()).format(timeFmt)
            line = if (sanitizedMsg.isEmpty()) "$time  $stage\n" else "$time  $stage  $sanitizedMsg\n"
            configSnapshot = storageConfig
        }
        enqueueWrite(configSnapshot, LEGACY_TEXT_FILE_NAME, line)
    }

    /** 记录一条对齐 H.2.2 / L-01 的结构化诊断事件，内存环即时更新，落盘走异步单写者缓冲流 */
    fun record(
        source: String,
        stage: String,
        event: String,
        attemptId: String? = null,
        executionId: String? = null,
        outcome: String? = null,
        errorCode: String? = null,
        causeEventId: String? = null,
        durationMs: Long? = null,
        evidence: Map<String, String> = emptyMap(),
        nextAction: String? = null,
        critical: Boolean = false,
    ): BootDiagnosticEvent {
        val sanitizedEvidence = sanitizeEvidence(evidence)
        val nowEpochMs = System.currentTimeMillis()
        val wallTime = OffsetDateTime.now().toString()
        val elapsedMs = safeElapsedMs()

        val entry: BootDiagnosticEvent
        val jsonLine: String?
        val configSnapshot: StorageConfigSnapshot
        synchronized(lock) {
            val nextSeq = (sourceSeqMap[source] ?: 0L) + 1L
            sourceSeqMap[source] = nextSeq
            entry = BootDiagnosticEvent(
                schemaVersion = 2,
                appSessionId = sessionId,
                attemptId = attemptId,
                executionId = executionId,
                eventId = "$sessionId-$source-$nextSeq",
                source = source,
                sourceSeq = nextSeq,
                wallTime = wallTime,
                wallTimeEpochMs = nowEpochMs,
                elapsedMs = elapsedMs,
                durationMs = durationMs,
                stage = stage,
                event = event,
                outcome = outcome,
                errorCode = errorCode,
                causeEventId = causeEventId,
                evidence = sanitizedEvidence,
                nextAction = nextAction,
                critical = critical,
            )
            pushToMemoryBufferLocked(entry)
            jsonLine = runCatching { json.encodeToString(entry) + "\n" }.getOrNull()
            configSnapshot = storageConfig
        }
        if (jsonLine != null) {
            enqueueWrite(configSnapshot, STRUCTURED_EVENTS_FILE_NAME, jsonLine)
        }
        return entry
    }

    /**
     * 阻塞等待异步单写者将已入队日志刷入磁盘（供诊断导出、进程退出与单测使用）。
     * 在 [timeoutMs] 预算内等待 `Flush` 屏障真正入队并完成，队列满或超时绝不假返回 true。
     */
    fun flushBlocking(timeoutMs: Long = DEFAULT_FLUSH_TIMEOUT_MS): Boolean {
        val ack = CompletableDeferred<Unit>()
        val budgetMs = timeoutMs.coerceAtLeast(1L)
        val completed = runCatching {
            runBlocking {
                withTimeoutOrNull(budgetMs) {
                    writeChannel.send(WriteCommand.Flush(ack))
                    ack.await()
                } != null
            }
        }.getOrDefault(false)
        if (!completed) {
            synchronized(ioLock) { flushOpenStreamsLocked() }
        }
        return completed
    }

    /** 记录主应用侧与远端特权侧 PI 初始化路径诊断对照（PI-01） */
    internal fun recordPiSetupComparison(
        comparison: PathDiagnosis.SetupDiagnosisComparison,
        executionId: String? = null,
        attemptId: String? = null,
    ): BootDiagnosticEvent {
        val nextAction = comparison.remoteSide.nextAction ?: comparison.appSide.nextAction
        return record(
            source = "pi_setup",
            stage = "pi_setup",
            event = "pi_setup_checked",
            attemptId = attemptId,
            executionId = executionId,
            outcome = comparison.effectiveOutcome,
            errorCode = comparison.effectiveErrorCode,
            evidence = comparison.summaryEvidence(),
            nextAction = nextAction,
            critical = comparison.effectiveOutcome != "SUCCEEDED",
        )
    }

    /** 只读快照，供 @logs LogExportService 在无任务（executionId=null）时导出 */
    fun snapshotEvents(): List<BootDiagnosticEvent> = synchronized(lock) {
        memoryBuffer.toList()
    }

    fun diagnosticStatus(): BootDiagnosticStatus = synchronized(lock) {
        val cfg = storageConfig
        val activeDir = when (storageTier) {
            StorageTier.EXTERNAL_PRIMARY -> cfg.externalDebugDir
            StorageTier.INTERNAL_FALLBACK -> cfg.internalFallbackDir
            StorageTier.MEMORY_ONLY -> null
        }
        BootDiagnosticStatus(
            appSessionId = sessionId,
            storageTier = storageTier,
            storageDegraded = storageDegraded,
            degradedReason = degradedReason,
            droppedCount = droppedCount,
            bufferedEventCount = memoryBuffer.size,
            activeLogDirCategory = PathDiagnosis.pathCategoryOf(activeDir?.absolutePath),
        )
    }

    /** 返回当前实际存在且可读的诊断文件列表（先刷出异步写缓冲，外部优先，降级时含主应用内部目录文件） */
    fun diagnosticFiles(): List<File> {
        flushBlocking()
        return synchronized(lock) {
            val cfg = storageConfig
            val dirs = listOfNotNull(cfg.externalDebugDir, cfg.internalFallbackDir)
                .distinctBy { it.absolutePath }
            dirs.flatMap { dir ->
                if (!dir.isDirectory) {
                    emptyList()
                } else {
                    listOf(
                        File(dir, STRUCTURED_EVENTS_FILE_NAME),
                        File(dir, LEGACY_TEXT_FILE_NAME),
                    ).filter { it.isFile && it.canRead() }
                }
            }
        }
    }

    /** 将系统进程 UID 转为脱敏角色标签，避免直接回显原始数字 UID */
    fun uidRoleOf(uid: Int?): String = if (uid == null) "unknown" else PathDiagnosis.uidRoleOf(uid)

    internal fun resetForTest(
        externalDebugDir: File?,
        internalFallbackDir: File?,
        clockMs: () -> Long = ::defaultMonotonicMs,
        maxMemoryEvents: Int = DEFAULT_MAX_MEMORY_EVENTS,
    ) {
        val previousGen = synchronized(lock) {
            val prev = storageConfig.generation
            val nextGen = writeGeneration.incrementAndGet()
            sessionId = newSessionId()
            attemptSeq.set(0L)
            sourceSeqMap.clear()
            memoryBuffer.clear()
            storageConfig = StorageConfigSnapshot(
                generation = nextGen,
                externalDebugDir = externalDebugDir,
                internalFallbackDir = internalFallbackDir,
            )
            this.clockMsProvider = clockMs
            this.maxMemoryEvents = maxMemoryEvents.coerceAtLeast(1)
            this.droppedCount = 0
            this.storageDegraded = false
            this.degradedReason = null
            _lastAuthAttempt.value = null
            refreshStorageTierLocked()
            prev
        }
        closeStreamsBlocking(maxGenerationToClose = previousGen)
    }

    private fun refreshStorageTierLocked() {
        val cfg = storageConfig
        val ext = cfg.externalDebugDir
        if (ext != null && canUseDirectory(ext)) {
            storageTier = StorageTier.EXTERNAL_PRIMARY
            storageDegraded = false
            degradedReason = null
            return
        }
        val internal = cfg.internalFallbackDir
        if (internal != null && canUseDirectory(internal)) {
            storageTier = StorageTier.INTERNAL_FALLBACK
            storageDegraded = ext != null
            degradedReason = if (ext != null) AuthAndPiErrorCodes.LOG_DIR_UNWRITABLE else null
            return
        }
        storageTier = StorageTier.MEMORY_ONLY
        storageDegraded = ext != null || internal != null
        degradedReason = if (storageDegraded) AuthAndPiErrorCodes.LOG_DIR_UNWRITABLE else null
    }

    private fun pushToMemoryBufferLocked(entry: BootDiagnosticEvent) {
        if (memoryBuffer.size >= maxMemoryEvents) {
            // 关键终态/错误/恢复事件优先保底：优先淘汰最早的非关键事件
            val nonCriticalIdx = memoryBuffer.indexOfFirst { !it.critical }
            if (nonCriticalIdx >= 0) {
                memoryBuffer.removeAt(nonCriticalIdx)
            } else if (memoryBuffer.isNotEmpty()) {
                memoryBuffer.removeFirst()
            }
            droppedCount++
        }
        memoryBuffer.addLast(entry)
    }

    private fun enqueueWrite(config: StorageConfigSnapshot, fileName: String, content: String) {
        if (writeChannel.trySend(WriteCommand.Append(config, fileName, content)).isSuccess) return
        // 异步队列满时降级为同步写盘兜底，绝不静默丢弃或向调用方抛异常
        synchronized(ioLock) {
            if (config.generation == storageConfig.generation) {
                appendToBestWritableDirIoLocked(config, fileName, content)
                flushOpenStreamsLocked()
            }
        }
    }

    private fun handleCommand(cmd: WriteCommand): Boolean = when (cmd) {
        is WriteCommand.Append -> {
            if (cmd.config.generation == storageConfig.generation) {
                synchronized(ioLock) {
                    if (cmd.config.generation == storageConfig.generation) {
                        appendToBestWritableDirIoLocked(cmd.config, cmd.fileName, cmd.content)
                        true
                    } else {
                        false
                    }
                }
            } else {
                false
            }
        }
        is WriteCommand.Flush -> {
            synchronized(ioLock) { flushOpenStreamsLocked() }
            cmd.ack.complete(Unit)
            false
        }
        is WriteCommand.CloseStreams -> {
            synchronized(ioLock) { closeStreamsUpToGenerationLocked(cmd.maxGenerationToClose) }
            cmd.ack.complete(Unit)
            false
        }
    }

    private fun closeStreamsBlocking(
        maxGenerationToClose: Long,
        timeoutMs: Long = DEFAULT_FLUSH_TIMEOUT_MS,
    ) {
        val ack = CompletableDeferred<Unit>()
        runCatching {
            runBlocking {
                withTimeoutOrNull(timeoutMs.coerceAtLeast(1L)) {
                    writeChannel.send(WriteCommand.CloseStreams(maxGenerationToClose, ack))
                    ack.await()
                }
            }
        }
        synchronized(ioLock) { closeStreamsUpToGenerationLocked(maxGenerationToClose) }
    }

    private fun appendToBestWritableDirIoLocked(
        config: StorageConfigSnapshot,
        fileName: String,
        content: String,
    ) {
        val ext = config.externalDebugDir
        if (ext != null && tryAppendToDirIoLocked(ext, fileName, content, config.generation)) {
            storageTier = StorageTier.EXTERNAL_PRIMARY
            storageDegraded = false
            degradedReason = null
            return
        }
        val internal = config.internalFallbackDir
        if (internal != null && tryAppendToDirIoLocked(internal, fileName, content, config.generation)) {
            storageTier = StorageTier.INTERNAL_FALLBACK
            storageDegraded = ext != null
            degradedReason = if (ext != null) AuthAndPiErrorCodes.LOG_DIR_UNWRITABLE else null
            return
        }
        storageTier = StorageTier.MEMORY_ONLY
        if (ext != null || internal != null) {
            storageDegraded = true
            degradedReason = AuthAndPiErrorCodes.LOG_DIR_UNWRITABLE
        }
    }

    private fun canUseDirectory(dir: File): Boolean {
        if (dir.exists()) return dir.isDirectory && dir.canWrite()
        return runCatching { dir.mkdirs() && dir.isDirectory }.getOrDefault(false)
    }

    private fun tryAppendToDirIoLocked(
        dir: File,
        fileName: String,
        content: String,
        generation: Long,
    ): Boolean {
        return try {
            if (dir.exists() && !dir.isDirectory) return false
            if (!dir.exists() && !dir.mkdirs() && !dir.isDirectory) return false
            val bytes = content.toByteArray(Charsets.UTF_8)
            val stream = ensureStreamLocked(dir, fileName, bytes.size, generation)
            stream.out.write(bytes)
            stream.writtenBytes += bytes.size
            true
        } catch (e: IOException) {
            closeStreamIfDirMatchesLocked(fileName, dir.absolutePath)
            runCatching { Timber.w(e, "ServiceBootLogger write failed in %s", PathDiagnosis.pathCategoryOf(dir.absolutePath)) }
            false
        } catch (e: SecurityException) {
            closeStreamIfDirMatchesLocked(fileName, dir.absolutePath)
            runCatching { Timber.w(e, "ServiceBootLogger permission denied") }
            false
        } catch (_: Throwable) {
            closeStreamIfDirMatchesLocked(fileName, dir.absolutePath)
            false
        }
    }

    private fun ensureStreamLocked(
        dir: File,
        fileName: String,
        incomingBytes: Int,
        generation: Long,
    ): ManagedStream {
        val targetDirPath = dir.absolutePath
        val existing = openStreams[fileName]
        if (existing != null) {
            if (existing.generation != generation || existing.dirPath != targetDirPath || !existing.file.exists()) {
                closeStreamLocked(fileName)
            } else if (existing.writtenBytes + incomingBytes > MAX_BYTES) {
                closeStreamLocked(fileName)
                rotateFile(existing.file, dir, fileName)
            } else {
                return existing
            }
        }
        val file = File(dir, fileName)
        if (file.exists() && file.length() > MAX_BYTES) {
            rotateFile(file, dir, fileName)
        }
        val initialLen = if (file.exists()) file.length() else 0L
        val buffered = BufferedOutputStream(FileOutputStream(file, true), STREAM_BUFFER_BYTES)
        return ManagedStream(generation, targetDirPath, file, buffered, initialLen).also {
            openStreams[fileName] = it
        }
    }

    private fun flushOpenStreamsLocked() {
        val failed = mutableListOf<String>()
        for ((key, managed) in openStreams) {
            try {
                managed.out.flush()
            } catch (_: Throwable) {
                failed += key
            }
        }
        failed.forEach(::closeStreamLocked)
    }

    private fun closeStreamIfDirMatchesLocked(fileName: String, targetDirPath: String) {
        if (openStreams[fileName]?.dirPath == targetDirPath) {
            closeStreamLocked(fileName)
        }
    }

    private fun closeStreamLocked(fileName: String) {
        openStreams.remove(fileName)?.let { managed ->
            runCatching { managed.out.flush() }
            runCatching { managed.out.close() }
        }
    }

    private fun closeStreamsUpToGenerationLocked(maxGenerationToClose: Long) {
        openStreams.entries
            .filter { it.value.generation <= maxGenerationToClose }
            .map { it.key }
            .forEach(::closeStreamLocked)
    }

    private fun rotateFile(file: File, dir: File, fileName: String) {
        val bak = File(dir, "$fileName.1")
        if (bak.exists()) bak.delete()
        if (!file.renameTo(bak)) {
            runCatching {
                file.copyTo(bak, overwrite = true)
                file.delete()
            }
        }
    }

    private fun sanitizeEvidence(raw: Map<String, String>): Map<String, String> {
        if (raw.isEmpty()) return emptyMap()
        return buildMap(raw.size) {
            for ((key, value) in raw) {
                val redacted = if (UnifiedRedactor.isSensitiveKey(key, RedactionProfile.LOCAL_DIAG)) {
                    UnifiedRedactor.redactionForKey(key)
                } else {
                    redactValue(value)
                }
                put(key, redacted)
            }
        }
    }

    private fun redactValue(value: String): String =
        UnifiedRedactor.redactText(value, RedactionProfile.LOCAL_DIAG)

    private fun newSessionId(): String = "s-${UUID.randomUUID().toString().replace("-", "").take(12)}"

    private fun safeElapsedMs(): Long = runCatching { clockMsProvider() }.getOrElse { defaultMonotonicMs() }

    private fun defaultMonotonicMs(): Long = runCatching { SystemClock.elapsedRealtime() }
        .getOrElse { System.nanoTime() / 1_000_000L }

    private fun safePid(): Int = runCatching { Process.myPid() }.getOrDefault(-1)

    private fun safeDeviceSummary(): String {
        val mfg = runCatching { Build.MANUFACTURER }.getOrNull().orEmpty().ifBlank { "unknown" }
        val model = runCatching { Build.MODEL }.getOrNull().orEmpty().ifBlank { "unknown" }
        val api = runCatching { Build.VERSION.SDK_INT }.getOrDefault(-1)
        return "device=$mfg $model api=$api"
    }
}
