package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.project.ZipSafety
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LEGACY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_UNKNOWN
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import kotlinx.coroutines.withContext
import kotlinx.serialization.EncodeDefault
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber
import java.io.BufferedWriter
import java.io.File
import java.io.FileWriter
import java.time.Instant
import java.time.LocalDateTime
import java.time.ZoneId
import java.time.ZonedDateTime
import java.time.format.DateTimeFormatter
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 一次运行落盘成一个文件，一行一条 JSON
 *
 * 这是**诊断产物**不是领域状态：历史 JSONL 保持可读，缺失字段一律映射为 `null`/`"unknown"`，
 * 绝不补写 `0` 或从已渲染文本反推业务成功。
 */
@OptIn(ExperimentalSerializationApi::class)
@Serializable
sealed interface RunSessionRecord {

    @Serializable
    @SerialName("header")
    data class Header(
        val startedAt: Long,
        val tasks: List<String>,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val schemaVersion: Int? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val appSessionId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val executionId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val taskInstanceIds: List<String>? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val traceId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val spanId: String? = null,
    ) : RunSessionRecord

    /**
     * [text] 是**已渲染的成品文本**，写入那一刻的语言被冻进文件。
     * 新增 v2 关联字段均默认省略（`@EncodeDefault(NEVER)`），不增大非结构化行体积且兼容旧版 JSONL 读取。
     */
    @Serializable
    @SerialName("line")
    data class Line(
        override val atMillis: Long,
        override val kind: RunLogKind,
        val text: String,
        /** 原样 details_json；只有调试模式下才写，平时它占掉文件的绝大部分体积 */
        val detail: String? = null,
        /** 任务起止标记，历史详情页靠它分组；旧版本写的文件没有这个字段，读出来是 null，详情页退回平铺 */
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        override val task: RunLogTaskMark? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val taskInstanceId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val taskAttempt: Int? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val errorCode: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val causeEventId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val outcome: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val traceId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val spanId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val roundIndex: Int? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val opStage: String? = null,
    ) : RunSessionRecord, RunLogLine

    @Serializable
    @SerialName("footer")
    data class Footer(
        val endedAt: Long,
        val outcome: RunSessionOutcome,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val errorCode: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val causeEventId: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val snapshotRevision: Long? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val stopSource: String? = null,
        @EncodeDefault(EncodeDefault.Mode.NEVER)
        val degraded: Boolean? = null,
    ) : RunSessionRecord
}

/** 收尾时写进 Footer 的结局；[NOT_RUN] 表示没投出去就结束了；[INTERRUPTED] 表示异常退出未闭合恢复。 */
@Serializable
enum class RunSessionOutcome {
    COMPLETED,
    COMPLETED_WITH_FAILURES,
    CANCELLED,
    FAILED,
    NOT_RUN,
    INTERRUPTED,
}

fun RunEndReason.toSessionOutcome(): RunSessionOutcome = when (this) {
    is RunEndReason.NotRun -> RunSessionOutcome.NOT_RUN
    is RunEndReason.Ran -> when (result) {
        is ExecutionResult.Completed -> RunSessionOutcome.COMPLETED
        is ExecutionResult.CompletedWithFailures -> RunSessionOutcome.COMPLETED_WITH_FAILURES
        is ExecutionResult.Cancelled -> RunSessionOutcome.CANCELLED
        is ExecutionResult.Failed -> RunSessionOutcome.FAILED
    }
}

/** 带健康信息的 JSONL 读取结果，可识别截断坏行与进程异常退出导致的未闭合会话。 */
data class DecodedSessionLog(
    val records: List<RunSessionRecord>,
    val skippedMalformedLines: Int,
    val unclosedSession: Boolean,
    val schemaVersion: Int,
)

/** 列表页要显示的那几项，全部从文件名与 stat 得来。 */
data class RunSessionLogFile(
    val fileName: String,
    val startedAt: Long,
    val sizeBytes: Long,
    val taskCount: Int,
)

