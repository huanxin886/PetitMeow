package com.aliothmoon.maafw.log

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import kotlin.io.path.createTempDirectory

class LogExportCollectorTest {

    private lateinit var base: File

    /** 固定「现在」：用真实时钟的话跨天跑测试会飘 */
    private val now = 1_800_000_000_000L
    private val day = 24L * 60 * 60 * 1000

    @Before
    fun setUp() {
        base = createTempDirectory("log-export").toFile()
    }

    @After
    fun tearDown() {
        base.deleteRecursively()
    }

    private fun write(path: String, ageDays: Long = 0): File =
        File(base, path).apply {
            parentFile?.mkdirs()
            writeText("x")
            setLastModified(now - ageDays * day)
        }

    private fun collect(): List<String> =
        LogExportCollector.collect(listOf(File(base, "log"), File(base, "debug")), now)
            .map { it.relativeTo(base).invariantSeparatorsPath }

    /** 这几份自己就有大小或份数上限，不必再按时间筛 */
    @Test
    fun `capped files are collected no matter how old`() {
        write("log/app.log", ageDays = 400)
        write("log/maa.log", ageDays = 90)
        write("log/schedule-trigger.log", ageDays = 30)
        write("debug/root_launch_debug.log", ageDays = 60)

        assertEquals(4, collect().size)
    }

    /** 按次堆文件的目录只留近 7 天，否则一年后的导出包会有上千个文件 */
    @Test
    fun `rolling dirs drop anything past the window`() {
        write("log/run/run_a.jsonl", ageDays = 1)
        write("log/run/run_b.jsonl", ageDays = 30)
        write("log/crash/crash_a.txt", ageDays = 2)
        write("log/crash/crash_b.txt", ageDays = 8)
        write("log/focus/focus_0.png", ageDays = 100)
        write("log/manual/manual_b.png", ageDays = 8)
        write("debug/logcat/app/logcat_a.log", ageDays = 3)
        write("debug/logcat/app/logcat_b.log", ageDays = 9)

        val kept = collect()
        assertTrue("log/run/run_a.jsonl" in kept)
        assertTrue("log/crash/crash_a.txt" in kept)
        assertTrue("debug/logcat/app/logcat_a.log" in kept)
        assertFalse("log/run/run_b.jsonl" in kept)
        assertFalse("log/crash/crash_b.txt" in kept)
        assertFalse("log/focus/focus_0.png" in kept)
        assertFalse("log/manual/manual_b.png" in kept)
        assertFalse("debug/logcat/app/logcat_b.log" in kept)
    }

    /** 上一次的 zip 再打进来，导一次体积翻一倍 */
    @Test
    fun `previous exports are never packed again`() {
        write("log/export/maafw_logs_old.zip")
        write("log/app.log")

        assertEquals(listOf("log/app.log"), collect())
    }

    @Test
    fun `a missing root is not an error`() {
        write("log/app.log")

        // debug/ 压根没建过：没开过特权进程的设备就是这样
        assertEquals(listOf("log/app.log"), collect())
    }

    private fun collectPi(vararg include: String): List<String> =
        LogExportCollector.collect(emptyList(), now, LogExportCollector.PiLogs(File(base, "pi"), include.toList()))
            .map { it.relativeTo(base).invariantSeparatorsPath }

    /** agent 自己的日志：默认按 MaaFramework 的 debug/ 约定收，截图、录制这类非日志文件不带 */
    @Test
    fun `agent logs under the pi root are picked by glob`() {
        write("pi/debug/go-service.log")
        write("pi/debug/cpp-algo/debug/maafw.log")
        write("pi/debug/cpp-algo/debug/maafw.bak.2026.09.29-04.38.30.303.log")
        write("pi/debug/vision/draw_0.png")
        write("pi/debug/record/rec.jsonl")
        write("pi/resource/pipeline/a.json")

        assertEquals(
            setOf(
                "pi/debug/go-service.log",
                "pi/debug/cpp-algo/debug/maafw.log",
                "pi/debug/cpp-algo/debug/maafw.bak.2026.09.29-04.38.30.303.log",
            ),
            collectPi("debug/**/*.log").toSet(),
        )
    }

