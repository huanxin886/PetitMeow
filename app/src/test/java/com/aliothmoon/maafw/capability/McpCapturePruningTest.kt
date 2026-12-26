package com.aliothmoon.maafw.capability

import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.nio.file.Files
import kotlin.io.path.createTempDirectory

class McpCapturePruningTest {

    private lateinit var root: File
    private lateinit var capturesDir: File
    private val now = 1_800_000_000_000L

    @Before
    fun setUp() {
        root = createTempDirectory("mcp-capture-prune").toFile()
        capturesDir = File(root, MCP_CAPTURES_DIR_NAME).apply { mkdirs() }
    }

    @After
    fun tearDown() {
        root.deleteRecursively()
    }

    private fun createFile(name: String, ageMs: Long): File =
        File(capturesDir, name).apply {
            writeBytes(byteArrayOf(1, 2, 3, 4))
            setLastModified(now - ageMs)
        }

    @Test
    fun `respects 5-minute stale raw boundary and never touches active raw captures`() {
        val activeRaw = createFile(".raw_active.png", ageMs = 15_000L)
        val justUnderBoundaryRaw = createFile(".raw_299999ms.png", ageMs = 299_999L)
        val zeroMtimeRaw = createFile(".raw_zero_mtime.png", ageMs = 600_000L).apply { setLastModified(0L) }
        val exactBoundaryRaw = createFile(".raw_300000ms.png", ageMs = 300_000L)
        val orphanRaw = createFile(".raw_orphan.png", ageMs = 600_000L)
        val regular = createFile("screen_01.png", ageMs = 600_000L)

        val deleted = pruneMcpCaptures(
            dir = capturesDir,
            maxStoredCaptures = 20,
            nowMs = now,
            staleRawAgeMs = 300_000L,
        )

        assertEquals(2, deleted)
        assertTrue("Active .raw_ file must remain", activeRaw.exists())
        assertTrue(".raw_ at 299,999ms must remain", justUnderBoundaryRaw.exists())
        assertTrue(".raw_ with zero mtime must remain", zeroMtimeRaw.exists())
        assertFalse(".raw_ at exact 300,000ms must be pruned", exactBoundaryRaw.exists())
        assertFalse("Old orphan .raw_ must be pruned", orphanRaw.exists())
        assertTrue("Regular capture within cap must remain", regular.exists())
    }

    @Test
    fun `prunes oldest regular captures while enforcing minimum floor of 10 and preserving dirs`() {
        val nestedDir = File(capturesDir, "sub_dir").apply { mkdirs() }
        for (i in 1..15) {
            createFile("cap_%02d.png".format(i), ageMs = (20 - i) * 1_000L)
        }

        // 请求 maxStoredCaptures = 3 时按 coerceAtLeast(10) 保底保留最新 10 张
        val deleted = pruneMcpCaptures(
            dir = capturesDir,
            maxStoredCaptures = 3,
            nowMs = now,
        )

        assertEquals(5, deleted)
        val remaining = capturesDir.listFiles()!!.filter { it.isFile }.map { it.name }.sorted()
        assertEquals(10, remaining.size)
        assertFalse("cap_01.png" in remaining)
        assertFalse("cap_05.png" in remaining)
        assertTrue("cap_06.png" in remaining)
        assertTrue("cap_15.png" in remaining)
        assertTrue("Subdirectory must never be deleted", nestedDir.isDirectory)
    }

    @Test
    fun `skips symbolic links when OS allows creating them`() {
        val outside = File(root, "outside_target.png").apply {
            writeBytes(byteArrayOf(9, 9, 9))
            setLastModified(now - 600_000L)
        }
        val rawLink = File(capturesDir, ".raw_symlink.png")
        val created = runCatching {
            Files.createSymbolicLink(rawLink.toPath(), outside.toPath())
            true
        }.getOrDefault(false)
        if (!created) return

        val deleted = pruneMcpCaptures(dir = capturesDir, maxStoredCaptures = 10, nowMs = now)
        assertEquals(0, deleted)
        assertTrue(Files.isSymbolicLink(rawLink.toPath()))
        assertTrue(outside.exists())
    }