class RunSessionLogStore {

    /** 打开一个新会话（兼容既有签名）；返回 null 表示建不出文件，调用方照常跑。 */
    suspend fun open(startedAt: Long, tasks: List<String>): RunSessionWriter? =
        open(
            startedAt = startedAt,
            tasks = tasks,
            schemaVersion = null,
            appSessionId = null,
            executionId = null,
            taskInstanceIds = null,
        )

    /** 打开带可选 v2 关联元数据的会话文件；磁盘不可写时安全返回 null 不阻塞执行与停机。 */
    suspend fun open(
        startedAt: Long,
        tasks: List<String>,
        schemaVersion: Int?,
        appSessionId: String?,
        executionId: String?,
        taskInstanceIds: List<String>?,
        traceId: String? = null,
        spanId: String? = null,
    ): RunSessionWriter? =
        withContext(MaaDispatchers.IO) {
            runCatching {
                val stamp = Instant.ofEpochMilli(startedAt)
                    .atZone(ZoneId.systemDefault())
                    .format(FILE_STAMP)
                val dir = sessionDir(create = true)
                var file = File(dir, "$PREFIX$stamp${SEPARATOR}${tasks.size}$SUFFIX")
                // 同一秒里开两轮会撞名（被拒的那轮也开文件），追加写会把两轮混进一个文件
                var collision = 0
                while (file.exists()) {
                    collision += 1
                    file = File(
                        dir,
                        "$PREFIX$stamp${SEPARATOR}${tasks.size}${SEPARATOR}$collision$SUFFIX",
                    )
                }
                val activeKey = activeSessionKey(file)
                activeSessionFiles.add(activeKey)
                val writer = try {
                    RunSessionWriter(
                        writer = BufferedWriter(FileWriter(file, true)),
                        onClose = { activeSessionFiles.remove(activeKey) },
                    )
                } catch (t: Throwable) {
                    activeSessionFiles.remove(activeKey)
                    throw t
                }
                writer.write(
                    listOf(
                        RunSessionRecord.Header(
                            startedAt = startedAt,
                            tasks = tasks,
                            schemaVersion = schemaVersion,
                            appSessionId = appSessionId,
                            executionId = executionId,
                            taskInstanceIds = taskInstanceIds,
                            traceId = traceId,
                            spanId = spanId,
                        ),
                    ),
                )
                writer
            }.onFailure { Timber.w(it, "open session log file failed") }.getOrNull()
        }

    suspend fun list(): List<RunSessionLogFile> = withContext(MaaDispatchers.IO) {
        runCatching {
            val dir = sessionDir(create = false)
            if (!dir.isDirectory) return@withContext emptyList()
            dir.listFiles()
                ?.filter { it.isFile && it.name.startsWith(PREFIX) && it.name.endsWith(SUFFIX) }
                ?.map(::describe)
                ?.sortedByDescending { it.startedAt }
                .orEmpty()
        }.getOrElse {
            Timber.w(it, "list session logs failed")
            emptyList()
        }
    }

    /** 解不出的行跳过而不是整份作废：被杀进程留下的半行不该毁掉前面几百条 */
    suspend fun read(fileName: String): List<RunSessionRecord> =
        readWithHealth(fileName).records

    /** 读取会话记录并附带坏行数、schemaVersion 与未闭合会话检测（Header 无 Footer 视为未闭合）。 */
    suspend fun readWithHealth(fileName: String): DecodedSessionLog = withContext(MaaDispatchers.IO) {
        val file = resolveSafeSessionFile(fileName)
        if (file == null || !file.isFile) {
            return@withContext DecodedSessionLog(emptyList(), 0, false, LEGACY_SCHEMA_VERSION)
        }
        runCatching {
            val records = mutableListOf<RunSessionRecord>()
            var malformed = 0
            file.readLines()
                .filter { it.isNotBlank() }
                .forEach { line ->
                    val decoded = runCatching { JSON.decodeFromString<RunSessionRecord>(line) }.getOrNull()
                    if (decoded != null) {
                        records += decoded
                    } else {
                        malformed++
                    }
                }
            val header = records.firstOrNull() as? RunSessionRecord.Header
            val hasFooter = records.any { it is RunSessionRecord.Footer }
            val schemaVersion = header?.schemaVersion ?: LEGACY_SCHEMA_VERSION
            DecodedSessionLog(
                records = records,
                skippedMalformedLines = malformed,
                unclosedSession = header != null && !hasFooter,
                schemaVersion = schemaVersion,
            )
        }.getOrElse {
            Timber.w(it, "read session log failed: %s", fileName)
            DecodedSessionLog(emptyList(), 0, false, LEGACY_SCHEMA_VERSION)
        }
    }