    /** 外壳管不了 agent 日志的轮转，一律只收近 7 天 */
    @Test
    fun `agent logs past the window are dropped`() {
        write("pi/debug/new.log", ageDays = 1)
        write("pi/debug/old.log", ageDays = 30)

        assertEquals(listOf("pi/debug/new.log"), collectPi("debug/**/*.log"))
    }

    @Test
    fun `an empty include or a missing pi root exports nothing from it`() {
        write("pi/debug/go-service.log")

        assertEquals(emptyList<String>(), collectPi())
        base.resolve("pi").deleteRecursively()
        assertEquals(emptyList<String>(), collectPi("debug/**/*.log"))
    }

    /** 必带的只有外壳自己有上限的那几份；agent 的日志不必带，它的轮转备份排最后 */
    @Test
    fun `unbounded files are budgeted newest first across dirs`() {
        val files = listOf(
            write("log/app.log"),
            write("log/maafw.log"),
            write("log/maafw.bak.2026.10.08-10.34.10.978.log", ageDays = 3),
            write("log/maafw.bak.2026.10.08-10.43.35.511.log", ageDays = 2),
            write("log/maafw.bak.2026.10.01-08.00.00.000.log.gz", ageDays = 4),
            write("pi/debug/maafw.log", ageDays = 1),
            write("pi/debug/maafw.bak.2026.10.07-16.39.02.842.log", ageDays = 1),
            write("pi/debug/go-service.log", ageDays = 6),
            write("log/on_error/a.png", ageDays = 1),
            write("log/on_error/b.png"),
            write("log/focus/c.jpg", ageDays = 5),
            write("log/run/run_a.jsonl", ageDays = 6),
        )

        val plan = LogExportCollector.plan(files, File(base, "pi"))
        fun List<File>.names() = map { it.relativeTo(base).invariantSeparatorsPath }

        val backups = listOf(
            "log/maafw.bak.2026.10.08-10.43.35.511.log",
            "log/maafw.bak.2026.10.08-10.34.10.978.log",
            "log/maafw.bak.2026.10.01-08.00.00.000.log.gz",
        )
        assertEquals(listOf("log/app.log", "log/maafw.log"), plan.required.names())
        assertEquals(listOf("pi/debug/maafw.log", "log/run/run_a.jsonl", "pi/debug/go-service.log"), plan.texts.names())
        assertEquals(backups, plan.shellBackups.names())
        assertEquals(listOf("log/on_error/b.png", "log/on_error/a.png"), plan.errorShots.names())
        assertEquals(
            listOf(
                "log/on_error/b.png",
                "pi/debug/maafw.log",
                backups[0],
                "log/focus/c.jpg",
                "log/run/run_a.jsonl",
                "log/on_error/a.png",
                backups[1],
                "pi/debug/go-service.log",
                backups[2],
                "pi/debug/maafw.bak.2026.10.07-16.39.02.842.log",
            ),
            plan.optional.names(),
        )
    }

    @Test
    fun `nested include prefixes list a file once`() {
        write("pi/debug/go-service.log")
        write("pi/debug/cpp-algo/maafw.log")
        write("pi/resource/notes.log")

        val found = LogExportCollector.piLogFiles(
            LogExportCollector.PiLogs(File(base, "pi"), listOf("debug/**/*.log", "debug/cpp-algo/*.log")),
        ).map { it.relativeTo(base).invariantSeparatorsPath }.toList()

        assertEquals(listOf("pi/debug/cpp-algo/maafw.log", "pi/debug/go-service.log"), found.sorted())
    }

    @Test
    fun `glob keeps star and question mark inside one directory`() {
        val star = LogExportCollector.globToRegex("logs/*.log")
        assertTrue(star.matches("logs/a.log"))
        assertFalse(star.matches("logs/sub/a.log"))

        assertTrue(LogExportCollector.globToRegex("logs/**").matches("logs/sub/a.log"))

        val question = LogExportCollector.globToRegex("a?.log")
        assertTrue(question.matches("ab.log"))
        assertFalse(question.matches("a/.log"))

        // 点号按字面量匹配
        assertFalse(LogExportCollector.globToRegex("a.log").matches("aXlog"))
    }

