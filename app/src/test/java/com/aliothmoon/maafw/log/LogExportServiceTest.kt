package com.aliothmoon.maafw.log

import android.content.Context
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import com.aliothmoon.maafw.MaaDispatchers
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.junit.After
import org.junit.Assert.assertFalse
import org.junit.Assume.assumeTrue
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.nio.file.attribute.PosixFileAttributeView
import java.nio.file.attribute.PosixFilePermission
import java.util.Random
import java.util.zip.GZIPOutputStream
import java.util.zip.ZipFile
import kotlin.io.path.createTempDirectory

class LogExportServiceTest {

    private lateinit var base: File

    @Before
    fun setUp() {
        base = createTempDirectory("log-export-service").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    @Test
    fun `empty exports still contain device info`() = runTest {
        val zip = service().exportZip()

        assertNotNull(zip)
        ZipFile(zip).use { archive ->
            assertEquals(listOf("device_info.txt"), archive.entries().toList().map { it.name })
            assertEquals("device snapshot", archive.getInputStream(archive.getEntry("device_info.txt")).readBytes().decodeToString())
        }
    }

    @Test
    fun `log entries are packed and properties stay debug only`() = runTest {
        val log = File(base, "log/app.log").apply {
            parentFile!!.mkdirs()
            writeText("app log")
        }

        val zip = service().exportZip()

        assertNotNull(zip)
        ZipFile(zip).use { archive ->
            val names = archive.entries().toList().map { it.name }
            assertEquals(listOf("device_info.txt", "log/app.log"), names)
            assertEquals("device snapshot", archive.getInputStream(archive.getEntry("device_info.txt")).readBytes().decodeToString())
            assertEquals("app log", archive.getInputStream(archive.getEntry("log/app.log")).readBytes().decodeToString())
        }
        assertTrue(log.exists())
    }

    /** MaaFramework 会把替换后的 pipeline_override 原样写进 maafw.log，只能在导出这一步打码 */
    @Test
    fun `password plaintexts are masked in text logs only`() = runTest {
        File(base, "log/maafw.log").apply {
            parentFile!!.mkdirs()
            writeText("override={\"pin\":\"secret12\",\"code\":\"abc\"}\r\nsecret1234 again")
        }
        val image = byteArrayOf(0x73, 0x65, 0x63, 0x72, 0x65, 0x74, 0x31, 0x32)
        File(base, "debug/on_error/shot.png").apply {
            parentFile!!.mkdirs()
            writeBytes(image)
        }

        val zip = service(secrets = listOf("secret12", "secret1234", "abc")).exportZip()

        ZipFile(zip!!).use { archive ->
            assertEquals(
                "override={\"pin\":\"***\",\"code\":\"abc\"}\n*** again\n",
                archive.getInputStream(archive.getEntry("log/maafw.log")).readBytes().decodeToString(),
            )
            assertTrue(image.contentEquals(archive.getInputStream(archive.getEntry("debug/on_error/shot.png")).readBytes()))
        }
    }

    @Test
    fun `unreadable log file is skipped without failing export`() = runTest {
        assumeTrue(
            Files.getFileStore(base.toPath())
                .supportsFileAttributeView(PosixFileAttributeView::class.java)
        )
        val readable = File(base, "log/app.log").apply {
            parentFile!!.mkdirs()
            writeText("app log")
        }
        val unreadable = File(base, "debug/logcat/service.log").apply {
            parentFile!!.mkdirs()
            writeText("privileged log")
        }

        try {
            Files.setPosixFilePermissions(unreadable.toPath(), setOf(PosixFilePermission.OWNER_WRITE))
            val zip = service().exportZip()

            assertNotNull(zip)
            ZipFile(zip).use { archive ->
                val names = archive.entries().toList().map { it.name }
                assertEquals(listOf("device_info.txt", "log/app.log", "export_skipped.txt"), names)
                assertEquals(
                    "app log",
                    archive.getInputStream(archive.getEntry("log/app.log")).readBytes().decodeToString()
                )
                assertTrue(
                    archive.getInputStream(archive.getEntry("export_skipped.txt"))
                        .readBytes()
                        .decodeToString()
                        .startsWith("debug/logcat/service.log:")
                )
            }
        } finally {
            Files.setPosixFilePermissions(
                unreadable.toPath(),
                setOf(PosixFilePermission.OWNER_READ, PosixFilePermission.OWNER_WRITE)
            )
        }
        assertTrue(readable.exists())
        assertTrue(unreadable.exists())
    }

    /** 必带的不看预算 */
    @Test
    fun `backups and images past the size budget are dropped and listed`() = runTest {
        File(base, "log/maafw.log").apply {
            parentFile!!.mkdirs()
            writeText("current")
        }
        File(base, "log/maafw.bak.2026.10.08-10.34.10.978.log").writeText("older")
        File(base, "log/on_error/shot.png").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(1, 2, 3))
        }