    /**
     * 将历史 v1 或新版 v2 会话 JSONL 投影为 [StructuredLogEvent] 列表。
     *
     * 兼容铁律：
     * - 旧 JSONL 缺失的 `appSessionId` 记 `"unknown"`，缺失的 `executionId`/`taskInstanceId`/`taskAttempt`/`displayId`/`elapsedMs`
     *   一律记 `null`，绝不填 `0`；
     * - 绝不根据渲染后的 `Line.text` 反推业务成功，旧行 `outcome` 记 [EventOutcome.UNKNOWN]；
     * - 若存在 Header 但缺失 Footer，自动追加一条 `INTERRUPTED` 观察事件标记异常未闭合。
     */
    suspend fun readAsStructuredEvents(fileName: String): List<StructuredLogEvent> {
        val decoded = readWithHealth(fileName)
        if (decoded.records.isEmpty()) return emptyList()
        val header = decoded.records.firstOrNull() as? RunSessionRecord.Header
        val schemaVer = header?.schemaVersion ?: LEGACY_SCHEMA_VERSION
        val appSession = header?.appSessionId?.takeIf(String::isNotBlank) ?: OBSERVABILITY_UNKNOWN
        val executionId = header?.executionId?.takeIf(String::isNotBlank)
        val out = mutableListOf<StructuredLogEvent>()
        var seq = 0L
        for (record in decoded.records) {
            seq++
            when (record) {
                is RunSessionRecord.Header -> {
                    val headerEvidence = linkedMapOf("plannedTaskCount" to record.tasks.size.toString())
                    record.traceId?.takeIf(String::isNotBlank)?.let { headerEvidence["traceId"] = it }
                    record.spanId?.takeIf(String::isNotBlank)?.let { headerEvidence["spanId"] = it }
                    out += StructuredLogEvent(
                        schemaVersion = schemaVer,
                        appSessionId = appSession,
                        executionId = executionId,
                        eventId = "jsonl-$fileName-header-$seq",
                        seq = seq,
                        source = "session_jsonl",
                        sourceSeq = seq,
                        wallTime = Instant.ofEpochMilli(record.startedAt).toString(),
                        wallTimeEpochMs = record.startedAt,
                        stage = "session",
                        event = "session_header",
                        outcome = EventOutcome.STARTED,
                        evidence = headerEvidence,
                        critical = true,
                    )
                }

                is RunSessionRecord.Line -> {
                    val explicitOutcome = record.outcome?.let { raw ->
                        runCatching { EventOutcome.valueOf(raw) }.getOrDefault(EventOutcome.UNKNOWN)
                    } ?: EventOutcome.UNKNOWN
                    val evidence = linkedMapOf<String, String>()
                    evidence["kind"] = record.kind.name
                    evidence["text"] = ObservabilityRedactor.redactText(record.text)
                    record.task?.let { mark ->
                        evidence["taskMarkEdge"] = mark.edge.name
                        evidence["taskMarkLabel"] = ObservabilityRedactor.redactText(mark.name)
                    }
                    record.traceId?.takeIf(String::isNotBlank)?.let { evidence["traceId"] = it }
                    record.spanId?.takeIf(String::isNotBlank)?.let { evidence["spanId"] = it }
                    record.roundIndex?.takeIf { it >= 0 }?.let { evidence["roundIndex"] = it.toString() }
                    record.opStage?.takeIf(String::isNotBlank)?.let { evidence["opStage"] = it }
                    out += StructuredLogEvent(
                        schemaVersion = schemaVer,
                        appSessionId = appSession,
                        executionId = executionId,
                        taskInstanceId = record.taskInstanceId,
                        taskAttempt = record.taskAttempt,
                        eventId = "jsonl-$fileName-line-$seq",
                        seq = seq,
                        source = "session_jsonl",
                        sourceSeq = seq,
                        wallTime = Instant.ofEpochMilli(record.atMillis).toString(),
                        wallTimeEpochMs = record.atMillis,
                        stage = if (record.task != null) "task" else "log",
                        event = "session_line",
                        outcome = explicitOutcome,
                        errorCode = record.errorCode,
                        causeEventId = record.causeEventId,
                        evidence = evidence,
                        critical = record.kind == RunLogKind.Error || record.errorCode != null,
                    )
                }

                is RunSessionRecord.Footer -> {
                    val outcome = when (record.outcome) {
                        RunSessionOutcome.COMPLETED -> EventOutcome.SUCCEEDED
                        RunSessionOutcome.COMPLETED_WITH_FAILURES -> EventOutcome.FAILED
                        RunSessionOutcome.CANCELLED -> EventOutcome.CANCELLED
                        RunSessionOutcome.FAILED -> EventOutcome.FAILED
                        RunSessionOutcome.NOT_RUN -> EventOutcome.NOT_RUN
                        RunSessionOutcome.INTERRUPTED -> EventOutcome.INTERRUPTED
                    }
                    val evidence = linkedMapOf("footerOutcome" to record.outcome.name)
                    record.snapshotRevision?.let { evidence["snapshotRevision"] = it.toString() }
                    record.stopSource?.let { evidence["stopSource"] = it }
                    record.degraded?.let { evidence["degraded"] = it.toString() }
                    out += StructuredLogEvent(
                        schemaVersion = schemaVer,
                        appSessionId = appSession,
                        executionId = executionId,
                        eventId = "jsonl-$fileName-footer-$seq",
                        seq = seq,
                        source = "session_jsonl",
                        sourceSeq = seq,
                        wallTime = Instant.ofEpochMilli(record.endedAt).toString(),
                        wallTimeEpochMs = record.endedAt,
                        stage = "session",
                        event = "session_footer",
                        outcome = outcome,
                        errorCode = record.errorCode,
                        causeEventId = record.causeEventId,
                        evidence = evidence,
                        critical = true,
                    )
                }
            }
        }
        if (decoded.unclosedSession) {
            seq++
            val lastTs = (decoded.records.lastOrNull() as? RunSessionRecord.Line)?.atMillis
                ?: header?.startedAt
                ?: 0L
            out += StructuredLogEvent(
                schemaVersion = schemaVer,
                appSessionId = appSession,
                executionId = executionId,
                eventId = "jsonl-$fileName-unclosed-$seq",
                seq = seq,
                source = "session_jsonl",
                sourceSeq = seq,
                wallTime = if (lastTs > 0L) Instant.ofEpochMilli(lastTs).toString() else OBSERVABILITY_UNKNOWN,
                wallTimeEpochMs = lastTs.takeIf { it > 0L },
                stage = "session",
                event = "session_unclosed_interrupted",
                outcome = EventOutcome.INTERRUPTED,
                errorCode = ObservabilityErrorCode.PROCESS_INTERRUPTED,
                evidence = mapOf("skippedMalformedLines" to decoded.skippedMalformedLines.toString()),
                critical = true,
            )
        }
        return out
    }

