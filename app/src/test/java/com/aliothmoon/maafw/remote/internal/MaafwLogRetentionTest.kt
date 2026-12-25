package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.log.LogExportCollector
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.nio.file.Files
import kotlin.io.path.createTempDirectory

class MaafwLogRetentionTest {

    private lateinit var base: File

    /** 固定「现在」：用真实时钟的话跨天跑测试会飘 */
    private val now = 1_800_000_000_000L
    private val hour = 60L * 60 * 1000
    private val day = 24 * hour

    @Before
    fun setUp() {
        base = createTempDirectory("maafw-retention").toFile()
    }

    @After
    fun tearDown() {
        base.deleteRecursively()
    }

    private fun entry(name: String, ageDays: Long, size: Long = 1) = MaafwLogRetention.Entry(File(name), now - ageDays * day, size)

    private fun write(path: String, ageDays: Long = 0): File =
        File(base, path).apply {
            parentFile?.mkdirs()
            writeText("x")
            setLastModified(now - ageDays * day)
        }

    private fun backup(dir: String, index: Int, ageDays: Long): File =
        write("$dir/maafw.bak.2026.10.0$index-10.00.00.000.log.gz", ageDays)

    private fun prune(include: List<String> = listOf("debug/**/*.log")): Int =
        MaafwLogRetention.prune(File(base, "log"), LogExportCollector.PiLogs(File(base, "pi"), include), now)

    @Test
    fun `the newest few stay however old they are`() {
        val entries = (1..5).map { entry("b$it", ageDays = 10L + it) }

        val doomed = MaafwLogRetention.selectExpired(entries, now, maxTotalBytes = Long.MAX_VALUE)

        assertEquals(listOf(File("b5"), File("b4")), doomed)
    }

    @Test
    fun `older ones go past the day window`() {
        val entries = listOf(entry("old", 5), entry("edge", 3), entry("a", 2), entry("b", 1), entry("c", 0))

        val doomed = MaafwLogRetention.selectExpired(entries, now, maxTotalBytes = Long.MAX_VALUE)

        assertEquals(listOf(File("old")), doomed)
    }

    /** 总量把留着的也算进去 */
    @Test
    fun `over budget drops oldest first but never the kept ones`() {
        // 都在天数窗口内，只看总量；按小时错开，排序才确定
        val entries = listOf("a", "b", "c", "d", "e").mapIndexed { i, name ->
            MaafwLogRetention.Entry(File(name), now - (5 - i) * hour, 40)
        }

        assertEquals(listOf(File("a")), MaafwLogRetention.selectExpired(entries.shuffled(), now, maxTotalBytes = 160))
        assertEquals(listOf(File("a"), File("b")), MaafwLogRetention.selectExpired(entries, now, maxTotalBytes = 10))
    }

    @Test
    fun `only framework backups next to a live maafw log are deleted`() {
        val current = write("log/maafw.log")
        val keep = (0..2).map { backup("log", it, ageDays = it.toLong()) }
        val stale = (3..5).map { backup("log", it, ageDays = 4L + it) }
        val decoys = listOf(
            write("log/maafw.bak.manual-copy.log", ageDays = 30),
            write("log/app.log", ageDays = 30),
            write("log/maafw.bak.2026.10.01-10.00.00.000.log.txt", ageDays = 30),
            write("log/on_error/maafw.bak.2026.10.01-10.00.00.000.log", ageDays = 30),
            write("log/maafw.bak.2026.10.01-10.00.00.000.log.gz.2026.10.01-10.00.05.000.tmp", ageDays = 30),
        )

        assertEquals(3, prune())

        assertTrue(current.exists())
        keep.forEach { assertTrue(it.name, it.exists()) }
        stale.forEach { assertFalse(it.name, it.exists()) }
        decoys.forEach { assertTrue(it.path, it.exists()) }
    }

