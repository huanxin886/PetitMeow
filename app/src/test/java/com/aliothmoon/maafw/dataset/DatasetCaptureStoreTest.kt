package com.aliothmoon.maafw.dataset

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.media.EncodedScreenshot
import com.aliothmoon.maafw.media.OutputImageFormat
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
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.ZipInputStream
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonObject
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
    private lateinit var ephemeralRoot: File

    @Before
    fun setUp() {
        root = createTempDirectory("dataset-capture").toFile()
        ephemeralRoot = createTempDirectory("dataset-ephemeral").toFile()
    }

    @After
    fun tearDown() {
        root.deleteRecursively()
        ephemeralRoot.deleteRecursively()
    }

    private fun store(
        windowMs: Long = 10_000L,
        maxPerRun: Int = DatasetCaptureStore.MAX_PER_RUN,
        maxPerCategory: Int = DatasetCaptureStore.MAX_PER_CATEGORY_PER_RUN,
        maxTotalBytes: Long = DatasetCaptureStore.MAX_TOTAL_BYTES,
        maxFrameBytes: Int = DatasetCaptureStore.MAX_FRAME_BYTES,
        now: () -> Long = { 1_000L },
        encodeFrame: (ByteArray) -> EncodedScreenshot? = { raw ->
            EncodedScreenshot(
                bytes = raw.copyOf(),
                mimeType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                ext = "jpg",
            )
        },
    ) = DatasetCaptureStore(
        rootDir = root,
        clock = now,
        throttleWindowMs = windowMs,
        maxPerRun = maxPerRun,
        maxPerCategoryPerRun = maxPerCategory,
        maxTotalBytes = maxTotalBytes,
        maxFrameBytes = maxFrameBytes,
        encodeFrame = encodeFrame,
        ephemeralDirProvider = { ephemeralRoot },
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
            """@@PETIT:SHOT@@ {"event":"hud","stage":"idle_check","tag":"hud_1"}""" to RuntimeShotCategory.HUD,
            """@@PETIT:SHOT@@ {"event":"hud_icon_tiny","stage":"icon_cls","tag":"hud_2"}""" to RuntimeShotCategory.HUD,
        )
        assertEquals(13, RuntimeShotCategory.entries.size)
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
    fun `enforces in-memory bottom-right UID blackout without ever creating dot-staging raw files`() = runTest {
        val width = 128
        val height = 72
        val white = 0xFFFFFFFF.toInt()
        val black = 0xFF000000.toInt()
        val rawPixelsBuf = ByteBuffer.allocate(width * height * 4).apply {
            repeat(width * height) { putInt(white) }
        }.array()

        val uidMaskingProcessor: (ByteArray) -> EncodedScreenshot? = { rawBytes ->
            // 内存涂黑期间，datasets/.staging 与 pending 均不得出现任何原图文件
            assertFalse(
                "Legacy .staging dir must NEVER be created",
                File(root, DatasetCaptureStore.STAGING_DIR).exists(),
            )
            assertTrue(
                "Ephemeral IPC temp file must already be deleted before masking starts",
                ephemeralRoot.listFiles().orEmpty().isEmpty(),
            )
            val pixels = IntArray(width * height)
            val inBuf = ByteBuffer.wrap(rawBytes)
            for (i in pixels.indices) pixels[i] = inBuf.getInt()
            val masked = RunDiagnosticsStore.maskPixelsBottomRightUid(pixels, width, height)
            val outBuf = ByteBuffer.allocate(masked.size * 4)
            for (px in masked) outBuf.putInt(px)
            EncodedScreenshot(
                bytes = outBuf.array(),
                mimeType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                ext = "jpg",
            )
        }

        // 1) 纯内存路径：零临时文件、100% 内存涂黑后才落盘
        val s = store(windowMs = 0L, encodeFrame = uidMaskingProcessor)
        val frame = s.captureFromBytes("run_mem", shot(event = "turnaround", tag = "u1"), rawPixelsBuf)
        assertNotNull(frame)
        assertEquals("turnaround", frame!!.category)
        assertEquals(DatasetCaptureStore.CONTENT_TYPE_JPEG, frame.contentType)
        assertEquals(64, frame.sha256.length)
        assertFalse(File(root, DatasetCaptureStore.STAGING_DIR).exists())

        val rect = UidMasker.uidRectPx(width, height) // [x, y, w, h]
        val savedBuf = ByteBuffer.wrap(frame.imageBytes)
        val persistedPixels = IntArray(width * height) { savedBuf.getInt() }
        for (y in rect[1] until height) {
            for (x in rect[0] until width) {
                assertEquals("UID pixel ($x,$y) must be black", black, persistedPixels[y * width + x])
            }
        }
        assertEquals("Non-UID pixel (0,0) remains intact", white, persistedPixels[0])
        assertArrayEquals(frame.imageBytes, frame.file.readBytes())

        // 2) IPC 回调路径：瞬时中转文件位于 datasets 外，读入内存后立即销毁，datasets/.staging 永不创建
        val ipcFrame = s.captureFrame("run_ipc", shot(event = "cast", tag = "c1"), { path ->
            assertFalse("IPC exchange file must not live under datasets/.staging", path.contains(".staging"))
            File(path).apply { parentFile?.mkdirs() }.writeBytes(rawPixelsBuf)
            true
        })
        assertNotNull(ipcFrame)
        assertFalse(File(root, DatasetCaptureStore.STAGING_DIR).exists())
        assertTrue(ephemeralRoot.listFiles().orEmpty().isEmpty())

        // 3) 涂黑失败或体积超限时安全丢弃，不占配额且不留任何文件
        val failingMaskStore = store(windowMs = 0L, maxPerRun = 1, encodeFrame = { null })
        assertNull(failingMaskStore.captureFromBytes("run_fail_mask", shot(event = "cast", tag = "c2"), rawPixelsBuf))
        assertEquals(0, failingMaskStore.stats("run_fail_mask").saved)
        assertFalse(File(root, DatasetCaptureStore.STAGING_DIR).exists())
        val pendingFailDir = File(root, "${DatasetCaptureStore.PENDING_DIR}/run_fail_mask")
        assertTrue(pendingFailDir.walkTopDown().none { it.isFile })

        val oversizedStore = store(
            windowMs = 0L,
            maxFrameBytes = 64,
            encodeFrame = {
                EncodedScreenshot(
                    bytes = ByteArray(65) { 0x33 },
                    mimeType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                    ext = "jpg",
                )
            },
        )
        assertNull(oversizedStore.captureFromBytes("run_over", shot(event = "fish", tag = "f1"), rawPixelsBuf))
        assertEquals(0, oversizedStore.stats("run_over").saved)
    }

    @Test
    fun `lightweight compression caps longest side to 960px, walks quality 78-66-54-42, and stays within target cap`() {
        assertEquals(960 to 540, DatasetCaptureStore.scaleDimensionsToMaxLongSide(1920, 1080))
        assertEquals(436 to 960, DatasetCaptureStore.scaleDimensionsToMaxLongSide(720, 1584))
        assertEquals(640 to 360, DatasetCaptureStore.scaleDimensionsToMaxLongSide(640, 360))

        val attempts = mutableListOf<Triple<Int, Int, Int>>()
        val targetBytes = DatasetCaptureStore.MAX_FRAME_BYTES // 112 KiB
        assertTrue(targetBytes in (80 * 1024)..(120 * 1024))
        assertTrue(targetBytes < DatasetCaptureStore.BACKEND_MAX_FRAME_BYTES)

        val encoded = DatasetCaptureStore.selectLightCompressedPayload(
            width = 1920,
            height = 1080,
            targetMaxBytes = targetBytes,
        ) { w, h, q ->
            attempts += Triple(w, h, q)
            // 首次降分辨率（720x405）在 q=54 时压到 112 KiB 以内
            val simulated = ((w.toLong() * h * q) / 150L).toInt()
            ByteArray(simulated)
        }
        assertNotNull(encoded)
        assertTrue("Encoded bytes (${encoded!!.size}) must stay <= $targetBytes", encoded.size <= targetBytes)
        assertEquals(Triple(960, 540, 78), attempts[0])
        assertEquals(Triple(960, 540, 66), attempts[1])
        assertEquals(Triple(960, 540, 54), attempts[2])
        assertEquals(Triple(960, 540, 42), attempts[3])
        assertEquals(Triple(720, 405, 78), attempts[4])

        // 实在压不下时安全返回 null 丢弃，绝不超限发送
        val dropped = DatasetCaptureStore.selectLightCompressedPayload(
            width = 1280,
            height = 720,
            targetMaxBytes = targetBytes,
        ) { _, _, _ ->
            ByteArray(targetBytes + 1)
        }
        assertNull(dropped)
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
    fun `captures all 6 categories with scrubbed metadata and exports clean local SAF ZIP`() = runTest {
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
        val captured = sixShots.map { item ->
            s.captureFrame("run_six", item, writeBytesFrame(128), dynamicSecrets = listOf("MySuperSecret42"))!!
        }
        assertEquals(
            setOf("stuck", "fishing", "fish", "cast", "turnaround", "pier_bypass"),
            captured.map { it.category }.toSet(),
        )

        // Manual SAF ZIP export still packs all 6 masked images + scrubbed run_meta.jsonl & index.jsonl
        val exportOut = ByteArrayOutputStream()
        val exportRes = DatasetExport.exportToStream(root, exportOut)
        assertNotNull(exportRes)
        assertEquals(6, exportRes!!.files)
        assertTrue(exportOut.size() > 0)

        val entries = LinkedHashMap<String, ByteArray>()
        ZipInputStream(ByteArrayInputStream(exportOut.toByteArray())).use { zis ->
            var entry = zis.nextEntry
            while (entry != null) {
                entries[entry.name] = zis.readBytes()
                zis.closeEntry()
                entry = zis.nextEntry
            }
        }
        val indexText = entries[DatasetCaptureStore.INDEX_FILE]!!.toString(Charsets.UTF_8)
        listOf("12345678", "99887766", "tok_secret_999", "192.168.10.25", "10.0.0.8", "/sdcard/secret.png", "MySuperSecret42")
            .forEach { secret ->
                assertFalse("Sensitive string leaked in index.jsonl: $secret", indexText.contains(secret))
            }
        val firstLineObj = Json.parseToJsonElement(indexText.lineSequence().first { it.isNotBlank() }).jsonObject
        assertTrue(firstLineObj["uid_masked"]!!.jsonPrimitive.boolean)
        assertEquals(1, s.cleanupExported())
    }

    @Test
    fun `enforces strict FIFO disk quota eviction well below old 2 GiB ceiling`() = runTest {
        assertEquals(128L * 1024 * 1024, DatasetCaptureStore.MAX_TOTAL_BYTES)
        assertEquals(48, DatasetCaptureStore.MAX_PER_RUN)

        var now = 1_000L
        val quotaBytes = 1_800L
        val s = store(windowMs = 0L, maxTotalBytes = quotaBytes, now = { now })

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
    fun `bus streams each captured frame immediately and revokes plus clears queue on opt-out`() =
        runTest(UnconfinedTestDispatcher()) {
            val consent = AtomicBoolean(false)
            val streamedFrames = CopyOnWriteArrayList<DatasetCaptureStore.CapturedFrame>()
            val revokeCalls = AtomicInteger(0)

            DatasetCaptureBus.resetForTest(
                testRootDir = root,
                testScope = backgroundScope,
                testDispatcher = UnconfinedTestDispatcher(testScheduler),
                testStoreFactory = { dir ->
                    DatasetCaptureStore(
                        rootDir = dir,
                        throttleWindowMs = 0L,
                        encodeFrame = { raw ->
                            EncodedScreenshot(
                                bytes = raw.copyOf(),
                                mimeType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                                ext = "jpg",
                            )
                        },
                        ephemeralDirProvider = { ephemeralRoot },
                    )
                },
            )
            DatasetCaptureBus.consentProvider = { consent.get() }
            DatasetCaptureBus.frameUploader = { frame ->
                streamedFrames += frame
                true
            }
            DatasetCaptureBus.onRevoke = {
                revokeCalls.incrementAndGet()
            }

            // 1) Consent OFF -> begin & onShotLine capture nothing and stream nothing
            DatasetCaptureBus.begin("run_off", writeBytesFrame(64))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"turnaround","stage":"s","tag":"t"}"""))
            DatasetCaptureBus.end()
            advanceUntilIdle()
            assertTrue(streamedFrames.isEmpty())
            assertTrue(DatasetCaptureStore(root).pendingRuns().isEmpty())

            // 2) Consent ON -> frame streams IMMEDIATELY before end() is even called
            consent.set(true)
            DatasetCaptureBus.begin("run_stream", writeBytesFrame(96))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"pier_bypass","stage":"bypass_enter","tag":"pb"}"""))
            advanceUntilIdle()
            assertEquals("Frame must be streamed immediately on capture without waiting for end()", 1, streamedFrames.size)
            assertEquals("pier_bypass", streamedFrames.single().category)
            assertEquals("run_stream", streamedFrames.single().runId)
            assertEquals(96, streamedFrames.single().imageBytes.size)
            assertFalse(File(root, DatasetCaptureStore.STAGING_DIR).exists())

            // 3) Revoke immediately invokes onRevoke and clears all pending local files
            consent.set(false)
            DatasetCaptureBus.revokeAndClearQueue()
            advanceUntilIdle()

            assertEquals(1, revokeCalls.get())
            assertTrue("Pending queue must be cleared on revoke", DatasetCaptureStore(root).pendingRuns().isEmpty())
            assertFalse(File(root, DatasetCaptureStore.STAGING_DIR).exists())
            assertTrue(ephemeralRoot.listFiles().orEmpty().isEmpty())
        }

    @Test
    fun `event names are sanitized into safe path segments and legacy staging dirs are purged`() = runTest {
        val legacyStaging = File(root, DatasetCaptureStore.STAGING_DIR).apply { mkdirs() }
        File(legacyStaging, ".raw_legacy.png.tmp").writeBytes(byteArrayOf(1, 2, 3))

        val s = store(now = { 1_000L })
        val frame = s.captureFrame("run1", shot(event = "../evil name"), writeBytesFrame())
        assertNotNull(frame)
        val rel = frame!!.file.relativeTo(root).invariantSeparatorsPath
        assertFalse("Event name must not traverse directories", rel.contains(".."))
        assertTrue(rel.contains("pending/run1/"))
        assertEquals("Non-whitelisted event must have empty wire category", "", frame.category)
        assertFalse("Legacy .staging dir must be swept away", legacyStaging.exists())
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

        val result = DatasetExport.export(context, root, uri, Dispatchers.Unconfined)
        assertNotNull(result)
        assertEquals(1, result!!.files)
        assertEquals(1, result.runs)

        val names = mutableListOf<String>()
        ZipInputStream(ByteArrayInputStream(zipBytes.toByteArray())).use { zis ->
            var e = zis.nextEntry
            while (e != null) {
                names += e.name
                e = zis.nextEntry
            }
        }
        assertTrue(names.any { it.endsWith(".jpg") && !it.substringAfterLast('/').startsWith(".") })
        assertTrue(names.none { it.contains(".inprogress") || it.contains(".exported") })
    }

    @Test
    fun `parses and stores all 5 new vision telemetry categories with structured tags cleanly`() = runTest {
        val cases = listOf(
            Triple(
                """@@PETIT:SHOT@@ {"event":"white_line","stage":"route_lost","tag":"model:inland_seg_v7|reason:route_lost"}""",
                RuntimeShotCategory.WHITE_LINE,
                "model:inland_seg_v7|reason:route_lost",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"inland_seg","stage":"seg_fg_drop","tag":"model:inland_seg_v7|reason:hard"}""",
                RuntimeShotCategory.INLAND_SEG,
                "model:inland_seg_v7|reason:hard",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"coastal_seg","stage":"seg_uncertainty","tag":"model:coastal_seg|reason:hard"}""",
                RuntimeShotCategory.COASTAL_SEG,
                "model:coastal_seg|reason:hard",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"beachcombing","stage":"det_borderline","tag":"model:beachcombing_det_crop|reason:uniform"}""",
                RuntimeShotCategory.BEACHCOMBING,
                "model:beachcombing_det_crop|reason:uniform",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"woodcut","stage":"uniform_sample","tag":"model:chop_viewgen_seg|reason:uniform"}""",
                RuntimeShotCategory.WOODCUT,
                "model:chop_viewgen_seg|reason:uniform",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"backpack","stage":"slot_uncertain","tag":"model:backpack_item|reason:hard"}""",
                RuntimeShotCategory.BACKPACK,
                "model:backpack_item|reason:hard",
            ),
            Triple(
                """@@PETIT:SHOT@@ {"event":"hud","stage":"hud_uncertain","tag":"model:hud_icon_tiny|reason:hard"}""",
                RuntimeShotCategory.HUD,
                "model:hud_icon_tiny|reason:hard",
            ),
        )
        assertEquals(13, RuntimeShotCategory.entries.size)
        assertEquals(RuntimeShotCategory.HUD, RuntimeShotCategory.fromRawEvent("hud"))
        assertEquals(RuntimeShotCategory.HUD, RuntimeShotCategory.fromRawEvent("hud_icon_tiny"))
        assertEquals(RuntimeShotCategory.BACKPACK, RuntimeShotCategory.fromRawEvent("backpack"))
        assertEquals(RuntimeShotCategory.BACKPACK, RuntimeShotCategory.fromRawEvent("backpack_item"))
        assertEquals(RuntimeShotCategory.BACKPACK, RuntimeShotCategory.fromRawEvent("flower_dock"))
        assertEquals(
            RuntimeShotCategory.BACKPACK,
            parsePetitShotLine("""@@PETIT:SHOT@@ {"event":"flower_dock","stage":"dock_scan","tag":"model:backpack_item|reason:uniform"}""")?.category,
        )

        val s = store(windowMs = 10_000L, now = { 10_000L })
        for ((line, expectedCat, expectedTag) in cases) {
            assertTrue(isPetitShotLine(line))
            val parsed = parsePetitShotLine(line)
            assertNotNull("Must parse new category line: $line", parsed)
            assertEquals(expectedCat, parsed!!.category)
            assertEquals(expectedCat.wireName, parsed.event)
            assertEquals(expectedTag, parsed.tag)

            val frame = s.captureFrame("run_v11", parsed, writeBytesFrame(128))
            assertNotNull("Store must capture new category ${expectedCat.wireName}", frame)
            assertEquals(expectedCat.wireName, frame!!.category)
            assertEquals(expectedTag, frame.tag)
            // 文件名中非法路径符（:/|）已转换为安全下划线，且完整保留模型名与原因
            assertFalse(frame.file.name.contains(':'))
            assertFalse(frame.file.name.contains('|'))
            assertTrue(frame.file.name.contains("reason_"))
        }

        // 同一分类下不同 structured tag（hard vs uniform）各自独立节流不互相阻断
        val hardShot = parsePetitShotLine(
            """@@PETIT:SHOT@@ {"event":"coastal_seg","stage":"seg_fg_drop","tag":"model:beach_seg|reason:hard"}""",
        )!!
        val uniformShot = parsePetitShotLine(
            """@@PETIT:SHOT@@ {"event":"coastal_seg","stage":"uniform_sample","tag":"model:beach_seg|reason:uniform"}""",
        )!!
        assertNotNull(s.captureFrame("run_v11", hardShot, writeBytesFrame(128)))
        assertNull("Duplicate structured tag in throttle window must be throttled",
            s.captureFrame("run_v11", hardShot, writeBytesFrame(128)))
        assertNotNull("Distinct structured tag (uniform vs hard) must not be blocked",
            s.captureFrame("run_v11", uniformShot, writeBytesFrame(128)))
    }

    @Test
    fun `persists webp frames with dynamic extension and mime, exports in SAF ZIP, and fails closed on mime-ext mismatch`() =
        runTest(UnconfinedTestDispatcher()) {
            val webpBytes = byteArrayOf(
                'R'.code.toByte(), 'I'.code.toByte(), 'F'.code.toByte(), 'F'.code.toByte(),
                0x20, 0x00, 0x00, 0x00,
                'W'.code.toByte(), 'E'.code.toByte(), 'B'.code.toByte(), 'P'.code.toByte(),
                'V'.code.toByte(), 'P'.code.toByte(), '8'.code.toByte(), ' '.code.toByte(),
            )
            val webpStore = store(
                windowMs = 0L,
                now = { 20_000L },
                encodeFrame = {
                    EncodedScreenshot(
                        bytes = webpBytes,
                        mimeType = DatasetCaptureStore.CONTENT_TYPE_WEBP,
                        ext = "webp",
                    )
                },
            )
            val frame = webpStore.captureFromBytes(
                runId = "run_webp",
                shot = shot(event = "coastal_seg", stage = "seg_fg_drop", tag = "webp_ok"),
                rawBytes = ByteArray(32) { 0x11 },
            )
            assertNotNull(frame)
            assertEquals(DatasetCaptureStore.CONTENT_TYPE_WEBP, frame!!.contentType)
            assertEquals("0001_webp_ok.webp", frame.file.name)
            assertArrayEquals(webpBytes, frame.imageBytes)
            assertArrayEquals(webpBytes, frame.file.readBytes())

            // index.jsonl 记录动态 content_type 且 SAF ZIP 正常打包 .webp
            val exportOut = ByteArrayOutputStream()
            val exportResult = DatasetExport.exportToStream(root, exportOut)
            assertNotNull(exportResult)
            assertEquals(1, exportResult!!.files)
            val zipEntries = LinkedHashMap<String, ByteArray>()
            ZipInputStream(ByteArrayInputStream(exportOut.toByteArray())).use { zis ->
                var entry = zis.nextEntry
                while (entry != null) {
                    zipEntries[entry.name] = zis.readBytes()
                    zis.closeEntry()
                    entry = zis.nextEntry
                }
            }
            assertTrue(zipEntries.keys.any { it.endsWith("0001_webp_ok.webp") })
            val indexLine = zipEntries[DatasetCaptureStore.INDEX_FILE]!!.toString(Charsets.UTF_8)
                .lineSequence()
                .first { it.isNotBlank() }
            assertEquals(
                DatasetCaptureStore.CONTENT_TYPE_WEBP,
                Json.parseToJsonElement(indexLine).jsonObject["content_type"]!!.jsonPrimitive.content,
            )

            // DatasetCaptureBus 透传 WebP CapturedFrame
            val streamed = CopyOnWriteArrayList<DatasetCaptureStore.CapturedFrame>()
            DatasetCaptureBus.resetForTest(
                testRootDir = root,
                testScope = backgroundScope,
                testDispatcher = UnconfinedTestDispatcher(testScheduler),
                testStoreFactory = { dir ->
                    DatasetCaptureStore(
                        rootDir = dir,
                        throttleWindowMs = 0L,
                        encodeFrame = {
                            EncodedScreenshot(
                                bytes = webpBytes,
                                mimeType = DatasetCaptureStore.CONTENT_TYPE_WEBP,
                                ext = "webp",
                            )
                        },
                        ephemeralDirProvider = { ephemeralRoot },
                    )
                },
            )
            DatasetCaptureBus.consentProvider = { true }
            DatasetCaptureBus.frameUploader = { captured ->
                streamed += captured
                true
            }
            DatasetCaptureBus.begin("run_bus_webp", writeBytesFrame(32))
            assertTrue(DatasetCaptureBus.onShotLine("""@@PETIT:SHOT@@ {"event":"woodcut","stage":"uniform","tag":"w1"}"""))
            advanceUntilIdle()
            assertEquals(1, streamed.size)
            assertEquals(DatasetCaptureStore.CONTENT_TYPE_WEBP, streamed.single().contentType)
            assertTrue(streamed.single().file.name.endsWith(".webp"))
            assertArrayEquals(webpBytes, streamed.single().imageBytes)

            // 大小写规范化校验
            assertEquals(
                OutputImageFormat.WEBP_LOSSY,
                DatasetCaptureStore.validateEncodedFormat(EncodedScreenshot(webpBytes, " IMAGE/WEBP ", " WEBP ")),
            )
            assertEquals(
                OutputImageFormat.JPEG,
                DatasetCaptureStore.validateEncodedFormat(EncodedScreenshot(webpBytes, "image/jpeg", "jpg")),
            )

            // mime/ext 不一致、非白名单格式或路径穿越必须 fail-closed 丢弃，不留文件且回滚配额
            val invalidPairs = listOf(
                DatasetCaptureStore.CONTENT_TYPE_WEBP to "jpg",
                DatasetCaptureStore.CONTENT_TYPE_JPEG to "webp",
                "image/png" to "png",
                DatasetCaptureStore.CONTENT_TYPE_WEBP to "../webp",
                "" to "jpg",
                DatasetCaptureStore.CONTENT_TYPE_JPEG to "",
            )
            invalidPairs.forEachIndexed { idx, (mime, ext) ->
                val runId = "run_bad_$idx"
                val badStore = store(
                    windowMs = 0L,
                    encodeFrame = { EncodedScreenshot(webpBytes, mime, ext) },
                )
                assertNull(
                    "Mismatched or unsupported ($mime, $ext) must be rejected fail-closed",
                    badStore.captureFromBytes(runId, shot(event = "stuck", tag = "bad_$idx"), ByteArray(16) { 0x22 }),
                )
                assertEquals(0, badStore.stats(runId).saved)
                val badDir = File(root, "${DatasetCaptureStore.PENDING_DIR}/$runId")
                assertTrue(badDir.walkTopDown().none { it.isFile })
            }
        }

    @Test
    fun `priority categories beachcombing and woodcut get 16-frame cap and 6s throttle by default while custom overrides are respected`() =
        runTest {
            assertEquals(setOf("beachcombing", "woodcut"), DatasetCaptureStore.PRIORITY_CATEGORIES)
            assertEquals(16, DatasetCaptureStore.MAX_PRIORITY_CATEGORY_PER_RUN)
            assertEquals(6_000L, DatasetCaptureStore.PRIORITY_THROTTLE_WINDOW_MS)
            assertEquals(8, DatasetCaptureStore.MAX_PER_CATEGORY_PER_RUN)
            assertEquals(10_000L, DatasetCaptureStore.THROTTLE_WINDOW_MS)

            var now = 10_000L
            val defaultStore = store(now = { now })

            // 1) 优先类 beachcombing：5s 内节流，满 6s 放行；常规类 backpack：6s 仍节流，满 10s 放行
            assertNotNull(defaultStore.capture("run_prio", shot(event = "beachcombing", tag = "same"), writeBytesFrame()))
            assertNotNull(defaultStore.capture("run_prio", shot(event = "backpack", tag = "same"), writeBytesFrame()))

            now += 5_000L
            assertNull(defaultStore.capture("run_prio", shot(event = "beachcombing", tag = "same"), writeBytesFrame()))
            assertNull(defaultStore.capture("run_prio", shot(event = "backpack", tag = "same"), writeBytesFrame()))

            now += 1_000L // +6s
            assertNotNull("Priority category must pass at 6s window", defaultStore.capture("run_prio", shot(event = "beachcombing", tag = "same"), writeBytesFrame()))
            assertNull("Regular category must stay throttled at 6s", defaultStore.capture("run_prio", shot(event = "backpack", tag = "same"), writeBytesFrame()))

            now += 4_000L // +10s
            assertNotNull("Regular category must pass at 10s window", defaultStore.capture("run_prio", shot(event = "backpack", tag = "same"), writeBytesFrame()))

            // 2) 单轮配额隔离：beachcombing=16, woodcut=16, backpack=8, fish=8 -> 合计 48 满额
            for (i in 2 until 16) {
                assertNotNull("beachcombing slot #$i", defaultStore.capture("run_prio", shot(event = "beachcombing", tag = "b_$i"), writeBytesFrame()))
            }
            assertNull("beachcombing must cap at 16", defaultStore.capture("run_prio", shot(event = "beachcombing", tag = "b_overflow"), writeBytesFrame()))

            for (i in 0 until 16) {
                assertNotNull("woodcut slot #$i", defaultStore.capture("run_prio", shot(event = "woodcut", tag = "w_$i"), writeBytesFrame()))
            }
            assertNull("woodcut must cap at 16", defaultStore.capture("run_prio", shot(event = "woodcut", tag = "w_overflow"), writeBytesFrame()))

            for (i in 2 until 8) {
                assertNotNull("backpack slot #$i", defaultStore.capture("run_prio", shot(event = "backpack", tag = "bp_$i"), writeBytesFrame()))
            }
            assertNull("Regular category backpack must cap at 8", defaultStore.capture("run_prio", shot(event = "backpack", tag = "bp_overflow"), writeBytesFrame()))

            for (i in 0 until 8) {
                assertNotNull("fish slot #$i", defaultStore.capture("run_prio", shot(event = "fish", tag = "f_$i"), writeBytesFrame()))
            }
            assertEquals(48, defaultStore.stats("run_prio").saved)
            assertNull("Per-run cap 48 must block additional categories", defaultStore.capture("run_prio", shot(event = "stuck", tag = "s_over"), writeBytesFrame()))

            // 3) 显式自定义 maxPerCategory / throttleWindowMs 必须严格尊重调用方传参
            var customNow = 50_000L
            val customStore = store(windowMs = 15_000L, maxPerCategory = 2, now = { customNow })
            assertNotNull(customStore.capture("run_custom", shot(event = "beachcombing", tag = "t"), writeBytesFrame()))
            customNow += 6_000L
            assertNull("Custom 15s window must override priority 6s window", customStore.capture("run_custom", shot(event = "beachcombing", tag = "t"), writeBytesFrame()))
            customNow += 9_000L
            assertNotNull(customStore.capture("run_custom", shot(event = "beachcombing", tag = "t"), writeBytesFrame()))
            assertNull("Custom cap=2 must override priority cap=16", customStore.capture("run_custom", shot(event = "beachcombing", tag = "t2"), writeBytesFrame()))
        }

    @Test
    fun `propagates scrubbed shot meta onto CapturedFrame without leaking secrets and honors equals-hashCode`() =
        runTest {
            val s = store(windowMs = 0L, now = { 8_000L })
            val dirtyMeta = buildJsonObject {
                put("model", "backpack_item")
                put("ep", "ncnn")
                put("conf", 0.62)
                put("uid", "88776655")
                put("client_ip", "192.168.1.99")
                put("note", "token=tok_abc_123 TopSecretPwd99")
            }
            val frame = s.captureFrame(
                runId = "run_meta",
                shot = shot(event = "backpack", stage = "slot_uncertain", tag = "model:backpack_item|reason:hard", meta = dirtyMeta),
                saveCurrentFrame = writeBytesFrame(96),
                dynamicSecrets = listOf("TopSecretPwd99"),
            )
            assertNotNull(frame)
            val meta = frame!!.meta
            assertNotNull("Scrubbed meta must be attached to CapturedFrame", meta)
            assertEquals("backpack_item", meta!!["model"]!!.jsonPrimitive.content)
            assertEquals("ncnn", meta["ep"]!!.jsonPrimitive.content)
            assertEquals(DatasetCaptureStore.REDACTED_IP, meta["client_ip"]!!.jsonPrimitive.content)
            val metaStr = meta.toString()
            listOf("88776655", "192.168.1.99", "tok_abc_123", "TopSecretPwd99").forEach { secret ->
                assertFalse("CapturedFrame.meta must not leak $secret: $metaStr", metaStr.contains(secret))
            }

            // equals / hashCode 必须把 meta 纳入比较
            val sameCopy = frame.copy(meta = buildJsonObject {
                meta.forEach { (k, v) -> put(k, v) }
            })
            val diffMetaCopy = frame.copy(meta = buildJsonObject { put("model", "other") })
            assertEquals(frame, sameCopy)
            assertEquals(frame.hashCode(), sameCopy.hashCode())
            assertFalse(frame == diffMetaCopy)
            assertFalse(frame == frame.copy(meta = null))
        }
}