    /**
     * 仅允许删除 `log/run/` 下的单个常规会话文件；严禁在 `maafw.log` 目录树内创建或删除任何子目录
     * （防范上游 #631：MaaFramework `Logger::start_logging` detached 线程无 `error_code` 遍历目录触发 SIGABRT）。
     */
    suspend fun delete(fileName: String): Boolean = withContext(MaaDispatchers.IO) {
        runCatching {
            val target = resolveSafeSessionFile(fileName) ?: return@withContext false
            target.isFile && target.delete()
        }.getOrDefault(false)
    }

    /**
     * 清理过期、超份数或超总字节上限的常规 `.jsonl` 会话文件（绝不删除或重建 `log/` 下任何子目录，
     * 且强制跳过当前仍处于打开状态的活跃会话文件）。
     * 先按 [keepDays] 删除过期会话，再按时间倒序保留最新 [maxFiles] 份且累计体积不超过 [maxTotalBytes]。
     */
    suspend fun cleanup(
        keepDays: Int = KEEP_DAYS,
        maxFiles: Int = MAX_SESSION_FILES,
        maxTotalBytes: Long = MAX_TOTAL_BYTES,
    ): Int = withContext(MaaDispatchers.IO) {
        val cutoff = computeCleanupCutoffMillis(keepDays)
        val dir = sessionDir(create = false)
        val all = list()
        var deleted = 0
        val withinTtl = ArrayList<RunSessionLogFile>(all.size)
        for (item in all) {
            if (isActiveSessionFile(dir, item.fileName)) continue
            if (item.startedAt < cutoff) {
                if (delete(item.fileName)) deleted++
            } else {
                withinTtl += item
            }
        }
        val fileCap = maxFiles.coerceAtLeast(0)
        val byteCap = maxTotalBytes.coerceAtLeast(0L)
        var retainedCount = 0
        var retainedBytes = 0L
        for (item in withinTtl) {
            val overCount = retainedCount >= fileCap
            val overBytes = if (byteCap == 0L) {
                true
            } else {
                retainedCount > 0 && retainedBytes + item.sizeBytes > byteCap
            }
            if (overCount || overBytes) {
                if (delete(item.fileName)) deleted++
            } else {
                retainedCount++
                retainedBytes += item.sizeBytes
            }
        }
        deleted
    }

