package com.aliothmoon.maafw.log

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.telemetry.DiagnosticLogTail
import com.aliothmoon.maafw.telemetry.LogEvidenceSource
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.zip.GZIPOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import kotlin.io.path.createTempDirectory

class MaafwV6GzipLogTest {

    private lateinit var base: File

    @Before
    fun setUp() {
        base = createTempDirectory("maafw-v6-gzip").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    private fun writeGzip(relativePath: String, content: String): File =
        File(base, relativePath).apply {
            parentFile?.mkdirs()
            GZIPOutputStream(FileOutputStream(this)).use { gz ->
                gz.write(content.toByteArray(Charsets.UTF_8))
            }
        }

    private fun service(secrets: List<String> = emptyList()): LogExportService = LogExportService(
        context = mockk<Context>(relaxed = true),
        baseDir = { base },
        roots = { listOf(File(base, "log")) },
        deviceInfo = { "device snapshot" },
        secrets = { secrets },
        debugMode = { false },
    )

    @Test
    fun `readBoundedTail reads normal log gz and enforces decompression byte cap`() {
        val small = writeGzip("log/small.log.gz", "line1\nline2\nline3\n")
        val smallResult = GzipLogSupport.readBoundedTail(small, maxTailBytes = 1024, maxDecompressedBytes = 4096)
        assertFalse(smallResult.truncated)
        assertTrue(smallResult.text.contains("line1"))
        assertTrue(smallResult.text.contains("line3"))

        // Simulate a highly compressible gzip payload exceeding maxDecompressedBytes
        val repeated = buildString {
            repeat(500) { i -> append("row-$i-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n") }
        }
        val bombLike = writeGzip("log/large.log.gz", repeated)
        val capped = GzipLogSupport.readBoundedTail(
            file = bombLike,
            maxTailBytes = 512,
            maxDecompressedBytes = 4096L,
            maxLines = 5,
        )
        assertTrue("Expected truncation flag when hitting decompression/line cap", capped.truncated)
        assertTrue("Retained bytes must stay within tail cap", capped.rawBytes <= 512L)
        assertTrue("Retained lines must stay within line cap", capped.text.lines().size <= 5)
    }

    @Test(expected = IOException::class)
    fun `readBoundedTail throws IOException on corrupt gzip`() {
        val corrupt = File(base, "log/corrupt.log.gz").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x1f, 0x00, 0x7f, 0x42))
        }
        GzipLogSupport.readBoundedTail(corrupt, maxTailBytes = 1024)
    }

    @Test
    fun `export always redacts log gz even when dynamic secrets list is empty`() = runTest {
        writeGzip(
            "log/maafw.bak.2026.10.08-10.34.10.978.log.gz",
            "token=secret1234\nUID: 102863335 ip=192.168.1.42:5555\nok line\n",
        )
        File(base, "log/maafw.bak.2026.10.08-10.35.00.000.log.gz.tmp").apply {
            parentFile?.mkdirs()
            writeText("half written")
        }

        val zipEmptySecrets = service(secrets = emptyList()).exportZip()!!
        ZipFile(zipEmptySecrets).use { archive ->
            assertEquals("Raw unredacted .log.gz must not bypass redaction", null, archive.getEntry("log/maafw.bak.2026.10.08-10.34.10.978.log.gz"))
            val plainEntry = archive.getEntry("log/maafw.bak.2026.10.08-10.34.10.978.log")
            assertNotNull("Redacted .log.gz should always be unpacked and written as plain .log", plainEntry)
            val body = archive.getInputStream(plainEntry).readBytes().decodeToString()
            assertFalse("Token must be redacted even when secrets is empty", "secret1234" in body)
            assertFalse("UID must be redacted even when secrets is empty", "102863335" in body)
            assertFalse("IP must be redacted even when secrets is empty", "192.168.1.42" in body)
            assertTrue("Expected intact non-secret text", "ok line" in body)
            assertEquals(null, archive.getEntry("log/maafw.bak.2026.10.08-10.35.00.000.log.gz.tmp"))
        }

        val zipRedacted = service(secrets = listOf("secret1234")).exportZip()!!
        ZipFile(zipRedacted).use { archive ->
            val plainEntry = archive.getEntry("log/maafw.bak.2026.10.08-10.34.10.978.log")
            assertNotNull("Redacted .log.gz should be written as plain .log entry", plainEntry)
            val body = archive.getInputStream(plainEntry).readBytes().decodeToString()
            assertFalse("Secret must be redacted", "secret1234" in body)
            assertTrue("Expected masked placeholder", "***" in body)
            assertTrue("Expected intact non-secret text", "ok line" in body)
        }
    }

    @Test
    fun `export gracefully skips corrupt log gz when redaction is active`() = runTest {
        File(base, "log/maafw.log").apply {
            parentFile?.mkdirs()
            writeText("healthy log\n")
        }
        File(base, "log/maafw.bak.2026.10.08-10.34.10.978.log.gz").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x00, 0x01, 0x02, 0x03))
        }

        val zip = service(secrets = listOf("secret1234")).exportZip()!!
        ZipFile(zip).use { archive ->
            assertNotNull(archive.getEntry("log/maafw.log"))
            val skipped = archive.getEntry("export_skipped.txt")
            assertNotNull("Corrupt .log.gz should be listed in export_skipped.txt", skipped)
            val text = archive.getInputStream(skipped).readBytes().decodeToString()
            assertTrue(text.contains("maafw.bak.2026.10.08-10.34.10.978.log.gz"))
        }
    }

    @Test
    fun `diagnostic log tail reads log gz falls back on plain log skips tmp and degrades on corrupt gz`() {
        val logDir = File(base, "log").apply { mkdirs() }
        assertTrue(DiagnosticLogTail.isTextLogFile(File(logDir, "maafw.bak.2026.10.08-10.34.10.978.log.gz")))
        assertFalse(DiagnosticLogTail.isTextLogFile(File(logDir, "maafw.bak.2026.10.08-10.34.10.978.log.tmp")))
        assertFalse(DiagnosticLogTail.isTextLogFile(File(logDir, "maafw.bak.2026.10.08-10.34.10.978.log.gz.tmp")))
        assertFalse(DiagnosticLogTail.isTextLogFile(File(logDir, "archive.tar.gz")))

        val sources = listOf(LogEvidenceSource(root = logDir))
        val startedAt = System.currentTimeMillis() - 10_000L
        val start = DiagnosticLogTail.captureStart(sources, startedAt = startedAt)

        // Write a healthy plain .log, a healthy .log.gz, a corrupt .log.gz, and a .tmp file
        File(logDir, "maafw.log").writeText("[INF] plain current log\n")
        writeGzip("log/maafw.bak.2026.10.08-10.34.10.978.log.gz", "[ERR] rotated gzip failure detail\n")
        File(logDir, "maafw.bak.2026.10.08-10.35.00.000.log.gz").writeBytes(byteArrayOf(0x1f, 0x00, 0x11))
        File(logDir, "maafw.bak.2026.10.08-10.36.00.000.log.tmp").writeText("half-written-tmp\n")

        val result = DiagnosticLogTail.captureEnd(start).use { selection ->
            DiagnosticLogTail.readLogs(selection)
        }

        val bySource = result.entries.associateBy { it.source }
        assertTrue("Plain maafw.log must be read", bySource["maafw.log"]?.content?.contains("plain current log") == true)
        assertTrue(
            "Valid .log.gz must be read",
            bySource["maafw.bak.2026.10.08-10.34.10.978.log.gz"]?.content?.contains("rotated gzip failure detail") == true,
        )
        assertFalse("Temp file must never be included", bySource.keys.any { it.endsWith(".tmp") })
        assertTrue(
            "Corrupt .log.gz must degrade gracefully with warning",
            result.warnings.any { it.startsWith("read_log_failed:maafw.bak.2026.10.08-10.35.00.000.log.gz:") },
        )
    }

    @Test
    fun `diagnostic bundle includes redacted log gz and marks truncation when exceeding decompression cap`() = runTest {
        writeGzip("log/maafw.bak.2026.10.08-10.34.10.978.log.gz", "token=secret1234\nnormal line\n")
        // Write a highly compressible >4 MiB payload (exceeds DEFAULT_MAX_DECOMPRESSED_BYTES)
        val oversized = File(base, "log/maafw.bak.2026.10.08-10.35.10.000.log.gz").apply {
            parentFile?.mkdirs()
            GZIPOutputStream(FileOutputStream(this)).use { gz ->
                val block = ("row-payload-secret1234-" + "a".repeat(100) + "\n").toByteArray(Charsets.UTF_8)
                var written = 0L
                val target = GzipLogSupport.DEFAULT_MAX_DECOMPRESSED_BYTES + 64L * 1024L
                while (written < target) {
                    gz.write(block)
                    written += block.size
                }
            }
        }
        assertTrue(oversized.exists())

        val bundle = service(secrets = listOf("secret1234")).exportDiagnosticBundle(
            scope = DiagnosticExportScope.CurrentRun,
            includeEvidence = false,
            includeFrameworkLogs = true,
        )!!

        ZipFile(bundle).use { archive ->
            val smallEntry = archive.getEntry("framework/maafw.bak.2026.10.08-10.34.10.978.log")
            assertNotNull("Expected normal .log.gz unpacked into framework/", smallEntry)
            val smallBody = archive.getInputStream(smallEntry).readBytes().decodeToString()
            assertFalse("Secret must be redacted in diagnostic bundle", "secret1234" in smallBody)
            assertTrue("Expected intact non-secret text", "normal line" in smallBody)
            assertFalse("Small log should not carry truncation marker", "[truncated gzip framework log]" in smallBody)

            val largeEntry = archive.getEntry("framework/maafw.bak.2026.10.08-10.35.10.000.log")
            assertNotNull("Expected oversized .log.gz unpacked into framework/", largeEntry)
            val largeBody = archive.getInputStream(largeEntry).readBytes().decodeToString()
            assertFalse("Secret must be redacted in truncated log", "secret1234" in largeBody)
            assertTrue("Oversized log must carry explicit truncation marker", "... [truncated gzip framework log] ..." in largeBody)
        }
    }
}
