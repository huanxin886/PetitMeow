package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AndroidSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.SqliteDatabaseInitOps
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** 验证 [AndroidSqliteLogBackend] 使用 `rawQuery` 执行返回结果行的 PRAGMA 并在失败路径关闭数据库句柄。 */
class AndroidSqliteLogBackendTest {

    private class RecordingInitOps(
        private val initialUserVersion: Int = 0,
        private val failOnPragma: String? = null,
        private val failOnExecContaining: String? = null,
    ) : SqliteDatabaseInitOps {
        val events = mutableListOf<String>()
        val pragmaQueries = mutableListOf<String>()
        val execSqls = mutableListOf<String>()
        var walEnabled = false
        var txStarted = false
        var txSuccessful = false
        var txEnded = false
        var closed = false

        override fun enableWriteAheadLogging(): Boolean {
            walEnabled = true
            events += "wal"
            return true
        }

        override fun execSQL(sql: String) {
            val upper = sql.uppercase()
            // 模拟 Android 16 SQLiteDatabase.execSQL() 拒绝返回结果行的 PRAGMA
            if (upper.contains("PRAGMA BUSY_TIMEOUT") || upper.contains("PRAGMA JOURNAL_MODE")) {
                throw IllegalStateException("Queries can be performed using SQLiteDatabase query or rawQuery methods only")
            }
            if (failOnExecContaining != null && sql.contains(failOnExecContaining)) {
                throw IllegalStateException("Simulated DDL failure: $failOnExecContaining")
            }
            execSqls += sql
            events += "exec:${sql.lineSequence().first().trim()}"
        }

        override fun executePragmaQuery(pragmaSql: String) {
            pragmaQueries += pragmaSql
            events += "pragma:$pragmaSql"
            if (failOnPragma != null && pragmaSql.contains(failOnPragma)) {
                throw IllegalStateException("Simulated pragma failure: $failOnPragma")
            }
        }

        override fun queryUserVersion(): Int {
            events += "query_user_version"
            return initialUserVersion
        }

        override fun beginTransactionNonExclusive() {
            txStarted = true
            events += "begin_tx"
        }

        override fun setTransactionSuccessful() {
            txSuccessful = true
            events += "tx_success"
        }

        override fun endTransaction() {
            txEnded = true
            events += "end_tx"
        }

        override fun close() {
            closed = true
            events += "close"
        }
    }

    @Test
    fun `fresh initialization runs wal and pragmas via rawQuery then migrates schema to v2`() {
        val ops = RecordingInitOps(initialUserVersion = 0)

        val token = AndroidSqliteLogBackend.openAndInitialize(
            opener = { "db-handle" },
            wrap = { ops },
        )

        assertEquals("db-handle", token)
        assertTrue(ops.walEnabled)
        assertEquals(
            listOf(
                "PRAGMA synchronous = NORMAL",
                "PRAGMA busy_timeout = ${LogSqlSchema.BUSY_TIMEOUT_MS}",
            ),
            ops.pragmaQueries,
        )
        assertFalse(
            "不得通过 execSQL 执行 busy_timeout/synchronous/journal_mode PRAGMA",
            ops.execSqls.any { sql ->
                val upper = sql.uppercase()
                upper.contains("PRAGMA BUSY_TIMEOUT") ||
                    upper.contains("PRAGMA SYNCHRONOUS") ||
                    upper.contains("PRAGMA JOURNAL_MODE")
            },
        )
        assertTrue(ops.execSqls.any { it.contains("CREATE TABLE IF NOT EXISTS run_logs") })
        assertTrue(ops.execSqls.any { it.contains("CREATE TABLE IF NOT EXISTS structured_events") })
        assertTrue(ops.execSqls.any { it.contains("CREATE TABLE IF NOT EXISTS session_snapshots") })
        assertTrue(ops.execSqls.contains("PRAGMA user_version = ${LogSqlSchema.SCHEMA_VERSION_V2}"))
        assertTrue(ops.txStarted && ops.txSuccessful && ops.txEnded)
        assertFalse("初始化成功后不得关闭已打开句柄", ops.closed)
    }

