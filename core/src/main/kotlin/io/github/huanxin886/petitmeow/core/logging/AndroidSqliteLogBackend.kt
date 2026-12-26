package io.github.huanxin886.petitmeow.core.logging

import android.database.Cursor
import android.database.sqlite.SQLiteDatabase
import android.database.sqlite.SQLiteStatement
import java.io.File
import kotlinx.serialization.builtins.MapSerializer
import kotlinx.serialization.builtins.serializer
import kotlinx.serialization.json.Json

/** 封装数据库初始化与迁移所需的最小原语，便于纯 JVM 单测校验 PRAGMA 走 rawQuery 与异常路径关闭句柄。 */
internal interface SqliteDatabaseInitOps : AutoCloseable {
    fun enableWriteAheadLogging(): Boolean
    fun execSQL(sql: String)
    fun executePragmaQuery(pragmaSql: String)
    fun queryUserVersion(): Int
    fun beginTransactionNonExclusive()
    fun setTransactionSuccessful()
    fun endTransaction()
}

/**
 * 仅由 `:app` 主进程独占持有的 Android SQLite 后端（WAL + `synchronous=NORMAL` + `busy_timeout=5000`）。
 *
 * 兼容读取既有 v1 `petit_runs.db`，并在 `initializeSchema()` 中按 `PRAGMA user_version` 幂等迁移至 v2。
 */
