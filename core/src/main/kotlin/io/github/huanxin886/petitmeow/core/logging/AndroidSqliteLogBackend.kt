package io.github.huanxin886.petitmeow.core.logging

import android.database.sqlite.SQLiteDatabase
import java.io.File

/**
 * Production Android SQLite backend owned exclusively by `:app` main process.
 * Configures WAL + `synchronous=NORMAL` + `busy_timeout=5000` to prevent lock failures and fsync stalls.
 */
class AndroidSqliteLogBackend(
    private val dbFile: File,
) : SqliteLogBackend {

    private var db: SQLiteDatabase? = null

    override fun initializeSchema() {
        dbFile.parentFile?.mkdirs()
        val opened = SQLiteDatabase.openOrCreateDatabase(dbFile, null)
        opened.enableWriteAheadLogging()
        opened.execSQL("PRAGMA synchronous = NORMAL")
        opened.execSQL("PRAGMA busy_timeout = ${LogSqlSchema.BUSY_TIMEOUT_MS}")
        LogSqlSchema.ddlStatements.forEach { opened.execSQL(it) }
        db = opened
    }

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

    override fun pruneOldestBeyond(maxRows: Int): Int {
        val database = requireDb()
        val before = countAll()
        if (before <= maxRows) return 0
        database.execSQL(LogSqlSchema.PRUNE_SQL, arrayOf(maxRows))
        return (before - countAll()).coerceAtLeast(0)
    }

    override fun countAll(): Int {
        val database = requireDb()
        database.rawQuery("SELECT COUNT(*) FROM run_logs", null).use { cursor ->
            return if (cursor.moveToFirst()) cursor.getInt(0) else 0
        }
    }

    override fun close() {
        db?.close()
        db = null
    }

    private fun requireDb(): SQLiteDatabase =
        checkNotNull(db) { "AndroidSqliteLogBackend has not been initialized" }
}
