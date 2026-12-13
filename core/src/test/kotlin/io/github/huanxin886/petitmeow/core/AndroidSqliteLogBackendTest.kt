package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.AndroidSqliteLogBackend
import io.github.huanxin886.petitmeow.core.logging.LogSqlSchema
import io.github.huanxin886.petitmeow.core.logging.SqliteDatabaseInitOps
import java.io.File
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
}
