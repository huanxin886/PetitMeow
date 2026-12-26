package io.github.huanxin886.petitmeow.core.logging

import java.time.Instant

interface SqliteLogBackend : AutoCloseable {
    fun initializeSchema()
    fun insertBatch(events: List<LogEvent>)
    fun query(filter: LogQueryFilter): List<LogEvent>
    fun pruneOldestBeyond(maxRows: Int): Int
    fun countAll(): Int
}

/** 结构化 v2 事件查询条件；各维度可选，允许 `executionId = null` 仅按 `appSessionId` 查询授权/启动诊断。 */
data class StructuredEventFilter(
    val appSessionId: String? = null,
    val executionId: String? = null,
    val taskInstanceId: String? = null,
    val stage: String? = null,
    val errorCode: String? = null,
    val onlyCritical: Boolean = false,
    val fromEpochMs: Long? = null,
    val toEpochMs: Long? = null,
    val limit: Int = 1_000,
    val offset: Int = 0,
)

/**
 * SQLite v2 扩展后端（支持 `petit_runs.db` 从 v1 幂等迁移至 v2、按 `event_id` 幂等落库与会话快照持久化）。
 * 保持 [SqliteLogBackend] 原契约不变，旧版测试桩或 v1 后端无需改动即可编译运行。
 */
interface StructuredSqliteLogBackend : SqliteLogBackend {
    fun schemaVersion(): Int
    fun insertStructuredBatch(events: List<StructuredLogEvent>)
    fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent>
    fun pruneStructuredBeyond(maxRows: Int): Int
    fun countStructured(): Int
    fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot)
    fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot>
    fun queryLatestSnapshot(executionId: String? = null, onlyFailed: Boolean = false): AuthoritativeRunSnapshot?

    /** 裁剪已闭合会话快照，仅保留最新 [maxClosedRows] 条，绝不删除活跃态（PREPARING/RUNNING/STOPPING）快照。 */
    fun pruneClosedSnapshotsBeyond(maxClosedRows: Int): Int = 0

    /** 空闲阶段执行 `PRAGMA wal_checkpoint(TRUNCATE)` 截断 WAL 文件；未开库或被忙锁阻塞时返回 `false`。 */
    fun checkpointWalTruncate(): Boolean = false
}

internal data class BuiltSqlQuery(
    val sql: String,
    val args: List<Any>,
)

/**
 * 共享 SQLite WAL DDL、版本迁移语句与参数化查询构造器（Android 与 JVM 单测共用）。
 */
internal object LogSqlSchema {
    const val BUSY_TIMEOUT_MS: Int = 5_000
    const val SCHEMA_VERSION_V1: Int = 1
    const val SCHEMA_VERSION_V2: Int = 2

    val ddlStatements: List<String> = listOf(
        """
        CREATE TABLE IF NOT EXISTS run_logs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            ts_ms INTEGER NOT NULL,
            session_id TEXT NOT NULL,
            task_id TEXT NOT NULL,
            module TEXT NOT NULL,
            severity INTEGER NOT NULL,
            message TEXT NOT NULL,
            capture_ms REAL NOT NULL,
            cv_gate_ms REAL NOT NULL,
            infer_ms REAL NOT NULL,
            action_ms REAL NOT NULL,
            total_ms REAL NOT NULL,
            config_hash TEXT NOT NULL,
            extra_json TEXT NOT NULL
        )
        """.trimIndent(),
        "CREATE INDEX IF NOT EXISTS idx_logs_session_ts ON run_logs(session_id, ts_ms DESC)",
        "CREATE INDEX IF NOT EXISTS idx_logs_severity_ts ON run_logs(severity, ts_ms DESC)",
        "CREATE INDEX IF NOT EXISTS idx_logs_module_ts ON run_logs(module, ts_ms DESC)",
        "CREATE INDEX IF NOT EXISTS idx_logs_total_ms ON run_logs(total_ms DESC)",
    )

