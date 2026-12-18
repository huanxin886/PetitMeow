package com.aliothmoon.maafw.runner

import java.io.File
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceUntilIdle
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

@OptIn(ExperimentalCoroutinesApi::class)
class ScreenshotGallerySyncBusTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `parsePetitGalleryLine handles valid, blank, and multiline inputs`() {
        val valid = "@@PETIT:GALLERY@@ /storage/emulated/0/Android/data/pkg/files/pi/overrides/cooking_screenshots/miracle_feast/radiant_miracle_feast_20261218.png"
        assertTrue(isPetitGalleryLine(valid))
        assertEquals(
            "/storage/emulated/0/Android/data/pkg/files/pi/overrides/cooking_screenshots/miracle_feast/radiant_miracle_feast_20261218.png",
            parsePetitGalleryLine(valid),
        )

        assertTrue(isPetitGalleryLine("@@PETIT:GALLERY@@   "))
        assertNull(parsePetitGalleryLine("@@PETIT:GALLERY@@   "))

        assertFalse(isPetitGalleryLine("@@PETIT:GALLERY@@ a\nb"))
        assertNull(parsePetitGalleryLine("@@PETIT:GALLERY@@ a\nb"))

        assertFalse(isPetitGalleryLine("@@PETIT:INFO@@ hello"))
        assertNull(parsePetitGalleryLine("@@PETIT:INFO@@ hello"))
    }

    @Test
    fun `splitUserFacing isolates gallery protocol lines from batched output`() {
        val batch = RunnerEvent.AgentOutput(
            line = listOf(
                "raw stdout line",
                "@@PETIT:GALLERY@@ /tmp/shot_1.png",
                "@@PETIT:INFO@@ 已保存奇迹的盛宴截图：shot_1.png",
            ).joinToString("\n"),
            fromStderr = false,
        )
        val parts = batch.splitUserFacing()
        assertEquals(3, parts.size)
        assertEquals("raw stdout line", parts[0].line)
        assertEquals("@@PETIT:GALLERY@@ /tmp/shot_1.png", parts[1].line)
        assertEquals("@@PETIT:INFO@@ 已保存奇迹的盛宴截图：shot_1.png", parts[2].line)
    }

    @Test
    fun `RunLogComposer consumes gallery protocol line and dispatches to exporter with dedup`() {
        val dispatcher = StandardTestDispatcher()
        val scope = TestScope(dispatcher)
        val exported = mutableListOf<String>()
        ScreenshotGallerySyncBus.resetForTest(
            testScope = scope,
            testDispatcher = dispatcher,
            testExporter = { file ->
                exported += file.name
                ScreenshotGallerySyncBus.ExportResult.SyncedToPictures
            },
        )

        val shot = File(tempFolder.root, "radiant_miracle_feast_20261218-195239-913_1.png")
        shot.writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))

        val composer = RunLogComposer()
        val line = "@@PETIT:GALLERY@@ ${shot.absolutePath}"
        assertNull(composer.compose(RunnerEvent.AgentOutput(line, fromStderr = false), 1L, 100L, RunLogContext()))
        assertNull(composer.compose(RunnerEvent.AgentOutput(line, fromStderr = false), 2L, 101L, RunLogContext()))
        scope.advanceUntilIdle()

        assertEquals(listOf(shot.name), exported)
    }

    @Test
    fun `failed export is not permanently deduplicated and can succeed on retry`() {
        val dispatcher = StandardTestDispatcher()
        val scope = TestScope(dispatcher)
        var attempts = 0
        ScreenshotGallerySyncBus.resetForTest(
            testScope = scope,
            testDispatcher = dispatcher,
            testExporter = {
                attempts++
                if (attempts == 1) {
                    ScreenshotGallerySyncBus.ExportResult.Failed
                } else {
                    ScreenshotGallerySyncBus.ExportResult.SyncedToDownloadsFallback
                }
            },
        )

        val shot = File(tempFolder.root, "radiant_pond_20261218-200000-001_1.png")
        shot.writeBytes(byteArrayOf(1, 2, 3, 4))

        assertTrue(ScreenshotGallerySyncBus.onGalleryLine("@@PETIT:GALLERY@@ ${shot.absolutePath}"))
        scope.advanceUntilIdle()
        assertEquals(1, attempts)

        assertTrue(ScreenshotGallerySyncBus.onGalleryLine("@@PETIT:GALLERY@@ ${shot.absolutePath}"))
        scope.advanceUntilIdle()
        assertEquals(2, attempts)

        // Third attempt after success should be deduplicated
        assertTrue(ScreenshotGallerySyncBus.onGalleryLine("@@PETIT:GALLERY@@ ${shot.absolutePath}"))
        scope.advanceUntilIdle()
        assertEquals(2, attempts)
    }

    @Test
    fun `supported image filter and mime type mapping`() {
        assertTrue(ScreenshotGallerySyncBus.isSupportedImageFile(File("a.png")))
        assertTrue(ScreenshotGallerySyncBus.isSupportedImageFile(File("a.JPG")))
        assertTrue(ScreenshotGallerySyncBus.isSupportedImageFile(File("a.webp")))
        assertFalse(ScreenshotGallerySyncBus.isSupportedImageFile(File("a.txt")))

        assertEquals("image/png", ScreenshotGallerySyncBus.mimeTypeFor(File("a.png")))
        assertEquals("image/jpeg", ScreenshotGallerySyncBus.mimeTypeFor(File("a.jpeg")))
        assertEquals("image/webp", ScreenshotGallerySyncBus.mimeTypeFor(File("a.webp")))
    }
}