    /**
     * 文件名形如 `run_20260811_143052_3.jsonl`
     *
     * 03-14：跨夏令时（DST 重复/跳空）或跨时区漂移导致墙钟歧义时回退 `file.lastModified()`，
     * 解不出时间戳同样退回 mtime：文件仍然要能列出来、能删、能导出。
     */
    private fun describe(file: File): RunSessionLogFile {
        val parts = file.name.removePrefix(PREFIX).removeSuffix(SUFFIX).split(SEPARATOR)
        val startedAt = resolveStartedAtMillis(
            fileName = file.name,
            lastModifiedMs = file.lastModified(),
            zoneId = ZoneId.systemDefault(),
        )
        return RunSessionLogFile(
            fileName = file.name,
            startedAt = startedAt,
            sizeBytes = file.length(),
            taskCount = parts.getOrNull(2)?.toIntOrNull() ?: 0,
        )
    }

    /**
     * 仅在真正打开写入会话文件时按需建 `run/` 目录；只读列表、读取与清理绝不在 `AppPaths.LOG_DIR` 内触发目录变更（#631）。
     */
    private fun sessionDir(create: Boolean = false): File {
        val dir = File(AppPaths.LOG_DIR, DIR_NAME)
        if (create) dir.mkdirs()
        return dir
    }

    private fun resolveSafeSessionFile(fileName: String): File? {
        if (fileName.isBlank() || fileName == "." || fileName == "..") return null
        if ('/' in fileName || '\\' in fileName || ".." in fileName || '\u0000' in fileName) return null
        val dir = sessionDir(create = false)
        if (!dir.isDirectory) return null
        return runCatching { ZipSafety.resolveSafeTarget(dir, fileName) }.getOrNull()
    }

