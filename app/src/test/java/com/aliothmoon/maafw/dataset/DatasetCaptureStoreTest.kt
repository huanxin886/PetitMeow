package com.aliothmoon.maafw.dataset

import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.runner.isPetitShotLine
import com.aliothmoon.maafw.runner.parsePetitShotLine
import java.io.File
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class DatasetCaptureStoreTest {
    private lateinit var root: File

    @Before
    fun setUp() {
        root = createTempDirectory("dataset-capture").toFile()
    }

    @After
    fun tearDown() {
        root.deleteRecursively()
    }

    private fun store(
        windowMs: Long = 10_000,
        maxPerRun: Int = 200,
        maxTotalBytes: Long = 2L * 1024 * 1024 * 1024,
        now: () -> Long = { 0L },
    ) = DatasetCaptureStore(
        rootDir = root,
        clock = now,
        throttleWindowMs = windowMs,
        maxPerRun = maxPerRun,
        maxTotalBytes = maxTotalBytes,
        // 纯逻辑测试：绕开 Bitmap，只验证节流/配额/清理
        maskInPlace = { true },
    )

    private fun shot(event: String = "stuck", tag: String = "reel_no_progress") =
        PetitShot(event = event, stage = "s", tag = tag)

    /** 写一个占位文件，模拟 runner 后端已经把帧落盘 */
    private val writeFrame: suspend (String) -> Boolean = { path ->
        File(path).apply { parentFile?.mkdirs() }.writeBytes(ByteArray(8))
        true
    }

    @Test
    fun `same tag is throttled inside the window`() = runTest {
        var now = 1_000L
        val s = store(windowMs = 10_000, now = { now })
        assertNotNull(s.capture("run1", shot(), writeFrame))
        now += 5_000
        assertNull("窗口内重复采样必须被挡下", s.capture("run1", shot(), writeFrame))
        now += 6_000
        assertNotNull("超出窗口后应重新放行", s.capture("run1", shot(), writeFrame))
    }

    @Test
    fun `different tags are throttled independently`() = runTest {
        val s = store(now = { 1_000L })
        assertNotNull(s.capture("run1", shot(tag = "boulder_3d"), writeFrame))
        assertNotNull(s.capture("run1", shot(tag = "reel_no_progress"), writeFrame))
        assertEquals(2, s.stats("run1").saved)
    }

    @Test
    fun `per-run limit stops further captures`() = runTest {
        val s = store(maxPerRun = 2, windowMs = 0, now = { 1_000L })
        assertNotNull(s.capture("run1", shot(tag = "a"), writeFrame))
        assertNotNull(s.capture("run1", shot(tag = "b"), writeFrame))
        assertNull(s.capture("run1", shot(tag = "c"), writeFrame))
        assertEquals(2, s.stats("run1").saved)
    }

    @Test
    fun `failed frame save does not consume quota`() = runTest {
        val s = store(maxPerRun = 1, now = { 1_000L })
        val failing: suspend (String) -> Boolean = { false }
        assertNull(s.capture("run1", shot(tag = "a"), failing))
        assertEquals(0, s.stats("run1").saved)
        assertNotNull("失败不应占掉唯一的名额", s.capture("run1", shot(tag = "b"), writeFrame))
    }

    @Test
    fun `offline capture keeps samples unexported when telemetry uploader returns false`() = runTest {
        val s = store(windowMs = 0, now = { 1_000L })
        s.capture("run_offline", shot(tag = "fish_approach"), writeFrame)
        val uploaded = false // TelemetryController.active == null 时返回 false
        if (uploaded) s.markExported("run_offline")
        assertEquals(0, s.cleanupExported())
        assertTrue("未开遥测时下一轮不得清掉本地样本", File(root, "pending/run_offline").exists())
    }

    @Test
    fun `cleanup removes only exported runs`() = runTest {
        val s = store(windowMs = 0, now = { 1_000L })
        s.capture("run1", shot(tag = "a"), writeFrame)
        s.capture("run2", shot(tag = "b"), writeFrame)
        s.markExported("run1")

        assertEquals(1, s.cleanupExported())
        assertFalse(File(root, "pending/run1").exists())
        assertTrue("未导出的数据不能自动删", File(root, "pending/run2").exists())
    }

    @Test
    fun `event names are sanitized into safe path segments`() = runTest {
        val s = store(now = { 1_000L })
        val file = s.capture("run1", shot(event = "../evil name"), writeFrame)
        assertNotNull(file)
        val rel = file!!.relativeTo(root).invariantSeparatorsPath
        assertFalse("事件名不能带出目录", rel.contains(".."))
        assertTrue(rel.contains("pending/run1/"))
    }

    @Test
    fun `index jsonl records every kept frame`() = runTest {
        val s = store(now = { 1_000L })
        s.capture("run1", shot(tag = "a"), writeFrame)
        val lines = File(root, DatasetCaptureStore.INDEX_FILE).readLines().filter { it.isNotBlank() }
        assertEquals(1, lines.size)
        assertTrue(lines.single().contains("\"run\":\"run1\""))
        assertTrue(lines.single().contains("\"tag\":\"a\""))
    }

    @Test
    fun `shot protocol round trips`() {
        val line = """@@PETIT:SHOT@@ {"event":"fish","stage":"shadow_seen","tag":"t","meta":{"count":2}}"""
        assertTrue(isPetitShotLine(line))
        val shot = parsePetitShotLine(line)
        assertNotNull(shot)
        assertEquals("fish", shot!!.event)
        assertEquals("shadow_seen", shot.stage)
        assertEquals("t", shot.tag)
        assertEquals("2", shot.meta?.get("count")?.toString())
    }

    @Test
    fun `malformed shot lines are ignored`() {
        assertFalse(isPetitShotLine("@@PETIT:SHOT@@X {}"))
        assertFalse(isPetitShotLine("@@PETIT:METRIC@@ {}"))
        assertNull(parsePetitShotLine("@@PETIT:SHOT@@ not-json"))
        assertNull(parsePetitShotLine("""@@PETIT:SHOT@@ {"stage":"x"}"""))
    }
}