    /** v1 -> v2 幂等迁移语句：不改写旧 `run_logs` 表结构，新增结构化事件与会话快照表以兼容历史 `petit_runs.db`。 */
    val migrationV2Statements: List<String> = listOf(
        """
        CREATE TABLE IF NOT EXISTS structured_events (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            event_id TEXT NOT NULL UNIQUE,
            schema_version INTEGER NOT NULL,
            app_session_id TEXT NOT NULL,
            attempt_id TEXT,
            execution_id TEXT,
            task_instance_id TEXT,
            task_attempt INTEGER,
            step_id TEXT,
            seq INTEGER,
            source TEXT NOT NULL,
            source_seq INTEGER,
            wall_time TEXT NOT NULL,
            wall_time_ms INTEGER,
            elapsed_ms INTEGER,
            duration_ms INTEGER,
            stage TEXT NOT NULL,
            event TEXT NOT NULL,
            outcome TEXT,
            error_code TEXT,
            cause_event_id TEXT,
            display_id INTEGER,
            display_generation INTEGER,
            frame_id INTEGER,
            config_hash TEXT,
            evidence_json TEXT NOT NULL,
            retry_count INTEGER,
            next_action TEXT,
            critical INTEGER NOT NULL DEFAULT 0,
            late INTEGER NOT NULL DEFAULT 0
        )
        """.trimIndent(),
        "CREATE INDEX IF NOT EXISTS idx_struct_app_seq ON structured_events(app_session_id, seq ASC, id ASC)",
        "CREATE INDEX IF NOT EXISTS idx_struct_exec_seq ON structured_events(execution_id, seq ASC, id ASC)",
        "CREATE INDEX IF NOT EXISTS idx_struct_error_ts ON structured_events(error_code, wall_time_ms DESC)",
        "CREATE INDEX IF NOT EXISTS idx_struct_critical ON structured_events(critical, id DESC)",
        """
        CREATE TABLE IF NOT EXISTS session_snapshots (
            snapshot_key TEXT PRIMARY KEY,
            app_session_id TEXT NOT NULL,
            execution_id TEXT,
            session_phase TEXT NOT NULL,
            session_outcome TEXT NOT NULL,
            snapshot_revision INTEGER NOT NULL,
            updated_at_ms INTEGER NOT NULL,
            snapshot_json TEXT NOT NULL
        )
        """.trimIndent(),
        "CREATE INDEX IF NOT EXISTS idx_snapshots_phase_ts ON session_snapshots(session_phase, updated_at_ms DESC)",
        "CREATE INDEX IF NOT EXISTS idx_snapshots_exec ON session_snapshots(execution_id)",
    )

    const val INSERT_SQL: String = """
        INSERT INTO run_logs (
            ts_ms, session_id, task_id, module, severity, message,
            capture_ms, cv_gate_ms, infer_ms, action_ms, total_ms,
            config_hash, extra_json
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    """

    /** 按 `event_id` 幂等写入，重复投递自动忽略而非报错或重复计数。 */
    const val INSERT_STRUCTURED_SQL: String = """
        INSERT OR IGNORE INTO structured_events (
            event_id, schema_version, app_session_id, attempt_id, execution_id,
            task_instance_id, task_attempt, step_id, seq, source, source_seq,
            wall_time, wall_time_ms, elapsed_ms, duration_ms, stage, event,
            outcome, error_code, cause_event_id, display_id, display_generation,
            frame_id, config_hash, evidence_json, retry_count, next_action,
            critical, late
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    """

    const val UPSERT_SNAPSHOT_SQL: String = """
        INSERT INTO session_snapshots (
            snapshot_key, app_session_id, execution_id, session_phase,
            session_outcome, snapshot_revision, updated_at_ms, snapshot_json
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(snapshot_key) DO UPDATE SET
            app_session_id = excluded.app_session_id,
            execution_id = excluded.execution_id,
            session_phase = excluded.session_phase,
            session_outcome = excluded.session_outcome,
            snapshot_revision = excluded.snapshot_revision,
            updated_at_ms = excluded.updated_at_ms,
            snapshot_json = excluded.snapshot_json
        WHERE excluded.snapshot_revision >= session_snapshots.snapshot_revision
    """