    @Test
    fun `agent dirs are found through the profile include`() {
        write("pi/debug/maafw.log")
        val agentStale = (0..4).map { backup("pi/debug", it, ageDays = 4L + it) }
        // 没有 maafw.log 的目录不是框架的日志目录，不动
        val orphan = (0..4).map { backup("pi/debug/cpp-algo/debug", it, ageDays = 4L + it) }
        // 配方没点名的目录不走
        write("pi/resource/maafw.log")
        val outside = (0..4).map { backup("pi/resource", it, ageDays = 4L + it) }

        assertEquals(2, prune())

        assertEquals(3, agentStale.count { it.exists() })
        orphan.forEach { assertTrue(it.path, it.exists()) }
        outside.forEach { assertTrue(it.path, it.exists()) }
    }

    @Test
    fun `an empty include leaves agent logs alone`() {
        write("pi/debug/maafw.log")
        val backups = (0..4).map { backup("pi/debug", it, ageDays = 10) }

        assertEquals(0, prune(include = emptyList()))
        backups.forEach { assertTrue(it.exists()) }
    }

    @Test
    fun `a symlinked backup is not followed`() {
        write("log/maafw.log")
        val target = write("elsewhere/precious.log", ageDays = 30)
        (0..2).forEach { backup("log", it, ageDays = 0) }
        val link = File(base, "log/maafw.bak.2026.09.01-10.00.00.000.log")
        val linked = runCatching { Files.createSymbolicLink(link.toPath(), target.toPath()) }.isSuccess
        assumeTrue("symlinks unsupported here", linked)

        assertEquals(0, prune())
        assertTrue(target.exists())
    }

    @Test
    fun `missing dirs are not an error`() {
        assertEquals(0, MaafwLogRetention.prune(null, null, now))
        assertEquals(0, prune())
    }

    @Test
    fun `pending uncompressed log backups are left to framework while stale tmp orphans are pruned`() {
        write("log/maafw.log")
        val pendingLog = write("log/maafw.bak.2026.10.01-10.00.00.000.log", ageDays = 10)
        val activeTmp = File(base, "log/maafw.bak.2026.10.02-10.00.00.000.log.gz.tmp").apply {
            parentFile?.mkdirs()
            writeText("in-progress")
            setLastModified(now - hour) // < 6h: active
        }
        val staleTmp = File(base, "log/maafw.bak.2026.10.03-10.00.00.000.log.gz.tmp").apply {
            parentFile?.mkdirs()
            writeText("orphan")
            setLastModified(now - 8 * hour) // >= 6h: stale orphan
        }
        write("pi/debug/maafw.log")
        val agentStaleTmp = File(base, "pi/debug/maafw.bak.2026.10.04-10.00.00.000.log.tmp").apply {
            parentFile?.mkdirs()
            writeText("agent-orphan")
            setLastModified(now - 10 * hour)
        }
        val agentActiveTmp = File(base, "pi/debug/maafw.bak.2026.10.05-10.00.00.000.log.gz.tmp").apply {
            parentFile?.mkdirs()
            writeText("agent-active")
            setLastModified(now - hour)
        }

        assertEquals(2, prune())
        assertTrue("Pending uncompressed .log backup belongs to framework", pendingLog.exists())
        assertTrue("Active .tmp must not be deleted", activeTmp.exists())
        assertFalse("Stale shell .tmp orphan should be deleted", staleTmp.exists())
        assertFalse("Stale agent .tmp orphan should be deleted", agentStaleTmp.exists())
        assertTrue("Active agent .tmp must not be deleted", agentActiveTmp.exists())
    }

    @Test
    fun `on_error screenshots over count cap drop oldest first and keep newest maxCount`() {
        val entries = (1..210).map { i ->
            MaafwLogRetention.Entry(
                file = File(String.format("shot_%03d.png", i)),
                lastModified = now - (210 - i) * 1_000L,
                size = 1_024L,
            )
        }

        val doomed = MaafwLogRetention.selectExpiredOnErrorScreenshots(
            entries = entries.shuffled(),
            now = now,
            minKeep = 5,
            maxCount = 200,
            maxTotalBytes = 32L * 1024 * 1024,
            keepDays = 3L,
        )

        assertEquals(10, doomed.size)
        assertEquals((1..10).map { File(String.format("shot_%03d.png", it)) }, doomed)
    }