    @Test
    fun `already migrated v2 database skips v2 migration statements`() {
        val ops = RecordingInitOps(initialUserVersion = LogSqlSchema.SCHEMA_VERSION_V2)

        AndroidSqliteLogBackend.openAndInitialize(
            opener = { "db-v2" },
            wrap = { ops },
        )

        assertTrue(ops.execSqls.any { it.contains("CREATE TABLE IF NOT EXISTS run_logs") })
        assertFalse(ops.execSqls.any { it.contains("CREATE TABLE IF NOT EXISTS structured_events") })
        assertFalse(ops.execSqls.contains("PRAGMA user_version = ${LogSqlSchema.SCHEMA_VERSION_V2}"))
        assertFalse(ops.closed)
    }

    @Test
    fun `pragma failure closes opened database handle to prevent leak`() {
        val ops = RecordingInitOps(failOnPragma = "busy_timeout")

        val result = runCatching {
            AndroidSqliteLogBackend.openAndInitialize(
                opener = { "db-leak-check" },
                wrap = { ops },
            )
        }

        assertTrue(result.isFailure)
        assertFalse(ops.txStarted)
        assertTrue("PRAGMA 失败路径必须关闭已打开句柄", ops.closed)
    }

    @Test
    fun `ddl failure ends transaction without success and closes opened handle`() {
        val ops = RecordingInitOps(failOnExecContaining = "structured_events")

        val result = runCatching {
            AndroidSqliteLogBackend.openAndInitialize(
                opener = { "db-ddl-fail" },
                wrap = { ops },
            )
        }

        assertTrue(result.isFailure)
        assertTrue(ops.txStarted)
        assertFalse(ops.txSuccessful)
        assertTrue(ops.txEnded)
        assertTrue("DDL 失败路径必须在 endTransaction 后关闭句柄", ops.closed)
        assertTrue(ops.events.indexOf("end_tx") < ops.events.indexOf("close"))
    }