    internal companion object {
        const val DIR_NAME = "run"
        const val PREFIX = "run_"
        const val SUFFIX = ".jsonl"
        const val SEPARATOR = "_"
        const val KEEP_DAYS = 30
        const val MAX_SESSION_FILES = 100
        const val MAX_TOTAL_BYTES = 32L * 1024 * 1024

        /** 进程内正在打开写入的活跃会话规范路径集合，防止 [cleanup] 误删当前轮次日志 */
        private val activeSessionFiles: MutableSet<String> = ConcurrentHashMap.newKeySet()

        private fun activeSessionKey(file: File): String =
            runCatching { file.canonicalPath }.getOrElse { file.absolutePath }

        private fun isActiveSessionFile(dir: File, fileName: String): Boolean =
            activeSessionKey(File(dir, fileName)) in activeSessionFiles

        val FILE_STAMP: DateTimeFormatter =
            DateTimeFormatter.ofPattern("yyyyMMdd${SEPARATOR}HHmmss")
        val JSON = AppJson.Lenient

        /** 03-14：按日历天数计算 DST 安全的清理截止时间戳（避免固定 `keepDays * 86400_000L` 在夏令时切换日偏差 1 小时） */
        internal fun computeCleanupCutoffMillis(
            keepDays: Int = KEEP_DAYS,
            zoneId: ZoneId = ZoneId.systemDefault(),
            now: ZonedDateTime = ZonedDateTime.now(zoneId),
        ): Long = now.minusDays(keepDays.toLong()).toInstant().toEpochMilli()

        /**
         * 03-14：解析文件名墙钟时间；当本地时间落入 DST 跳空/重叠歧义区间（合法偏移数 != 1）
         * 或与文件 `lastModifiedMs` 偏差超过 12 小时（跨时区切换）时，安全回退到 `lastModifiedMs`。
         */
        internal fun resolveStartedAtMillis(
            fileName: String,
            lastModifiedMs: Long,
            zoneId: ZoneId = ZoneId.systemDefault(),
        ): Long {
            val parts = fileName.removePrefix(PREFIX).removeSuffix(SUFFIX).split(SEPARATOR)
            if (parts.size < 2) return lastModifiedMs
            val parsedLocal = runCatching {
                LocalDateTime.parse("${parts[0]}$SEPARATOR${parts[1]}", FILE_STAMP)
            }.getOrNull() ?: return lastModifiedMs
            val validOffsets = zoneId.rules.getValidOffsets(parsedLocal)
            if (validOffsets.size != 1) {
                return if (lastModifiedMs > 0L) lastModifiedMs else parsedLocal.atZone(zoneId).toInstant().toEpochMilli()
            }
            return parsedLocal.atZone(zoneId).toInstant().toEpochMilli()
        }
    }
}

/**
 * 一个已打开的会话文件
 *
 * 不自带节流：攒批与冲洗周期归 [RunLogRecorder] 管，这里只管把给的东西写下去。
 * 写盘失败绝不抛出阻塞停机，通过 [writeChecked] 向调用方反馈降级状态。
 */
class RunSessionWriter internal constructor(
    private val writer: BufferedWriter,
    private val onClose: () -> Unit = {},
) {

    private val json = AppJson.DefaultEncoded
    private val closed = AtomicBoolean(false)

    fun write(records: List<RunSessionRecord>) {
        writeChecked(records)
    }

    /** 返回是否成功刷盘；磁盘满或 IO 异常时返回 false 供录制器标记“诊断记录不完整”。 */
    fun writeChecked(records: List<RunSessionRecord>): Boolean {
        if (records.isEmpty()) return true
        return runCatching {
            records.forEach { record ->
                writer.write(json.encodeToString(RunSessionRecord.serializer(), record))
                writer.newLine()
            }
            writer.flush()
            true
        }.onFailure { Timber.w(it, "write session log failed") }.getOrDefault(false)
    }

    fun close() {
        try {
            runCatching { writer.close() }.onFailure { Timber.w(it, "close session log failed") }
        } finally {
            if (closed.compareAndSet(false, true)) {
                onClose()
            }
        }
    }
}