    @Test
    fun `captureScreen and game_hold_and_capture both prune stale raw files and excess captures`() = runTest {
        val platform = mockk<CapabilityPlatform>(relaxed = true)
        every { platform.appFilesRoot() } returns root
        coEvery { platform.saveRawDisplayFrame(any(), any(), any()) } answers {
            val target = firstArg<File>()
            target.parentFile?.mkdirs()
            target.writeBytes(byteArrayOf(1, 2, 3))
            Result.success(true)
        }
        coEvery { platform.holdAndCapture(any(), any(), any(), any(), any(), any(), any(), any(), any()) } answers {
            val path = arg<String>(5)
            File(path).apply {
                parentFile?.mkdirs()
                writeBytes(byteArrayOf(4, 5, 6))
            }
            Result.success(true)
        }
        coEvery { platform.postProcessFrame(any(), any(), any(), any(), any(), any(), any()) } answers {
            val out = secondArg<File>()
            out.parentFile?.mkdirs()
            out.writeBytes(byteArrayOf(7, 8, 9))
            Result.success(1280 to 720)
        }

        val realNow = System.currentTimeMillis()
        // 1) DefaultCapabilityContext.captureScreen 触发裁剪（自定义上限 10）
        val staleRaw1 = File(capturesDir, ".raw_old_capture.png").apply {
            writeBytes(byteArrayOf(1))
            setLastModified(realNow - 600_000L)
        }
        val freshRaw1 = File(capturesDir, ".raw_live_capture.png").apply {
            writeBytes(byteArrayOf(1))
            setLastModified(realNow - 5_000L)
        }
        for (i in 1..11) {
            File(capturesDir, "old_cap_%02d.png".format(i)).apply {
                writeBytes(byteArrayOf(1))
                setLastModified(realNow - (60_000L - i * 1_000L))
            }
        }

        val ctx = DefaultCapabilityContext(
            platform = platform,
            permissionChecker = { true },
            maxStoredCaptures = 10,
        )
        val capResult = ctx.captureScreen(tag = "test", maskUid = false, drawGrid = false)
        assertTrue(capResult.isSuccess)
        assertFalse("Stale .raw_ must be pruned by captureScreen", staleRaw1.exists())
        assertTrue("Fresh .raw_ must be preserved by captureScreen", freshRaw1.exists())
        val afterCaptureRegular = capturesDir.listFiles()!!.filter { it.isFile && !it.name.startsWith(".raw_") }
        assertEquals(10, afterCaptureRegular.size)

        // 2) VirtualDisplayTools.game_hold_and_capture 同样触发 pruneMcpCaptures
        val staleRaw2 = File(capturesDir, ".raw_hold_orphan.png").apply {
            writeBytes(byteArrayOf(1))
            setLastModified(realNow - 600_000L)
        }
        for (i in 1..205) {
            File(capturesDir, "bulk_%03d.png".format(i)).apply {
                writeBytes(byteArrayOf(1))
                setLastModified(realNow - (300_000L - i * 1_000L))
            }
        }
        val holdTool = buildVirtualDisplayTools(platform).first { it.name == "game_hold_and_capture" }
        val holdRes = holdTool.execute(
            ctx,
            buildJsonObject {
                put("x", 640)
                put("y", 360)
                put("hold_seconds", 0.1)
                put("mask_uid", true)
            },
        )
        assertTrue(holdRes is CapabilityResult.Success)
        assertFalse("Stale .raw_ must be pruned by game_hold_and_capture", staleRaw2.exists())
        assertTrue("Fresh .raw_ must remain untouched by game_hold_and_capture", freshRaw1.exists())
        val afterHoldRegular = capturesDir.listFiles()!!.filter { it.isFile && !it.name.startsWith(".raw_") }
        assertEquals(DefaultCapabilityContext.DEFAULT_MAX_CAPTURES, afterHoldRegular.size)
    }
}
