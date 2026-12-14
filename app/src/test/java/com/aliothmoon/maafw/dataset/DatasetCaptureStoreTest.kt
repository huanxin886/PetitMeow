package com.aliothmoon.maafw.dataset

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.runner.RuntimeShotCategory
import com.aliothmoon.maafw.runner.isPetitShotLine
import com.aliothmoon.maafw.runner.parsePetitShotLine
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import io.mockk.every
import io.mockk.mockk
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.ZipInputStream
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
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

    /** 纯 JVM 模拟：将暂存原始字节按给定尺寸执行真实右下角 UID 像素涂黑后再写入目标文件 */
    private fun store(
        windowMs: Long = 10_000L,
        maxPerRun: Int = DatasetCaptureStore.MAX_PER_RUN,
        maxPerCategory: Int = DatasetCaptureStore.MAX_PER_CATEGORY_PER_RUN,
        maxTotalBytes: Long = DatasetCaptureStore.MAX_TOTAL_BYTES,
        now: () -> Long = { 1_000L },
        maskAndCompress: (File, File) -> Boolean = { raw, out ->
            out.parentFile?.mkdirs()
            out.writeBytes(raw.readBytes())
            true
        },
    ) = DatasetCaptureStore(
        rootDir = root,
        clock = now,
        throttleWindowMs = windowMs,
        maxPerRun = maxPerRun,
        maxPerCategoryPerRun = maxPerCategory,
        maxTotalBytes = maxTotalBytes,
        maskAndCompress = maskAndCompress,
    )

    private fun shot(
        event: String = "stuck",
        stage: String = "s",
        tag: String = "reel_no_progress",
        meta: kotlinx.serialization.json.JsonObject? = null,
    ) = PetitShot(event = event, stage = stage, tag = tag, meta = meta)

    private fun writeBytesFrame(size: Int = 64): suspend (String) -> Boolean = { path ->
        File(path).apply { parentFile?.mkdirs() }.writeBytes(ByteArray(size) { 0x5A })
        true
    }

    @Test
    fun `parses and normalizes all 6 runtime shot categories and rejects unknown events`() {
        val cases = listOf(
            """@@PETIT:SHOT@@ {"event":"stuck","stage":"reel_no_progress","tag":"stuck_1"}""" to RuntimeShotCategory.STUCK,
            """@@PETIT:SHOT@@ {"event":"boulder","stage":"boulder_3d","tag":"boulder_1"}""" to RuntimeShotCategory.STUCK,
            """@@PETIT:SHOT@@ {"event":"fishing","stage":"hooked","tag":"fish_bite"}""" to RuntimeShotCategory.FISHING,
            """@@PETIT:SHOT@@ {"event":"bite","stage":"ring","tag":"bite"}""" to RuntimeShotCategory.FISHING,
            """@@PETIT:SHOT@@ {"event":"fish","stage":"shadow_seen","tag":"t","meta":{"count":2}}""" to RuntimeShotCategory.FISH,
            """@@PETIT:SHOT@@ {"event":"cast","stage":"released","tag":"cast_released"}""" to RuntimeShotCategory.CAST,
            """@@PETIT:SHOT@@ {"event":"turnaround","stage":"inland_180","tag":"turn_1"}""" to RuntimeShotCategory.TURNAROUND,
            """@@PETIT:SHOT@@ {"event":"pier_bypass","stage":"bypass_enter","tag":"pier_1"}""" to RuntimeShotCategory.PIER_BYPASS,
            """@@PETIT:SHOT@@ {"event":"bridge","stage":"cross","tag":"bridge_1"}""" to RuntimeShotCategory.PIER_BYPASS,
        )
        for ((line, expected) in cases) {
            assertTrue("Must recognize shot line: $line", isPetitShotLine(line))
            val parsed = parsePetitShotLine(line)
            assertNotNull("Must parse shot line: $line", parsed)
            assertEquals(expected, parsed!!.category)
            assertEquals(expected.wireName, parsed.event)
        }

        // Reject malformed and non-whitelisted events
        assertFalse(isPetitShotLine("@@PETIT:SHOT@@X {}"))
        assertFalse(isPetitShotLine("@@PETIT:METRIC@@ {}"))
        assertNull(parsePetitShotLine("@@PETIT:SHOT@@ not-json"))
        assertNull(parsePetitShotLine("""@@PETIT:SHOT@@ {"stage":"x"}"""))
        assertNull(parsePetitShotLine("""@@PETIT:SHOT@@ {"event":"random_noise","stage":"x"}"""))
    }

    @Test
    fun `enforces mandatory bottom-right UID blackout before persistence and leaves zero raw staging files`() = runTest {
        val width = 128
        val height = 72
        val white = 0xFFFFFFFF.toInt()
        val black = 0xFF000000.toInt()

        val rawFrameWriter: suspend (String) -> Boolean = { rawPath ->
            val buf = ByteBuffer.allocate(width * height * 4)
            repeat(width * height) { buf.putInt(white) }
            File(rawPath).apply { parentFile?.mkdirs() }.writeBytes(buf.array())
            true
        }

        val uidMaskingProcessor: (File, File) -> Boolean = { rawFile, maskedOut ->
            val rawBytes = rawFile.readBytes()
            val pixels = IntArray(width * height)
            val inBuf = ByteBuffer.wrap(rawBytes)
            for (i in pixels.indices) pixels[i] = inBuf.getInt()
            val masked = RunDiagnosticsStore.maskPixelsBottomRightUid(pixels, width, height)
            val outBuf = ByteBuffer.allocate(masked.size * 4)
            for (px in masked) outBuf.putInt(px)
            maskedOut.parentFile?.mkdirs()
            maskedOut.writeBytes(outBuf.array())
            true
        }

        val s = store(windowMs = 0L, maskAndCompress = uidMaskingProcessor)
        val saved = s.capture("run_uid", shot(event = "turnaround", tag = "u1"), rawFrameWriter)
        assertNotNull(saved)

        // Staging dir must have ZERO leftover unmasked files
        val staging = File(root, DatasetCaptureStore.STAGING_DIR)
        assertTrue("Staging directory must not retain raw unmasked files", staging.listFiles().orEmpty().isEmpty())

        // Verify exact UID rectangle pixels in persisted file are 100% blacked out
        val rect = UidMasker.uidRectPx(width, height) // [x, y, w, h]
        val savedBuf = ByteBuffer.wrap(saved!!.readBytes())
        val persistedPixels = IntArray(width * height) { savedBuf.getInt() }
        for (y in rect[1] until height) {
            for (x in rect[0] until width) {
                assertEquals("UID pixel ($x,$y) must be black", black, persistedPixels[y * width + x])
            }
        }
        assertEquals("Non-UID pixel (0,0) remains intact", white, persistedPixels[0])

        // If masking fails, NO file may remain in pending/ or .staging/ and quota must not be consumed
        val failingMaskStore = store(windowMs = 0L, maxPerRun = 1, maskAndCompress = { _, _ -> false })
        assertNull(failingMaskStore.capture("run_fail_mask", shot(event = "cast", tag = "c1"), rawFrameWriter))
        assertEquals(0, failingMaskStore.stats("run_fail_mask").saved)
        assertTrue(File(root, DatasetCaptureStore.STAGING_DIR).listFiles().orEmpty().isEmpty())
        val pendingFailDir = File(root, "${DatasetCaptureStore.PENDING_DIR}/run_fail_mask")
        assertTrue(pendingFailDir.walkTopDown().none { it.isFile })
    }

    @Test
    fun `throttling, per-category fairness cap, and per-run cap work together`() = runTest {
        var now = 1_000L
        val s = store(windowMs = 10_000L, maxPerRun = 4, maxPerCategory = 2, now = { now })

        // Same tag inside window is throttled
        assertNotNull(s.capture("run1", shot(event = "fish", tag = "t1"), writeBytesFrame()))
        now += 5_000L
        assertNull(s.capture("run1", shot(event = "fish", tag = "t1"), writeBytesFrame()))
        now += 6_000L
        assertNotNull(s.capture("run1", shot(event = "fish", tag = "t1"), writeBytesFrame()))

        // 3rd frame of same category is blocked by per-category fairness cap (=2)
        now += 15_000L
        assertNull("Category cap must prevent fish from starving other categories", s.capture("run1", shot(event = "fish", tag = "t2"), writeBytesFrame()))

        // Other categories can still claim remaining slots up to maxPerRun (=4)
        assertNotNull(s.capture("run1", shot(event = "turnaround", tag = "tr1"), writeBytesFrame()))
        assertNotNull(s.capture("run1", shot(event = "pier_bypass", tag = "pb1"), writeBytesFrame()))
        assertNull("Per-run cap (=4) must stop further captures", s.capture("run1", shot(event = "cast", tag = "c1"), writeBytesFrame()))
        assertEquals(4, s.stats("run1").saved)
    }

    @Test
    fun `packRunToZip packages all 6 categories with scrubbed manifest containing zero UID, token, or IP`() = runTest {
        val s = store(windowMs = 0L, now = { 5_000L })
        val dirtyMeta = buildJsonObject {
            put("note", "UID: 12345678 token=tok_secret_999 from 192.168.10.25 path=/sdcard/secret.png MySuperSecret42")
            put("client_ip", "10.0.0.8")
            put("uid", "99887766")
            put("score", 0.94)
        }
        val sixShots = listOf(
            shot("stuck", "reel_no_progress", "stuck_1", dirtyMeta),
            shot("bite", "ring", "bite_1", dirtyMeta),
            shot("fish", "shadow_seen", "fish_1", dirtyMeta),
            shot("cast", "released", "cast_1", dirtyMeta),
            shot("turnaround", "inland_180", "turn_1", dirtyMeta),
            shot("pier_bypass", "bypass_enter", "pier_1", dirtyMeta),
        )
        for (item in sixShots) {
            assertNotNull(s.capture("run_six", item, writeBytesFrame(128), dynamicSecrets = listOf("MySuperSecret42")))
        }

        val bundle = s.packRunToZip("run_six", dynamicSecrets = listOf("MySuperSecret42"))
        assertNotNull(bundle)
        assertEquals("runtime_capture_pack_run_six.zip", bundle!!.filename)
        assertEquals(6, bundle.frameCount)
        assertEquals(
            setOf("stuck", "fishing", "fish", "cast", "turnaround", "pier_bypass"),
            bundle.categoryCounts.keys,
        )

        val entries = LinkedHashMap<String, ByteArray>()
        ZipInputStream(ByteArrayInputStream(bundle.zipBytes)).use { zis ->
            var entry = zis.nextEntry
            while (entry != null) {
                entries[entry.name] = zis.readBytes()
                zis.closeEntry()
                entry = zis.nextEntry
            }
        }

        assertTrue("ZIP must contain manifest.json", DatasetCaptureStore.MANIFEST_FILE in entries)
        val frameEntries = entries.keys.filter { it.startsWith("frames/") && it.endsWith(".jpg") }
        assertEquals(6, frameEntries.size)

        val manifestText = entries[DatasetCaptureStore.MANIFEST_FILE]!!.toString(Charsets.UTF_8)
        // Strict 0 UID / 0 Token / 0 IP / 0 Path / 0 Dynamic Secret verification
        listOf("12345678", "99887766", "tok_secret_999", "192.168.10.25", "10.0.0.8", "/sdcard/secret.png", "MySuperSecret42")
            .forEach { secret ->
                assertFalse("Sensitive string leaked in ZIP manifest: $secret", manifestText.contains(secret))
            }

        val manifestObj = Json.parseToJsonElement(manifestText).jsonObject
        assertTrue(manifestObj["uid_masked"]!!.jsonPrimitive.boolean)
        assertEquals(6, manifestObj["frame_count"]!!.jsonPrimitive.int)
        assertEquals(6, manifestObj["frames"]!!.jsonArray.size)

        // Manual SAF ZIP export also succeeds cleanly and marks exported
        val exportOut = ByteArrayOutputStream()
        val exportRes = DatasetExport.exportToStream(root, exportOut)
        assertNotNull(exportRes)
        assertEquals(6, exportRes!!.files)
        assertTrue(exportOut.size() > 0)
        assertEquals(1, s.cleanupExported())
    }

    @Test
    fun `enforces strict FIFO disk quota eviction well below old 2 GiB ceiling`() = runTest {
        assertEquals(128L * 1024 * 1024, DatasetCaptureStore.MAX_TOTAL_BYTES)
        assertEquals(32, DatasetCaptureStore.MAX_PER_RUN)

        var now = 1_000L
        val quotaBytes = 1_800L
        val s = store(windowMs = 0L, maxTotalBytes = quotaBytes, now = { now })

        // Write 4 runs of 600 bytes each; FIFO must evict oldest runs to keep totalBytes <= quotaBytes
        for (i in 1..4) {
            now += 1_000L
            val runId = "run_0$i"
            assertNotNull(s.capture(runId, shot(event = "stuck", tag = "t$i"), writeBytesFrame(600)))
            File(root, "${DatasetCaptureStore.PENDING_DIR}/$runId").setLastModified(now)
            s.sweepQuota(protectRunId = runId)
        }

        assertTrue("Total disk usage (${s.totalBytes()}) must stay <= $quotaBytes", s.totalBytes() <= quotaBytes)
        assertFalse("Oldest run_01 must be evicted FIFO", File(root, "${DatasetCaptureStore.PENDING_DIR}/run_01").exists())
        assertTrue("Newest run_04 must be kept", File(root, "${DatasetCaptureStore.PENDING_DIR}/run_04").exists())
    }

    @Test
    fun `bus enforces consent, bounded retries, and immediate cancellation plus queue clear on revoke`() =
        runTest(UnconfinedTestDispatcher()) {
            val consent = AtomicBoolean(false)
            val uploadCalls = AtomicInteger(0)
            val uploadStarted = CompletableDeferred<Unit>()
            val uploadGate = CompletableDeferred<Boolean>()

            DatasetCaptureBus.resetForTest(
                testRootDir = root,
                testScope = backgroundScope,
                testDispatcher = UnconfinedTestDispatcher(testScheduler),
                testStoreFactory = { dir ->
                    DatasetCaptureStore(
                        rootDir = dir,
                        throttleWindowMs = 0L,
                        maskAndCompress = { raw, out ->
                            out.parentFile?.mkdirs()
                            out.writeBytes(raw.readBytes())
                            true
                        },
                    )
                },
                testMaxUploadAttempts = 2,
                testRetryBackoffMs = 0L,
            )
            DatasetCaptureBus.consentProvider = { consent.get() }
            DatasetCaptureBus.uploader = {
                uploadCalls.incrementAndGet()
                uploadStarted.complete(Unit)
                uploadGate.await()
            }

            // 1) Consent OFF -> begin & onShotLine capture nothing and upload nothing
            DatasetCaptureBus.begin("run_off", writeBytesFrame(64))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"turnaround","stage":"s","tag":"t"}"""))
            DatasetCaptureBus.end()
            advanceUntilIdle()
            assertEquals(0, uploadCalls.get())
            assertTrue(DatasetCaptureStore(root).pendingRuns().isEmpty())

            // 2) Consent ON -> capture & start in-flight upload -> revoke cancels in-flight upload and clears queue
            consent.set(true)
            DatasetCaptureBus.begin("run_revoke", writeBytesFrame(64))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"pier_bypass","stage":"bypass_enter","tag":"pb"}"""))
            DatasetCaptureBus.end()
            uploadStarted.await()
            assertTrue("Upload job should be active while waiting on gate", DatasetCaptureBus.hasActiveUpload())

            // Revoke immediately
            consent.set(false)
            DatasetCaptureBus.revokeAndClearQueue()
            advanceUntilIdle()

            assertFalse("In-flight upload must be cancelled immediately on revoke", DatasetCaptureBus.hasActiveUpload())
            assertTrue("Pending queue must be cleared on revoke", DatasetCaptureStore(root).pendingRuns().isEmpty())
            assertTrue("Staging dir must be empty on revoke", File(root, DatasetCaptureStore.STAGING_DIR).listFiles().orEmpty().isEmpty())

            // 3) Bounded retry test: failing uploader retries at most maxUploadAttempts (=2) and settles
            val failingAttempts = AtomicInteger(0)
            DatasetCaptureBus.uploader = {
                failingAttempts.incrementAndGet()
                false
            }
            consent.set(true)
            DatasetCaptureBus.begin("run_retry", writeBytesFrame(64))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"cast","stage":"released","tag":"c1"}"""))
            DatasetCaptureBus.end()
            advanceUntilIdle()

            assertEquals("Must stop at bounded maxUploadAttempts=2", 2, failingAttempts.get())
            assertTrue("Run must be marked settled after bounded retries", DatasetCaptureStore(root).isUploadSettled("run_retry"))
        }

    @Test
    fun `event names are sanitized into safe path segments`() = runTest {
        val s = store(now = { 1_000L })
        val file = s.capture("run1", shot(event = "../evil name"), writeBytesFrame())
        assertNotNull(file)
        val rel = file!!.relativeTo(root).invariantSeparatorsPath
        assertFalse("Event name must not traverse directories", rel.contains(".."))
        assertTrue(rel.contains("pending/run1/"))
    }

    @Test
    fun `raw frame is staged outside pending until UID masking succeeds and then moved atomically`() = runTest {
        val rawBytes = "RAW-WITH-UID".toByteArray()
        val maskedBytes = "MASKED-SAFE-JPG".toByteArray()
        var pendingFilesDuringSave = -1
        var pendingFilesDuringMask = -1
        var stagedRawPathObserved = ""
        var stagedOutPathObserved = ""

        val store = DatasetCaptureStore(
            rootDir = root,
            clock = { 1_000L },
            maskAndCompress = { rawFile, maskedOutFile ->
                stagedRawPathObserved = rawFile.relativeTo(root).invariantSeparatorsPath
                stagedOutPathObserved = maskedOutFile.relativeTo(root).invariantSeparatorsPath
                pendingFilesDuringMask = File(root, DatasetCaptureStore.PENDING_DIR)
                    .walkTopDown().count { it.isFile }
                maskedOutFile.parentFile?.mkdirs()
                maskedOutFile.writeBytes(maskedBytes)
                true
            },
        )

        val published = store.capture(
            runId = "run_u04",
            shot = shot(tag = "fish"),
            saveCurrentFrame = { path ->
                File(path).apply { parentFile?.mkdirs() }.writeBytes(rawBytes)
                pendingFilesDuringSave = File(root, DatasetCaptureStore.PENDING_DIR)
                    .walkTopDown().count { it.isFile }
                true
            },
        )

        assertNotNull(published)
        assertTrue("Staged raw path must live under .staging/, got $stagedRawPathObserved", stagedRawPathObserved.startsWith(".staging/.raw_"))
        assertTrue("Staged masked output must live under .staging/ before atomic move, got $stagedOutPathObserved", stagedOutPathObserved.startsWith(".staging/.masked_"))
        assertEquals("pending/ must contain zero files while raw frame is being saved", 0, pendingFilesDuringSave)
        assertEquals("pending/ must contain zero files while frame is being masked", 0, pendingFilesDuringMask)
        assertArrayEquals("Published file must contain masked bytes", maskedBytes, published!!.readBytes())
        assertTrue(
            "Staging temp file must be moved away after publish",
            File(root, DatasetCaptureStore.STAGING_DIR).listFiles().orEmpty().isEmpty(),
        )
    }

    @Test
    fun `mask failure removes staged file and never publishes to pending`() = runTest {
        val store = DatasetCaptureStore(
            rootDir = root,
            clock = { 1_000L },
            maskAndCompress = { _, _ -> false },
        )

        val published = store.capture("run_fail", shot(tag = "fish"), writeBytesFrame())
        assertNull(published)
        assertEquals(0, store.stats("run_fail").saved)
        assertEquals(0, File(root, DatasetCaptureStore.PENDING_DIR).walkTopDown().count { it.isFile })
        assertTrue(
            "Failed mask must clean up staged temp file",
            File(root, DatasetCaptureStore.STAGING_DIR).listFiles().orEmpty().isEmpty(),
        )
    }

    @Test
    fun `dataset export packs only published images and skips hidden markers and temp files`() = runTest {
        val s = store(windowMs = 0, now = { 1_000L })
        val img = s.capture("run_exp", shot(tag = "ok"), writeBytesFrame())
        assertNotNull(img)
        s.markExported("run_exp")
        // Plant stray hidden temp files inside pending to ensure export skips them too.
        File(img!!.parentFile, ".inprogress.png.tmp").writeBytes(ByteArray(4))
        File(img.parentFile, ".inprogress.jpg.tmp").writeBytes(ByteArray(4))

        val zipBytes = ByteArrayOutputStream()
        val resolver = mockk<ContentResolver>()
        val uri = mockk<Uri>()
        every { resolver.openOutputStream(uri) } returns zipBytes
        val context = mockk<Context>()
        every { context.contentResolver } returns resolver

        val result = DatasetExport.export(context, root, uri, io = Dispatchers.Unconfined)
        assertNotNull(result)
        assertEquals(1, result!!.files)

        val entries = mutableListOf<String>()
        ZipInputStream(ByteArrayInputStream(zipBytes.toByteArray())).use { zis ->
            while (true) {
                val entry = zis.nextEntry ?: break
                entries += entry.name
            }
        }
        assertTrue(entries.any { it.endsWith(".jpg") })
        assertTrue(entries.contains(DatasetCaptureStore.INDEX_FILE))
        assertFalse("Export must never pack .exported marker", entries.any { it.endsWith(DatasetCaptureStore.EXPORTED_MARKER) })
        assertFalse("Export must never pack hidden .tmp files", entries.any { it.contains(".inprogress") })
    }
}