    @Test
    fun `collector stays strictly read-only and skips hidden transient directories inside log root`() {
        write("log/maafw.log")
        write("log/.run-results/r1.json")
        write("log/.rotate_staging/tmp.log")

        val beforeEntries = File(base, "log").walkTopDown().map { it.invariantSeparatorsPath }.sorted().toList()
        val kept = collect()
        val afterEntries = File(base, "log").walkTopDown().map { it.invariantSeparatorsPath }.sorted().toList()

        assertEquals(listOf("log/maafw.log"), kept)
        assertEquals("Collector must never create or delete directories/files inside maafw.log dir (#631)", beforeEntries, afterEntries)
    }

    @Test
    fun `half-written framework temp files are never packed and on_error respects rolling window`() {
        write("log/maafw.log")
        write("log/maafw.bak.2026.12.16-10.00.00.000.log.tmp")
        write("log/maafw.bak.2026.12.16-10.00.00.000.log.gz.2026.12.16-10.00.05.000.tmp")
        write("log/maafw.bak.2026.12.16-09.00.00.000.log.gz")
        write("log/on_error/shot_new.png", ageDays = 1)
        write("log/on_error/shot_old.png", ageDays = 8)

        val kept = collect().toSet()
        assertEquals(
            setOf("log/maafw.log", "log/maafw.bak.2026.12.16-09.00.00.000.log.gz", "log/on_error/shot_new.png"),
            kept,
        )
    }

    @Test
    fun `plan separates errorShots and budgets non-maafw agent logs`() {
        val files = listOf(
            write("log/maafw.log"),
            write("pi/debug/maafw.log"),
            write("pi/debug/go-service.log", ageDays = 2),
            write("log/on_error/a.png", ageDays = 2),
            write("log/on_error/b.png", ageDays = 0),
        )
        val plan = LogExportCollector.plan(files, File(base, "pi"))
        fun List<File>.names() = map { it.relativeTo(base).invariantSeparatorsPath }

        assertEquals(listOf("log/maafw.log"), plan.required.names())
        assertEquals(listOf("pi/debug/maafw.log", "pi/debug/go-service.log"), plan.texts.names())
        assertEquals(listOf("log/on_error/b.png", "log/on_error/a.png"), plan.errorShots.names())
        assertTrue("pi/debug/go-service.log" in plan.optional.names())
    }

    @Test
    fun `v6 compressed backups match uncompressed globs and tmp files are excluded`() {
        write("log/maafw.log")
        write("log/maafw.bak.2026.10.08-10.34.10.978.log.gz", ageDays = 1)
        write("log/maafw.bak.2026.10.08-10.35.00.000.log.gz.tmp")
        write("pi/debug/maafw.log")
        write("pi/debug/maafw.bak.2026.10.08-10.34.10.978.log.gz", ageDays = 1)
        write("pi/debug/maafw.bak.2026.10.08-10.35.00.000.log.tmp")

        val ownKept = collect()
        assertEquals(
            setOf("log/maafw.log", "log/maafw.bak.2026.10.08-10.34.10.978.log.gz"),
            ownKept.toSet(),
        )

        val piKept = collectPi("debug/**/*.log")
        assertEquals(
            setOf("pi/debug/maafw.log", "pi/debug/maafw.bak.2026.10.08-10.34.10.978.log.gz"),
            piKept.toSet(),
        )

        val windowed = LogExportCollector.collectTimeWindowedFrameworkLogs(
            roots = listOf(File(base, "log")),
            piLogs = LogExportCollector.PiLogs(File(base, "pi"), listOf("debug/**/*.log")),
        ).map { it.relativeTo(base).invariantSeparatorsPath }.toSet()
        assertEquals(
            setOf(
                "log/maafw.log",
                "log/maafw.bak.2026.10.08-10.34.10.978.log.gz",
                "pi/debug/maafw.log",
                "pi/debug/maafw.bak.2026.10.08-10.34.10.978.log.gz",
            ),
            windowed,
        )

        val plan = LogExportCollector.plan(
            listOf(
                File(base, "log/maafw.log"),
                File(base, "log/maafw.bak.2026.10.08-10.34.10.978.log.gz"),
            ),
        )
        assertEquals(listOf("log/maafw.log"), plan.required.map { it.relativeTo(base).invariantSeparatorsPath })
        assertEquals(
            listOf("log/maafw.bak.2026.10.08-10.34.10.978.log.gz"),
            plan.optional.map { it.relativeTo(base).invariantSeparatorsPath },
        )
    }