    @Test
    fun `on_error screenshots over byte budget drop oldest first while protecting minKeep`() {
        // 12 张 3MB 截图共 36MB（上限 32MB）：需删最旧 2 张，剩余 10 张 = 30MB <= 32MB
        val entries = (1..12).map { i ->
            MaafwLogRetention.Entry(
                file = File(String.format("big_%02d.png", i)),
                lastModified = now - (12 - i) * hour,
                size = 3L * 1024 * 1024,
            )
        }
        val doomed = MaafwLogRetention.selectExpiredOnErrorScreenshots(
            entries = entries.shuffled(),
            now = now,
            minKeep = 5,
            maxCount = 200,
            maxTotalBytes = 32L * 1024 * 1024,
            keepDays = 3L,
        )
        assertEquals(listOf(File("big_01.png"), File("big_02.png")), doomed)

        // 即使单张极大导致最新 minKeep 张仍超预算，也绝不删除最新 minKeep 张
        val huge = (1..7).map { i ->
            MaafwLogRetention.Entry(
                file = File("huge_$i.png"),
                lastModified = now - (7 - i) * hour,
                size = 10L * 1024 * 1024,
            )
        }
        val hugeDoomed = MaafwLogRetention.selectExpiredOnErrorScreenshots(
            entries = huge,
            now = now,
            minKeep = 5,
            maxCount = 200,
            maxTotalBytes = 1024L,
            keepDays = 3L,
        )
        assertEquals(listOf(File("huge_1.png"), File("huge_2.png")), hugeDoomed)
    }

    @Test
    fun `on_error screenshots past keepDays expire while newest minKeep stay`() {
        val entries = (1..8).map { i ->
            MaafwLogRetention.Entry(
                file = File("old_$i.png"),
                lastModified = now - (12L - i) * day, // 全部超过 3 天（4..11 天前）
                size = 1_024L,
            )
        }

        val doomed = MaafwLogRetention.selectExpiredOnErrorScreenshots(
            entries = entries,
            now = now,
            minKeep = 5,
            maxCount = 200,
            maxTotalBytes = 32L * 1024 * 1024,
            keepDays = 3L,
        )

        assertEquals(listOf(File("old_1.png"), File("old_2.png"), File("old_3.png")), doomed)
    }

    @Test
    fun `pruneOnErrorScreenshots deletes only real images in shell and agent on_error dirs`() {
        val shellExpired = (1..4).map { i -> write("log/on_error/old_$i.png", ageDays = 5L + i) }
        val shellFresh = (1..5).map { i -> write("log/on_error/fresh_$i.jpg", ageDays = 0) }
        val nonImage = write("log/on_error/maafw.bak.2026.10.01-10.00.00.000.log", ageDays = 30)

        write("pi/debug/maafw.log")
        val agentExpired = (1..2).map { i -> write("pi/debug/on_error/agent_old_$i.webp", ageDays = 6L + i) }
        val agentFresh = (1..5).map { i -> write("pi/debug/on_error/agent_fresh_$i.png", ageDays = 0) }

        val targetOutside = write("elsewhere/keep_me.png", ageDays = 30)
        val link = File(base, "log/on_error/linked_old.png")
        val symlinkCreated = runCatching { Files.createSymbolicLink(link.toPath(), targetOutside.toPath()) }.isSuccess

        val pruned = MaafwLogRetention.pruneOnErrorScreenshots(
            shellLogDir = File(base, "log"),
            piLogs = LogExportCollector.PiLogs(File(base, "pi"), listOf("debug/**/*.log")),
            now = now,
        )

        assertEquals(6, pruned)
        shellExpired.forEach { assertFalse(it.name, it.exists()) }
        shellFresh.forEach { assertTrue(it.name, it.exists()) }
        agentExpired.forEach { assertFalse(it.name, it.exists()) }
        agentFresh.forEach { assertTrue(it.name, it.exists()) }
        assertTrue("Non-image file in on_error must not be deleted", nonImage.exists())
        if (symlinkCreated) {
            assertTrue("Symlink target outside on_error must not be deleted", targetOutside.exists())
        }
        assertEquals(0, MaafwLogRetention.pruneOnErrorScreenshots(null, null, now))
    }
}