        ZipFile(service(maxZipBytes = 1).exportZip()!!).use { archive ->
            assertEquals(
                listOf("device_info.txt", "log/maafw.log", "export_skipped.txt"),
                archive.entries().toList().map { it.name },
            )
            assertEquals(
                setOf(
                    "log/maafw.bak.2026.10.08-10.34.10.978.log: over export size budget",
                    "log/on_error/shot.png: over export size budget",
                ),
                archive.getInputStream(archive.getEntry("export_skipped.txt")).readBytes().decodeToString().lines().toSet(),
            )
        }

        ZipFile(service().exportZip()!!).use { archive ->
            assertEquals(
                setOf("device_info.txt", "log/maafw.log", "log/maafw.bak.2026.10.08-10.34.10.978.log", "log/on_error/shot.png"),
                archive.entries().toList().map { it.name }.toSet(),
            )
        }
    }

    @Test
    fun `debug export appends anonymous diagnostics index without paths or secrets`() = runTest {
        File(base, "log/maafw.log").apply {
            parentFile!!.mkdirs()
            writeText("framework log body")
        }
        File(base, "log/on_error/shot_uid_999.png").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(1, 2, 3, 4))
        }

        val zip = service(debugMode = true).exportZip()
        assertNotNull(zip)
        ZipFile(zip!!).use { archive ->
            val entry = archive.getEntry("diagnostics_index.json")
            assertNotNull("Expected diagnostics_index.json in debug export", entry)
            val raw = archive.getInputStream(entry).readBytes().decodeToString()
            assertFalse("Index must not leak file paths", "shot_uid_999" in raw)
            assertFalse("Index must not leak base dir", base.name in raw)

            val root = Json.parseToJsonElement(raw).jsonObject
            assertEquals(1, root["schema_version"]!!.jsonPrimitive.int)
            assertEquals(LogExportCollector.ROLLING_KEEP_DAYS, root["retention_days"]!!.jsonPrimitive.int)
            assertEquals(2, root["file_count"]!!.jsonPrimitive.int)
            assertEquals("framework log body".length + 4L, root["total_raw_bytes"]!!.jsonPrimitive.long)
            val categories = root["categories"]!!.jsonObject
            assertEquals(1, categories["framework_logs"]!!.jsonPrimitive.int)
            assertEquals(1, categories["images"]!!.jsonPrimitive.int)
        }
    }

    @Test
    fun `latest failure export without executionId does not fall back to unfiltered full-table scan`() = runTest {
        val capturedFilters = mutableListOf<StructuredEventFilter>()
        val fakeStore = mockk<SingleWriterLogStore>(relaxed = true)
        coEvery { fakeStore.queryLatestSnapshot(any(), any()) } returns null
        coEvery { fakeStore.queryStructured(any(), any()) } answers {
            val f = firstArg<StructuredEventFilter>()
            capturedFilters += f
            listOf(
                StructuredLogEvent(
                    appSessionId = "app-session-current",
                    executionId = null,
                    eventId = "evt-boot-current",
                    source = "app",
                    wallTime = "2026-12-15T00:00:01Z",
                    wallTimeEpochMs = 1_000L,
                    stage = "auth",
                    event = "app.boot",
                    outcome = EventOutcome.SUCCEEDED,
                ),
                StructuredLogEvent(
                    appSessionId = "app-session-current",
                    executionId = "exec-old-999",
                    eventId = "evt-old-exec-should-be-filtered",
                    source = "agent",
                    wallTime = "2026-12-15T00:00:02Z",
                    wallTimeEpochMs = 2_000L,
                    stage = "fishing",
                    event = "fish.catch",
                    outcome = EventOutcome.SUCCEEDED,
                ),
            )
        }

        val authOnlySnapshot = AuthoritativeRunSnapshot(
            appSessionId = "app-session-current",
            executionId = null,
            sessionPhase = SessionLifecyclePhase.ENDED,
            sessionOutcome = SessionOutcome.FAILED,
            diagnosticsHealth = DiagnosticsHealth(),
            updatedAtEpochMs = 3_000L,
        )

        val svc = LogExportService(
            context = mockk<Context>(),
            baseDir = { base },
            roots = { listOf(File(base, "log")) },
            debugMode = { false },
            deviceInfo = { "device snapshot" },
            secrets = { emptyList() },
            structuredLogStore = { fakeStore },
            authoritativeSnapshotProvider = { authOnlySnapshot },
            bootEventsProvider = { emptyList() },
            bootFilesProvider = { emptyList() },
        )

        val zip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.LatestFailure)
        assertNotNull(zip)
        // Astra 03-07：必须携带 appSessionId 过滤，绝不以空 filter 全表扫描历史旧记录！
        assertTrue(capturedFilters.isNotEmpty())
        assertTrue(capturedFilters.all { it.appSessionId == "app-session-current" })
        ZipFile(zip!!).use { archive ->
            val eventsEntry = archive.getEntry("events.jsonl")
            assertNotNull(eventsEntry)
            val body = archive.getInputStream(eventsEntry).readBytes().decodeToString()
            assertTrue("evt-boot-current" in body)
            assertFalse(
                "Unrelated executionId events must not leak into auth-only failure export",
                "evt-old-exec-should-be-filtered" in body,
            )
        }
    }

    @Test
    fun `newest error shots claim half of the remaining budget first and sizeLimited false packs all`() = runTest {
        val now = System.currentTimeMillis()
        fun image(path: String, seed: Int, ageMs: Long) = File(base, path).apply {
            parentFile!!.mkdirs()
            writeBytes(ByteArray(40_000).also { Random(seed.toLong()).nextBytes(it) })
            setLastModified(now - ageMs)
        }
        for (i in 1..8) {
            image("log/on_error/e$i.png", i, i * 60_000L)
            image("log/focus/f$i.png", 100 + i, i * 60_000L - 1_000)
            image("log/manual/m$i.png", 200 + i, i * 60_000L - 2_000)
        }

        ZipFile(service(maxZipBytes = 365_000).exportZip()!!).use { archive ->
            val names = archive.entries().toList().map { it.name }.toSet()
            assertTrue((1..4).all { "log/on_error/e$it.png" in names })
            assertTrue((5..8).none { "log/on_error/e$it.png" in names })
        }

        ZipFile(service(maxZipBytes = 1).exportZip(sizeLimited = false)!!).use { archive ->
            val names = archive.entries().toList().map { it.name }.toSet()
            assertTrue((1..8).all { "log/on_error/e$it.png" in names })
            assertTrue((1..8).all { "log/focus/f$it.png" in names })
        }
    }

    @Test
    fun `gzipped backups are always unpacked and redacted with or without dynamic secrets`() = runTest {
        val name = "log/maafw.bak.2026.12.01-08.00.00.000.log.gz"
        File(base, name).apply {
            parentFile!!.mkdirs()
            GZIPOutputStream(outputStream()).use {
                it.write("pin=secret12\r\nUID: 10023456\nok\n".toByteArray())
            }
        }

        ZipFile(service(secrets = listOf("secret12")).exportZip()!!).use { archive ->
            assertEquals(listOf("device_info.txt", name.removeSuffix(".gz")), archive.entries().toList().map { it.name })
            assertEquals(
                "pin=***\nUID: [REDACTED_UID]\nok\n",
                archive.getInputStream(archive.getEntry(name.removeSuffix(".gz"))).readBytes().decodeToString(),
            )
        }
        ZipFile(service(secrets = emptyList()).exportZip()!!).use { archive ->
            assertEquals(listOf("device_info.txt", name.removeSuffix(".gz")), archive.entries().toList().map { it.name })
            val body = archive.getInputStream(archive.getEntry(name.removeSuffix(".gz"))).readBytes().decodeToString()
            assertFalse("PIN must be redacted even when secrets is empty: $body", "secret12" in body)
            assertFalse("UID must be redacted even when secrets is empty: $body", "10023456" in body)
            assertTrue("Expected REDACTED_PIN placeholder: $body", "pin=[REDACTED_PIN]" in body)
            assertTrue("Expected REDACTED_UID placeholder: $body", "UID: [REDACTED_UID]" in body)
            assertTrue("Expected intact ok line: $body", "\nok\n" in body)
        }
    }

    @Test
    fun `legacy exportZip redacts getprop and deviceInfo and exportDiagnosticBundle caps retained zips to 5`() = runTest {
        val legacySvc = LogExportService(
            context = mockk<Context>(),
            baseDir = { base },
            roots = { listOf(File(base, "log")) },
            debugMode = { true },
            deviceInfo = { "model=TestPhone device_address=192.168.1.77:5555 UID: 99887766" },
            secrets = { listOf("DynPass999") },
            devicePropertiesProvider = {
                "[ro.serialno]: [REAL_SERIAL_9988]\n" +
                    "[dhcp.wlan0.ipaddress]: [10.0.0.42]\n" +
                    "[custom.token]: [DynPass999]\n" +
                    "[ro.build.version.release]: [14]\n"
            },
        )
        val legacyZip = legacySvc.exportZip()!!
        ZipFile(legacyZip).use { archive ->
            val infoText = archive.getInputStream(archive.getEntry("device_info.txt")).readBytes().decodeToString()
            assertFalse("device_info must redact IP", "192.168.1.77" in infoText)
            assertFalse("device_info must redact UID", "99887766" in infoText)
            assertTrue("device_info must preserve model", "model=TestPhone" in infoText)

            val propText = archive.getInputStream(archive.getEntry("properties.txt")).readBytes().decodeToString()
            assertFalse("properties must redact serialno", "REAL_SERIAL_9988" in propText)
            assertFalse("properties must redact IP", "10.0.0.42" in propText)
            assertFalse("properties must redact dynamic secret", "DynPass999" in propText)
            assertTrue("properties must preserve non-sensitive version", "[ro.build.version.release]: [14]" in propText)
        }

        // 连续导出 7 份诊断包，只保留最新 5 份 petit_diag_*.zip
        var now = 1_766_000_000_000L
        val diagSvc = LogExportService(
            context = mockk<Context>(relaxed = true),
            baseDir = { base },
            roots = { listOf(File(base, "log")) },
            debugMode = { false },
            deviceInfo = { "model=TestPhone" },
            bootEventsProvider = { emptyList() },
            bootFilesProvider = { emptyList() },
            nowProvider = {
                now += 2_000L
                now
            },
        )
        val createdNames = (1..7).map {
            val f = diagSvc.exportDiagnosticBundle(
                scope = DiagnosticExportScope.AuthAndBoot,
                includeEvidence = false,
                includeFrameworkLogs = false,
            )!!
            f.setLastModified(now)
            f.name
        }
        val exportDir = File(base, LogExportCollector.EXPORT_DIR_NAME)
        val retained = exportDir.listFiles()
            ?.filter { it.name.startsWith("petit_diag_") && it.name.endsWith(".zip") }
            ?.map { it.name }
            ?.toSet()
            .orEmpty()
        assertEquals(5, retained.size)
        assertEquals(createdNames.takeLast(5).toSet(), retained)
    }

    private fun service(
        secrets: List<String> = emptyList(),
        maxZipBytes: Long = Long.MAX_VALUE,
        debugMode: Boolean = false,
    ) = LogExportService(
        context = mockk<Context>(),
        baseDir = { base },
        roots = { listOf(File(base, "log"), File(base, "debug")) },
        debugMode = { debugMode },
        deviceInfo = { "device snapshot" },
        secrets = { secrets },
        maxZipBytes = maxZipBytes,
    )
}