    @Test
    fun `source contract ensures AndroidSqliteLogBackend executes runtime pragmas via rawQuery`() {
        val candidates = listOf(
            File("src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
            File("core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
            File("../core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
        )
        val sourceFile = candidates.firstOrNull { it.isFile }
            ?: error("AndroidSqliteLogBackend.kt not found from cwd=${File(".").absolutePath}")
        val source = sourceFile.readText()

        assertTrue(source.contains("database.rawQuery(pragmaSql, null).use"))
        assertTrue(source.contains("cursor.moveToFirst()"))
        assertFalse(source.contains("""execSQL("PRAGMA busy_timeout"""))
        assertFalse(source.contains("""execSQL("PRAGMA synchronous"""))
        assertFalse(source.contains("""execSQL("PRAGMA journal_mode"""))
    }

    @Test
    fun `checkpointWalTruncate returns false without opening database when uninitialized`() {
        val dir = Files.createTempDirectory("android-sqlite-wal-unopened").toFile()
        try {
            val dbFile = File(dir, "petit_runs_unopened.db")
            val backend = AndroidSqliteLogBackend(dbFile)
            assertFalse(backend.checkpointWalTruncate())
            assertFalse("未初始化后端执行 checkpointWalTruncate 不得反向创建数据库文件", dbFile.exists())
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `source contract ensures wal_checkpoint uses rawQuery and prune uses compileStatement executeUpdateDelete`() {
        val candidates = listOf(
            File("src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
            File("core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
            File("../core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/AndroidSqliteLogBackend.kt"),
        )
        val sourceFile = candidates.firstOrNull { it.isFile }
            ?: error("AndroidSqliteLogBackend.kt not found from cwd=${File(".").absolutePath}")
        val source = sourceFile.readText()

        assertTrue(source.contains("""database.rawQuery("PRAGMA wal_checkpoint(TRUNCATE)", null).use"""))
        assertTrue(source.contains("cursor.moveToFirst() && cursor.getInt(0) == 0"))
        assertTrue(source.contains("if (!database.isOpen) return false"))
        assertFalse(
            "严禁通过 execSQL 执行 wal_checkpoint PRAGMA",
            Regex("""execSQL\s*\(\s*"[^"]*wal_checkpoint""", RegexOption.IGNORE_CASE).containsMatchIn(source),
        )

        // 裁剪路径必须改用 compileStatement + executeUpdateDelete，消除删除后第 2 次 COUNT(*)
        assertTrue(source.contains("database.compileStatement(LogSqlSchema.PRUNE_SQL).use"))
        assertTrue(source.contains("database.compileStatement(LogSqlSchema.PRUNE_STRUCTURED_SQL).use"))
        assertTrue(source.contains("database.compileStatement(LogSqlSchema.PRUNE_CLOSED_SNAPSHOTS_SQL).use"))
        assertTrue(source.contains("stmt.executeUpdateDelete()"))
        assertFalse(source.contains("execSQL(LogSqlSchema.PRUNE_SQL"))
        assertFalse(source.contains("execSQL(LogSqlSchema.PRUNE_STRUCTURED_SQL"))
        assertTrue(source.contains("stmt.bindString(1, SessionLifecyclePhase.PREPARING.name)"))
        assertTrue(source.contains("stmt.bindString(2, SessionLifecyclePhase.RUNNING.name)"))
        assertTrue(source.contains("stmt.bindString(3, SessionLifecyclePhase.STOPPING.name)"))
        assertTrue(source.contains("stmt.bindString(4, SessionLifecyclePhase.PREPARING.name)"))
        assertTrue(source.contains("stmt.bindString(5, SessionLifecyclePhase.RUNNING.name)"))
        assertTrue(source.contains("stmt.bindString(6, SessionLifecyclePhase.STOPPING.name)"))
        assertTrue(source.contains("stmt.bindLong(7, safeMaxRows.toLong())"))
    }

    @Test
    fun `closed snapshot prune sql and default backend methods preserve v2 schema and exclude unclosed phases`() {
        assertEquals("新增裁剪 SQL 不得升级 SCHEMA_VERSION_V2", 2, LogSqlSchema.SCHEMA_VERSION_V2)

        val countSql = LogSqlSchema.COUNT_CLOSED_SNAPSHOTS_SQL
        assertTrue(countSql.contains("SELECT COUNT(*) FROM session_snapshots"))
        assertTrue(countSql.contains("WHERE session_phase NOT IN (?, ?, ?)"))
        assertEquals(3, countSql.count { it == '?' })

        val pruneSql = LogSqlSchema.PRUNE_CLOSED_SNAPSHOTS_SQL
        assertTrue(pruneSql.contains("DELETE FROM session_snapshots"))
        assertEquals(
            "内外层查询均须排除活跃态 PREPARING/RUNNING/STOPPING",
            2,
            Regex("""WHERE\s+session_phase\s+NOT\s+IN\s*\(\?,\s*\?,\s*\?\)""").findAll(pruneSql).count(),
        )
        assertTrue(pruneSql.contains("ORDER BY updated_at_ms DESC, snapshot_revision DESC, snapshot_key DESC"))
        assertTrue(pruneSql.contains("LIMIT ?"))
        assertEquals(7, pruneSql.count { it == '?' })

        // 验证 StructuredSqliteLogBackend 新增默认方法不破坏既有测试桩
        val legacyStub = object : StructuredSqliteLogBackend {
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
            override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) = Unit
            override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
            override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? = null
            override fun close() = Unit
        }
        assertEquals(0, legacyStub.pruneClosedSnapshotsBeyond(100))
        assertFalse(legacyStub.checkpointWalTruncate())
    }
}