    const val PRUNE_SQL: String = """
        DELETE FROM run_logs
        WHERE id NOT IN (
            SELECT id FROM run_logs ORDER BY id DESC LIMIT ?
        )
    """

    /** 淘汰结构化事件时优先保留 `critical = 1` 的终态/首因/停止事件，优先淘汰普通采样记录。 */
    const val PRUNE_STRUCTURED_SQL: String = """
        DELETE FROM structured_events
        WHERE id NOT IN (
            SELECT id FROM structured_events ORDER BY critical DESC, id DESC LIMIT ?
        )
    """

    /** 统计已闭合会话快照数量（排除 PREPARING/RUNNING/STOPPING 活跃态），供裁剪前置只读短路。 */
    const val COUNT_CLOSED_SNAPSHOTS_SQL: String = """
        SELECT COUNT(*) FROM session_snapshots
        WHERE session_phase NOT IN (?, ?, ?)
    """

    /**
     * 裁剪已闭合会话快照，仅保留最新 N 条（按 updated_at_ms / snapshot_revision / snapshot_key 降序），
     * 绝不删除 PREPARING/RUNNING/STOPPING 活跃快照；内外层均过滤活跃态以避免活跃行挤占保留名额，复用既有索引且不升表结构版本。
     */
    const val PRUNE_CLOSED_SNAPSHOTS_SQL: String = """
        DELETE FROM session_snapshots
        WHERE session_phase NOT IN (?, ?, ?)
          AND snapshot_key NOT IN (
              SELECT snapshot_key FROM session_snapshots
              WHERE session_phase NOT IN (?, ?, ?)
              ORDER BY updated_at_ms DESC, snapshot_revision DESC, snapshot_key DESC
              LIMIT ?
          )
    """

    fun buildSelect(filter: LogQueryFilter): BuiltSqlQuery {
        val clauses = mutableListOf<String>()
        val args = mutableListOf<Any>()

        clauses += "severity >= ?"
        args += filter.minLevel.severity

        filter.sessionId?.takeIf { it.isNotBlank() }?.let {
            clauses += "session_id = ?"
            args += it
        }
        filter.taskId?.takeIf { it.isNotBlank() }?.let {
            clauses += "task_id = ?"
            args += it
        }
        if (filter.modules.isNotEmpty()) {
            val placeholders = filter.modules.joinToString(",") { "?" }
            clauses += "module IN ($placeholders)"
            args.addAll(filter.modules)
        }
        filter.keyword?.takeIf { it.isNotBlank() }?.let { kw ->
            clauses += "message LIKE ?"
            args += "%$kw%"
        }
        filter.minTotalFrameMs?.let { minMs ->
            clauses += "total_ms >= ?"
            args += minMs
        }
        filter.fromEpochMs?.let { from ->
            clauses += "ts_ms >= ?"
            args += from
        }
        filter.toEpochMs?.let { to ->
            clauses += "ts_ms <= ?"
            args += to
        }

        val whereSql = if (clauses.isEmpty()) "" else "WHERE " + clauses.joinToString(" AND ")
        val safeLimit = filter.limit.coerceIn(1, 5_000)
        val safeOffset = filter.offset.coerceAtLeast(0)
        args += safeLimit
        args += safeOffset

        val sql = """
            SELECT id, ts_ms, session_id, task_id, module, severity, message,
                   capture_ms, cv_gate_ms, infer_ms, action_ms, config_hash, extra_json
            FROM run_logs
            $whereSql
            ORDER BY ts_ms ASC, id ASC
            LIMIT ? OFFSET ?
        """.trimIndent()
        return BuiltSqlQuery(sql = sql, args = args)
    }

