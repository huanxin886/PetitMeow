package io.github.huanxin886.petitmeow.core.logging

interface SqliteLogBackend : AutoCloseable {
    fun initializeSchema()
    fun insertBatch(events: List<LogEvent>)
    fun query(filter: LogQueryFilter): List<LogEvent>
    fun pruneOldestBeyond(maxRows: Int): Int
    fun countAll(): Int
}

internal data class BuiltSqlQuery(
    val sql: String,
    val args: List<Any>,
)

/**
 * Shared SQLite WAL DDL, indexes, and parameterized query builder used by both Android and JVM test backends.
 */
internal object LogSqlSchema {
    const val BUSY_TIMEOUT_MS: Int = 5_000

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

    const val INSERT_SQL: String = """
        INSERT INTO run_logs (
            ts_ms, session_id, task_id, module, severity, message,
            capture_ms, cv_gate_ms, infer_ms, action_ms, total_ms,
            config_hash, extra_json
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    """

    const val PRUNE_SQL: String = """
        DELETE FROM run_logs
        WHERE id NOT IN (
            SELECT id FROM run_logs ORDER BY id DESC LIMIT ?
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
}