    @Test
    fun `collectEvidenceScreenshots excludes stale prior-run on_error shots when scoped by runId`() {
        val runStartMs = 1_798_120_663_921L
        val runEndMs = 1_798_120_666_824L
        val stalePriorRun = File(base, "log/on_error/2026.12.24-21.57.12.757_PetitAutoCooking.jpg").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(0x01))
            setLastModified(runStartMs - 31_164L)
        }
        val inRunShot = File(base, "log/on_error/2026.12.24-21.57.46.700_PetitAutoCooking.jpg").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(0x02))
            setLastModified(runStartMs + 2_779L)
        }
        val postFlushShot = File(base, "log/on_error/2026.12.24-21.57.50.000_PetitAutoCooking.jpg").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(0x03))
            setLastModified(runEndMs + 3_176L)
        }

        val scoped = LogExportCollector.collectEvidenceScreenshots(
            roots = listOf(File(base, "log")),
            runId = "run-current-1",
            windowStartMs = runStartMs,
            windowEndMs = runEndMs,
        )
        assertEquals(
            setOf(inRunShot.name, postFlushShot.name),
            scoped.map { it.name }.toSet(),
        )
        assertTrue(stalePriorRun.name !in scoped.map { it.name })

        // 无 runId 的宽泛时间窗导出仍保持 2 分钟兼容行为
        val unscoped = LogExportCollector.collectEvidenceScreenshots(
            roots = listOf(File(base, "log")),
            runId = null,
            windowStartMs = runStartMs,
            windowEndMs = runEndMs,
        )
        assertTrue(stalePriorRun.name in unscoped.map { it.name })
    }

    @Test
    fun `debug inspect respects 7-day rolling window and bmp or webp images stay out of required`() {
        val recentBmp = write("debug/inspect/inspect_new.bmp", ageDays = 1)
        val recentWebp = write("debug/inspect/inspect_new.webp", ageDays = 2)
        val recentJson = write("debug/inspect/inspect_new.json", ageDays = 1)
        write("debug/inspect/inspect_old.bmp", ageDays = 8)
        write("debug/inspect/inspect_old.json", ageDays = 9)
        val onErrBmp = write("log/on_error/err.bmp", ageDays = 1)
        val onErrWebp = write("log/on_error/err.webp", ageDays = 2)
        val appLog = write("log/app.log", ageDays = 30)

        val collected = collect().toSet()
        assertTrue("debug/inspect/inspect_new.bmp" in collected)
        assertTrue("debug/inspect/inspect_new.webp" in collected)
        assertTrue("debug/inspect/inspect_new.json" in collected)
        assertFalse("debug/inspect/inspect_old.bmp" in collected)
        assertFalse("debug/inspect/inspect_old.json" in collected)

        val plan = LogExportCollector.plan(
            listOf(appLog, recentBmp, recentWebp, recentJson, onErrBmp, onErrWebp),
        )
        fun List<File>.names() = map { it.relativeTo(base).invariantSeparatorsPath }

        assertEquals(listOf("log/app.log"), plan.required.names())
        assertTrue("debug/inspect/inspect_new.json" in plan.texts.names())
        assertTrue("debug/inspect/inspect_new.bmp" in plan.optional.names())
        assertTrue("debug/inspect/inspect_new.webp" in plan.optional.names())
        assertTrue("debug/inspect/inspect_new.json" in plan.optional.names())
        assertEquals(setOf("log/on_error/err.bmp", "log/on_error/err.webp"), plan.errorShots.names().toSet())

        val evidence = LogExportCollector.collectEvidenceScreenshots(
            roots = listOf(File(base, "log")),
            windowStartMs = now - 3 * day,
            windowEndMs = now,
        ).map { it.name }.toSet()
        assertEquals(setOf("err.bmp", "err.webp"), evidence)
    }
}