    fun buildStructuredSelect(filter: StructuredEventFilter): BuiltSqlQuery {
        val clauses = mutableListOf<String>()
        val args = mutableListOf<Any>()

        filter.appSessionId?.takeIf { it.isNotBlank() }?.let {
            clauses += "app_session_id = ?"
            args += it
        }
        filter.executionId?.takeIf { it.isNotBlank() }?.let {
            clauses += "execution_id = ?"
            args += it
        }
        filter.taskInstanceId?.takeIf { it.isNotBlank() }?.let {
            clauses += "task_instance_id = ?"
            args += it
        }
        filter.stage?.takeIf { it.isNotBlank() }?.let {
            clauses += "stage = ?"
            args += it
        }
        filter.errorCode?.takeIf { it.isNotBlank() }?.let {
            clauses += "error_code = ?"
            args += it
        }
        if (filter.onlyCritical) {
            clauses += "critical = 1"
        }
        filter.fromEpochMs?.let { from ->
            clauses += "wall_time_ms >= ?"
            args += from
        }
        filter.toEpochMs?.let { to ->
            clauses += "wall_time_ms <= ?"
            args += to
        }

        val whereSql = if (clauses.isEmpty()) "" else "WHERE " + clauses.joinToString(" AND ")
        val safeLimit = filter.limit.coerceIn(1, 5_000)
        val safeOffset = filter.offset.coerceAtLeast(0)
        args += safeLimit
        args += safeOffset

        val sql = """
            SELECT event_id, schema_version, app_session_id, attempt_id, execution_id,
                   task_instance_id, task_attempt, step_id, seq, source, source_seq,
                   wall_time, wall_time_ms, elapsed_ms, duration_ms, stage, event,
                   outcome, error_code, cause_event_id, display_id, display_generation,
                   frame_id, config_hash, evidence_json, retry_count, next_action,
                   critical, late
            FROM structured_events
            $whereSql
            ORDER BY COALESCE(seq, id) ASC, id ASC
            LIMIT ? OFFSET ?
        """.trimIndent()
        return BuiltSqlQuery(sql = sql, args = args)
    }

    /**
     * 将旧版 `petit_runs.db`（v1 `run_logs` 表）行安全投影为 `schemaVersion = 1` 的 [StructuredLogEvent]。
     * 缺失的 v2 字段严格记为 `null` 或 `unknown`，绝不补写 `0` 或从文本反推成功。
     */
    fun legacyLogEventToStructured(legacy: LogEvent): StructuredLogEvent {
        val evidence = linkedMapOf<String, String>()
        if (legacy.message.isNotBlank()) {
            evidence["legacyMessage"] = ObservabilityRedactor.redactText(legacy.message)
        }
        if (legacy.taskId.isNotBlank()) {
            evidence["legacyTaskId"] = legacy.taskId
        }
        return StructuredLogEvent(
            schemaVersion = LEGACY_SCHEMA_VERSION,
            appSessionId = OBSERVABILITY_UNKNOWN,
            attemptId = null,
            executionId = legacy.sessionId.takeIf { it.isNotBlank() },
            taskInstanceId = null,
            taskAttempt = null,
            stepId = null,
            eventId = "legacy-v1-${legacy.id}-${legacy.timestampEpochMs}",
            seq = legacy.id.takeIf { it > 0L },
            source = legacy.module.ifBlank { OBSERVABILITY_UNKNOWN },
            sourceSeq = null,
            wallTime = Instant.ofEpochMilli(legacy.timestampEpochMs).toString(),
            wallTimeEpochMs = legacy.timestampEpochMs,
            elapsedMs = null,
            durationMs = null,
            stage = legacy.module.ifBlank { OBSERVABILITY_UNKNOWN },
            event = "legacy_log",
            outcome = EventOutcome.UNKNOWN,
            errorCode = null,
            causeEventId = null,
            displayId = null,
            displayGeneration = null,
            frameId = null,
            configHash = legacy.configHash.takeIf { it.isNotBlank() },
            evidence = evidence,
            retryCount = null,
            nextAction = null,
            critical = legacy.level.severity >= LogLevel.ERROR.severity,
            late = false,
        )
    }
}