class AndroidSqliteLogBackend(
    private val dbFile: File,
) : StructuredSqliteLogBackend {

    private var db: SQLiteDatabase? = null
    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
        explicitNulls = false
    }
    private val evidenceMapSerializer = MapSerializer(String.serializer(), String.serializer())

    override fun initializeSchema() {
        if (db != null) return
        dbFile.parentFile?.mkdirs()
        db = openAndInitialize(
            opener = { SQLiteDatabase.openOrCreateDatabase(dbFile, null) },
            wrap = { AndroidSqliteDatabaseInitOps(it) },
        )
    }

    override fun schemaVersion(): Int = queryUserVersion(requireDb())

    override fun insertBatch(events: List<LogEvent>) {
        if (events.isEmpty()) return
        val database = requireDb()
        database.beginTransactionNonExclusive()
        try {
            val stmt = database.compileStatement(LogSqlSchema.INSERT_SQL)
            stmt.use {
                for (e in events) {
                    stmt.clearBindings()
                    stmt.bindLong(1, e.timestampEpochMs)
                    stmt.bindString(2, e.sessionId)
                    stmt.bindString(3, e.taskId)
                    stmt.bindString(4, e.module)
                    stmt.bindLong(5, e.level.severity.toLong())
                    stmt.bindString(6, e.message)
                    stmt.bindDouble(7, e.timings.captureMs)
                    stmt.bindDouble(8, e.timings.cvGateMs)
                    stmt.bindDouble(9, e.timings.inferMs)
                    stmt.bindDouble(10, e.timings.actionMs)
                    stmt.bindDouble(11, e.timings.totalMs)
                    stmt.bindString(12, e.configHash)
                    stmt.bindString(13, e.extraJson)
                    stmt.executeInsert()
                }
            }
            database.setTransactionSuccessful()
        } finally {
            database.endTransaction()
        }
    }

    override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
        if (events.isEmpty()) return
        val database = requireDb()
        database.beginTransactionNonExclusive()
        try {
            val stmt = database.compileStatement(LogSqlSchema.INSERT_STRUCTURED_SQL)
            stmt.use {
                for (e in events) {
                    stmt.clearBindings()
                    stmt.bindString(1, e.eventId)
                    stmt.bindLong(2, e.schemaVersion.toLong())
                    stmt.bindString(3, e.appSessionId)
                    stmt.bindNullableString(4, e.attemptId)
                    stmt.bindNullableString(5, e.executionId)
                    stmt.bindNullableString(6, e.taskInstanceId)
                    stmt.bindNullableLong(7, e.taskAttempt?.toLong())
                    stmt.bindNullableString(8, e.stepId)
                    stmt.bindNullableLong(9, e.seq)
                    stmt.bindString(10, e.source)
                    stmt.bindNullableLong(11, e.sourceSeq)
                    stmt.bindString(12, e.wallTime)
                    stmt.bindNullableLong(13, e.wallTimeEpochMs)
                    stmt.bindNullableLong(14, e.elapsedMs)
                    stmt.bindNullableLong(15, e.durationMs)
                    stmt.bindString(16, e.stage)
                    stmt.bindString(17, e.event)
                    stmt.bindNullableString(18, e.outcome?.name)
                    stmt.bindNullableString(19, e.errorCode)
                    stmt.bindNullableString(20, e.causeEventId)
                    stmt.bindNullableLong(21, e.displayId?.toLong())
                    stmt.bindNullableLong(22, e.displayGeneration)
                    stmt.bindNullableLong(23, e.frameId)
                    stmt.bindNullableString(24, e.configHash)
                    val persistedEvidence = mergeRepeatCountEvidence(e.evidence, e.repeatCount)
                    stmt.bindString(25, json.encodeToString(evidenceMapSerializer, persistedEvidence))
                    stmt.bindNullableLong(26, e.retryCount?.toLong())
                    stmt.bindNullableString(27, e.nextAction)
                    stmt.bindLong(28, if (e.critical) 1L else 0L)
                    stmt.bindLong(29, if (e.late) 1L else 0L)
                    stmt.executeInsert()
                }
            }
            database.setTransactionSuccessful()
        } finally {
            database.endTransaction()
        }
    }

    override fun query(filter: LogQueryFilter): List<LogEvent> {
        val database = requireDb()
        val built = LogSqlSchema.buildSelect(filter)
        val strArgs = built.args.map { it.toString() }.toTypedArray()
        val results = mutableListOf<LogEvent>()
        database.rawQuery(built.sql, strArgs).use { cursor ->
            while (cursor.moveToNext()) {
                results += LogEvent(
                    id = cursor.getLong(0),
                    timestampEpochMs = cursor.getLong(1),
                    sessionId = cursor.getString(2),
                    taskId = cursor.getString(3),
                    module = cursor.getString(4),
                    level = LogLevel.fromSeverity(cursor.getInt(5)),
                    message = cursor.getString(6),
                    timings = FrameStageTimings(
                        captureMs = cursor.getDouble(7),
                        cvGateMs = cursor.getDouble(8),
                        inferMs = cursor.getDouble(9),
                        actionMs = cursor.getDouble(10),
                    ),
                    configHash = cursor.getString(11),
                    extraJson = cursor.getString(12),
                )
            }
        }
        return results
    }

    override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> {
        val database = requireDb()
        val built = LogSqlSchema.buildStructuredSelect(filter)
        val strArgs = built.args.map { it.toString() }.toTypedArray()
        val results = mutableListOf<StructuredLogEvent>()
        database.rawQuery(built.sql, strArgs).use { cursor ->
            while (cursor.moveToNext()) {
                val evidenceRaw = cursor.getString(24).orEmpty()
                val evidence = runCatching {
                    json.decodeFromString(evidenceMapSerializer, evidenceRaw)
                }.getOrDefault(emptyMap())
                val outcomeName = cursor.nullableString(17)
                results += StructuredLogEvent(
                    eventId = cursor.getString(0),
                    schemaVersion = cursor.getInt(1),
                    appSessionId = cursor.getString(2),
                    attemptId = cursor.nullableString(3),
                    executionId = cursor.nullableString(4),
                    taskInstanceId = cursor.nullableString(5),
                    taskAttempt = cursor.nullableInt(6),
                    stepId = cursor.nullableString(7),
                    seq = cursor.nullableLong(8),
                    source = cursor.getString(9),
                    sourceSeq = cursor.nullableLong(10),
                    wallTime = cursor.getString(11),
                    wallTimeEpochMs = cursor.nullableLong(12),
                    elapsedMs = cursor.nullableLong(13),
                    durationMs = cursor.nullableLong(14),
                    stage = cursor.getString(15),
                    event = cursor.getString(16),
                    outcome = outcomeName?.let { runCatching { EventOutcome.valueOf(it) }.getOrDefault(EventOutcome.UNKNOWN) },
                    errorCode = cursor.nullableString(18),
                    causeEventId = cursor.nullableString(19),
                    displayId = cursor.nullableInt(20),
                    displayGeneration = cursor.nullableLong(21),
                    frameId = cursor.nullableLong(22),
                    configHash = cursor.nullableString(23),
                    evidence = evidence,
                    retryCount = cursor.nullableInt(25),
                    repeatCount = decodeRepeatCountFromEvidence(evidence),
                    nextAction = cursor.nullableString(26),
                    critical = cursor.getInt(27) != 0,
                    late = cursor.getInt(28) != 0,
                )
            }
        }
        return results
    }

    override fun pruneOldestBeyond(maxRows: Int): Int {
        val safeMaxRows = maxRows.coerceAtLeast(0)
        val database = requireDb()
        if (countAll() <= safeMaxRows) return 0
        // 用 executeUpdateDelete 直接返回删除行数，消除删除后的冗余第 2 次 COUNT(*)
        return database.compileStatement(LogSqlSchema.PRUNE_SQL).use { stmt ->
            stmt.bindLong(1, safeMaxRows.toLong())
            stmt.executeUpdateDelete()
        }
    }

    override fun pruneStructuredBeyond(maxRows: Int): Int {
        val safeMaxRows = maxRows.coerceAtLeast(0)
        val database = requireDb()
        if (countStructured() <= safeMaxRows) return 0
        // 用 executeUpdateDelete 直接返回删除行数，消除删除后的冗余第 2 次 COUNT(*)
        return database.compileStatement(LogSqlSchema.PRUNE_STRUCTURED_SQL).use { stmt ->
            stmt.bindLong(1, safeMaxRows.toLong())
            stmt.executeUpdateDelete()
        }
    }

    override fun pruneClosedSnapshotsBeyond(maxClosedRows: Int): Int {
        val safeMaxRows = maxClosedRows.coerceAtLeast(0)
        val database = requireDb()
        if (countClosedSnapshots(database) <= safeMaxRows) return 0
        return database.compileStatement(LogSqlSchema.PRUNE_CLOSED_SNAPSHOTS_SQL).use { stmt ->
            stmt.bindString(1, SessionLifecyclePhase.PREPARING.name)
            stmt.bindString(2, SessionLifecyclePhase.RUNNING.name)
            stmt.bindString(3, SessionLifecyclePhase.STOPPING.name)
            stmt.bindString(4, SessionLifecyclePhase.PREPARING.name)
            stmt.bindString(5, SessionLifecyclePhase.RUNNING.name)
            stmt.bindString(6, SessionLifecyclePhase.STOPPING.name)
            stmt.bindLong(7, safeMaxRows.toLong())
            stmt.executeUpdateDelete()
        }
    }

    override fun checkpointWalTruncate(): Boolean {
        val database = db ?: return false
        if (!database.isOpen) return false
        // Android SQLiteDatabase.execSQL 拒绝返回结果行的 PRAGMA，必须走 rawQuery 并核对 busy 列为 0
        return database.rawQuery("PRAGMA wal_checkpoint(TRUNCATE)", null).use { cursor ->
            cursor.moveToFirst() && cursor.getInt(0) == 0
        }
    }

    override fun countAll(): Int {
        val database = requireDb()
        database.rawQuery("SELECT COUNT(*) FROM run_logs", null).use { cursor ->
            return if (cursor.moveToFirst()) cursor.getInt(0) else 0
        }
    }

    override fun countStructured(): Int {
        val database = requireDb()
        database.rawQuery("SELECT COUNT(*) FROM structured_events", null).use { cursor ->
            return if (cursor.moveToFirst()) cursor.getInt(0) else 0
        }
    }

    override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
        val database = requireDb()
        val key = snapshot.executionId?.takeIf { it.isNotBlank() } ?: "app:${snapshot.appSessionId}"
        val encoded = json.encodeToString(AuthoritativeRunSnapshot.serializer(), snapshot)
        val stmt = database.compileStatement(LogSqlSchema.UPSERT_SNAPSHOT_SQL)
        stmt.use {
            stmt.bindString(1, key)
            stmt.bindString(2, snapshot.appSessionId)
            stmt.bindNullableString(3, snapshot.executionId)
            stmt.bindString(4, snapshot.sessionPhase.name)
            stmt.bindString(5, snapshot.sessionOutcome.name)
            stmt.bindLong(6, snapshot.snapshotRevision)
            stmt.bindLong(7, snapshot.updatedAtEpochMs)
            stmt.bindString(8, encoded)
            stmt.executeInsert()
        }
    }

    override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> {
        val database = requireDb()
        val sql = """
            SELECT snapshot_json FROM session_snapshots
            WHERE session_phase IN (?, ?, ?) AND app_session_id != ?
            ORDER BY updated_at_ms DESC
        """.trimIndent()
        val args = arrayOf(
            SessionLifecyclePhase.PREPARING.name,
            SessionLifecyclePhase.RUNNING.name,
            SessionLifecyclePhase.STOPPING.name,
            excludeAppSessionId,
        )
        val out = mutableListOf<AuthoritativeRunSnapshot>()
        database.rawQuery(sql, args).use { cursor ->
            while (cursor.moveToNext()) {
                val raw = cursor.getString(0)
                runCatching {
                    json.decodeFromString(AuthoritativeRunSnapshot.serializer(), raw)
                }.getOrNull()?.let { out += it }
            }
        }
        return out
    }

    override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? {
        val database = requireDb()
        val clauses = mutableListOf<String>()
        val args = mutableListOf<String>()
        if (!executionId.isNullOrBlank()) {
            clauses += "execution_id = ?"
            args += executionId
        }
        if (onlyFailed) {
            clauses += "session_outcome IN (?, ?, ?, ?)"
            args += SessionOutcome.FAILED.name
            args += SessionOutcome.COMPLETED_WITH_FAILURES.name
            args += SessionOutcome.NOT_RUN.name
            args += SessionOutcome.INTERRUPTED.name
        }
        val where = if (clauses.isEmpty()) "" else "WHERE " + clauses.joinToString(" AND ")
        val sql = "SELECT snapshot_json FROM session_snapshots $where ORDER BY updated_at_ms DESC LIMIT 1"
        database.rawQuery(sql, args.toTypedArray()).use { cursor ->
            if (!cursor.moveToFirst()) return null
            val raw = cursor.getString(0)
            return runCatching {
                json.decodeFromString(AuthoritativeRunSnapshot.serializer(), raw)
            }.getOrNull()
        }
    }

    override fun close() {
        db?.close()
        db = null
    }

    private fun queryUserVersion(database: SQLiteDatabase): Int {
        database.rawQuery("PRAGMA user_version", null).use { cursor ->
            return if (cursor.moveToFirst()) cursor.getInt(0) else 0
        }
    }

    private fun countClosedSnapshots(database: SQLiteDatabase): Int {
        val args = arrayOf(
            SessionLifecyclePhase.PREPARING.name,
            SessionLifecyclePhase.RUNNING.name,
            SessionLifecyclePhase.STOPPING.name,
        )
        database.rawQuery(LogSqlSchema.COUNT_CLOSED_SNAPSHOTS_SQL, args).use { cursor ->
            return if (cursor.moveToFirst()) cursor.getInt(0) else 0
        }
    }

    private fun requireDb(): SQLiteDatabase =
        checkNotNull(db) { "AndroidSqliteLogBackend has not been initialized" }

    private fun SQLiteStatement.bindNullableString(index: Int, value: String?) {
        if (value == null) bindNull(index) else bindString(index, value)
    }

    private fun SQLiteStatement.bindNullableLong(index: Int, value: Long?) {
        if (value == null) bindNull(index) else bindLong(index, value)
    }

    private fun Cursor.nullableString(index: Int): String? =
        if (isNull(index)) null else getString(index)

    private fun Cursor.nullableLong(index: Int): Long? =
        if (isNull(index)) null else getLong(index)

    private fun Cursor.nullableInt(index: Int): Int? =
        if (isNull(index)) null else getInt(index)

    private class AndroidSqliteDatabaseInitOps(
        private val database: SQLiteDatabase,
    ) : SqliteDatabaseInitOps {
        override fun enableWriteAheadLogging(): Boolean = database.enableWriteAheadLogging()

        override fun execSQL(sql: String) = database.execSQL(sql)

        override fun executePragmaQuery(pragmaSql: String) {
            database.rawQuery(pragmaSql, null).use { cursor ->
                cursor.moveToFirst()
            }
        }

        override fun queryUserVersion(): Int =
            database.rawQuery("PRAGMA user_version", null).use { cursor ->
                if (cursor.moveToFirst()) cursor.getInt(0) else 0
            }

        override fun beginTransactionNonExclusive() = database.beginTransactionNonExclusive()

        override fun setTransactionSuccessful() = database.setTransactionSuccessful()

        override fun endTransaction() = database.endTransaction()

        override fun close() = database.close()
    }

    internal companion object {
        /**
         * 将 `repeatCount` 规范编码进 `evidence_json`（复用 v2 表结构零迁移破坏）：
         * 有效值（`> 1`）与已有合法 `evidence["repeat_count"]` 取较大值，并覆写脏值（`<=1`/非数字/溢出）。
         */
        internal fun mergeRepeatCountEvidence(
            evidence: Map<String, String>,
            repeatCount: Int?,
        ): Map<String, String> {
            val explicit = repeatCount?.takeIf { it > 1 } ?: return evidence
            val existing = decodeRepeatCountFromEvidence(evidence)
            val effective = if (existing != null) maxOf(explicit, existing) else explicit
            val encoded = effective.toString()
            return if (evidence["repeat_count"] == encoded) {
                evidence
            } else {
                evidence + ("repeat_count" to encoded)
            }
        }

        /** 从 `evidence_json` 解码有效聚合重复次数（仅 `> 1` 有效，非法/溢出安全返回 `null`）。 */
        internal fun decodeRepeatCountFromEvidence(evidence: Map<String, String>): Int? =
            evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }

        /**
         * 打开并配置 SQLite 连接与 v2 表结构；任何阶段失败均确保关闭已打开句柄防泄漏。
         *
         * Android `SQLiteDatabase.execSQL()` 拒绝返回结果行的 PRAGMA（如 `PRAGMA busy_timeout = 5000`
         * 必抛 `SQLiteException` 导致日志库退化为 12KB 空库），因此 WAL 走原生 `enableWriteAheadLogging()`，
         * 其余运行时 PRAGMA 统一经 `rawQuery(...).use { it.moveToFirst() }` 执行。
         */
        fun <T> openAndInitialize(
            opener: () -> T,
            wrap: (T) -> SqliteDatabaseInitOps,
        ): T {
            val raw = opener()
            val ops = wrap(raw)
            try {
                ops.enableWriteAheadLogging()
                ops.executePragmaQuery("PRAGMA synchronous = NORMAL")
                ops.executePragmaQuery("PRAGMA busy_timeout = ${LogSqlSchema.BUSY_TIMEOUT_MS}")

                ops.beginTransactionNonExclusive()
                try {
                    // 始终保证 v1 `run_logs` 存在以兼容旧查询与写入路径
                    LogSqlSchema.ddlStatements.forEach { ops.execSQL(it) }
                    val currentVersion = ops.queryUserVersion()
                    if (currentVersion < LogSqlSchema.SCHEMA_VERSION_V2) {
                        LogSqlSchema.migrationV2Statements.forEach { ops.execSQL(it) }
                        ops.execSQL("PRAGMA user_version = ${LogSqlSchema.SCHEMA_VERSION_V2}")
                    }
                    ops.setTransactionSuccessful()
                } finally {
                    ops.endTransaction()
                }
                return raw
            } catch (t: Throwable) {
                runCatching { ops.close() }
                throw t
            }
        }
    }
}
