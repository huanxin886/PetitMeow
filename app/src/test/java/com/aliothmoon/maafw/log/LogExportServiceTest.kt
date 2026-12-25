package com.aliothmoon.maafw.log

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import androidx.core.content.FileProvider
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.mockkStatic
import io.mockk.unmockkObject
import io.mockk.unmockkStatic
import io.mockk.verify
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.telemetry.AgentDiagTailBuffer
import com.aliothmoon.maafw.telemetry.AgentDiagTailBus
import com.aliothmoon.maafw.telemetry.LocalRunState
import com.aliothmoon.maafw.telemetry.TelemetryStdoutRouter
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportManifest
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
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.OutputStream
import java.nio.file.Files
import java.nio.file.attribute.PosixFileAttributeView
import java.nio.file.attribute.PosixFilePermission
import java.util.Random
import java.util.zip.GZIPOutputStream
import java.util.zip.ZipFile
import java.util.zip.ZipInputStream
import kotlin.io.path.createTempDirectory

class LogExportServiceTest {

    private lateinit var base: File
    private lateinit var cacheExportDir: File

    @Before
    fun setUp() {
        base = createTempDirectory("log-export-service").toFile()
        cacheExportDir = createTempDirectory("log-export-cache").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        AgentDiagTailBus.clear()
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
        cacheExportDir.deleteRecursively()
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

    @Test
    fun `latest_failure export includes redacted bounded agent_diag_tail with ORT, ModelRegistry, NNAPI, model_ep, and stderr`() =
        runTest {
            AgentDiagTailBus.clear()
            val run1 = LocalRunState(
                runId = "exec-run-1",
                startedAtMs = 1_000L,
                backend = "SHIZUKU",
                displayMode = "virtual",
                resolution = "1280x720",
                safeInsets = "0,0,0,0",
                inferenceEp = "auto",
            )
            val metrics = LiveRunMetricsAccumulator()
            // 模拟常驻 Agent 第 1 轮输出启动头、模型回退与高频帧率噪声
            val run1Outputs = listOf(
                "[petit-agent] 启动参数 v0.2 backend=shizuku display=virtual ep=auto ort=1.20.1/api20+nnapi(lazy)",
                "[petit-agent] ModelRegistry 懒加载已就绪: ort=1.20.1/api20+nnapi(lazy) ready=0/9",
                """@@PETIT:METRIC@@ {"phase":"wait_bite","fps":30.0,"bite_cc":0.21}""",
                """@@PETIT:METRIC@@ {"event":"model_ep_status","model":"fish_det","requested_ep":"auto","actual_ep":"xnnpack","nnapi_probe":"cache_hit"}""",
                """@@PETIT:METRIC@@ {"event":"model_ep_fallback","model":"coastal_seg","requested_ep":"nnapi","actual_ep":"xnnpack","reason":"diff"}""",
                """@@PETIT:METRIC@@ {"event":"model_inference_summary","model":"fish_det","calls":12,"avg_ms":6.4,"actual_ep":"xnnpack"}""",
                "[petit-agent] AI模型回退提示: coastal_seg fallback UID: 100861234 path=/storage/emulated/0/Android/data/com.demo/files/pi/secret_tok_999 token=sk-secret99999999999",
            )
            run1Outputs.forEach { line ->
                TelemetryStdoutRouter.routeAgentOutput(run1, RunnerEvent.AgentOutput(line, fromStderr = false), metrics)
            }
            TelemetryStdoutRouter.routeAgentOutput(
                run1,
                RunnerEvent.AgentOutput("ORT warning: NNAPI session init failed uid=87654321", fromStderr = true),
                metrics,
            )

            // 模拟第 2 轮复用常驻 Agent（不再重打启动参数），但产生本轮失败与超过 250 行的大日志验证硬上限
            val run2 = LocalRunState(
                runId = "exec-fail-2",
                startedAtMs = 2_000L,
                backend = "SHIZUKU",
                displayMode = "virtual",
                resolution = "1280x720",
                safeInsets = "0,0,0,0",
                inferenceEp = "auto",
            )
            repeat(240) { idx ->
                TelemetryStdoutRouter.routeAgentOutput(
                    run2,
                    RunnerEvent.AgentOutput("@@PETIT:WARN@@ diag_line_$idx " + "x".repeat(400), fromStderr = false),
                    metrics,
                )
            }
            TelemetryStdoutRouter.routeAgentOutput(
                run2,
                RunnerEvent.AgentOutput("fatal ORT stderr tail secret_tok_999", fromStderr = true),
                metrics,
            )

            val snap2 = AuthoritativeRunSnapshot(
                appSessionId = "app-session-diag",
                executionId = "exec-fail-2",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                diagnosticsHealth = DiagnosticsHealth(),
                updatedAtEpochMs = 3_000L,
            )
            val svc = LogExportService(
                context = mockk<Context>(),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "device snapshot" },
                secrets = { listOf("secret_tok_999") },
                authoritativeSnapshotProvider = { snap2 },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
            )

            val zip2 = svc.exportDiagnosticBundle(
                scope = DiagnosticExportScope.LatestFailure,
                includeEvidence = false,
                includeFrameworkLogs = false,
            )
            assertNotNull(zip2)
            ZipFile(zip2!!).use { archive ->
                val diagEntry = archive.getEntry("agent_diag_tail.log")
                assertNotNull("Expected agent_diag_tail.log in latest_failure bundle", diagEntry)
                val rawBytes = archive.getInputStream(diagEntry).readBytes()
                assertTrue("agent_diag_tail.log must be <= 64 KiB, got ${rawBytes.size}", rawBytes.size <= AgentDiagTailBuffer.MAX_DIAG_BYTES)
                val text = rawBytes.decodeToString()
                val lines = text.trimEnd().lines()
                assertTrue("agent_diag_tail.log must be <= 200 lines, got ${lines.size}", lines.size <= AgentDiagTailBuffer.MAX_DIAG_LINES)
                assertTrue("Must contain stderr tail line", text.contains("[stderr] fatal ORT stderr tail"))
                assertFalse("Must redact dynamic secret", text.contains("secret_tok_999"))
                assertFalse("Must filter high-frequency wait_bite metric", text.contains("wait_bite"))
            }

            // 验证第 1 轮内存缓冲包含全部关键 ORT/ModelRegistry/NNAPI/model_ep 日志且已脱敏 UID/路径/Token
            val formatted1 = AgentDiagTailBuffer.formatBoundedRedactedLog(
                lines = AgentDiagTailBus.snapshotLines("exec-run-1"),
                dynamicSecrets = listOf("secret_tok_999"),
            )
            assertTrue("Missing ort= line:\n$formatted1", formatted1.contains("ort=1.20.1/api20+nnapi(lazy)"))
            assertTrue("Missing ModelRegistry line:\n$formatted1", formatted1.contains("ModelRegistry 懒加载已就绪"))
            assertTrue("Missing model_ep_status:\n$formatted1", formatted1.contains("model_ep_status"))
            assertTrue("Missing model_ep_fallback:\n$formatted1", formatted1.contains("model_ep_fallback"))
            assertTrue("Missing model_inference_summary:\n$formatted1", formatted1.contains("model_inference_summary"))
            assertTrue("Missing AI模型回退:\n$formatted1", formatted1.contains("AI模型回退提示"))
            assertTrue("Missing stderr NNAPI line:\n$formatted1", formatted1.contains("[stderr] ORT warning: NNAPI"))
            assertFalse("Must redact UID 100861234", formatted1.contains("100861234"))
            assertFalse("Must redact UID 87654321", formatted1.contains("87654321"))
            assertFalse("Must redact secret_tok_999", formatted1.contains("secret_tok_999"))
            assertFalse("Must redact Bearer/sk token", formatted1.contains("sk-secret99999999999"))
            assertFalse("Must redact absolute external storage path", formatted1.contains("/storage/emulated/0/Android/data"))
            assertFalse("Must filter ordinary wait_bite metric", formatted1.contains("wait_bite"))

            // 模拟进程重启（内存清空）后仍可从持久化 runs/<id>/report.json 兜底还原 agent_diag_tail.log
            AgentDiagTailBus.clear()
            val runDir = File(base, "debug/runs/exec-persisted-3").apply { mkdirs() }
            File(runDir, "report.json").writeText(
                """{"run_id":"exec-persisted-3","started_at_ms":4000,"agent_diag_tail":["[petit-agent] ModelRegistry 懒加载已就绪: ort=1.20.1","[stderr] nnapi crash uid=11223344"]}""",
            )
            val snap3 = AuthoritativeRunSnapshot(
                appSessionId = "app-session-diag",
                executionId = "exec-persisted-3",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                diagnosticsHealth = DiagnosticsHealth(),
                updatedAtEpochMs = 5_000L,
            )
            val svc3 = LogExportService(
                context = mockk<Context>(),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "device snapshot" },
                authoritativeSnapshotProvider = { snap3 },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
            )
            val zip3 = svc3.exportDiagnosticBundle(
                scope = DiagnosticExportScope.LatestFailure,
                includeEvidence = false,
                includeFrameworkLogs = false,
            )
            assertNotNull(zip3)
            ZipFile(zip3!!).use { archive ->
                val diagEntry = archive.getEntry("agent_diag_tail.log")
                assertNotNull("Expected disk-persisted agent_diag_tail.log fallback", diagEntry)
                val body = archive.getInputStream(diagEntry).readBytes().decodeToString()
                assertTrue(body.contains("ModelRegistry 懒加载已就绪"))
                assertFalse("Persisted fallback must still redact UID", body.contains("11223344"))
            }
        }

    @Test
    fun `exportDiagnosticBundle collects newest 3 redacted bounded privileged_death files into crashes and manifest across scopes`() =
        runTest {
            val deathDir = File(base, "log/privileged_death").apply { mkdirs() }
            val baseTime = 1_766_100_000_000L

            // 放 5 份 death_*.txt 与 1 份无关文件，验证仅按 mtime 倒序收最新 3 份
            val files = (1..5).map { idx ->
                val f = File(deathDir, "death_20261223_10000${idx}_${1000 + idx}.txt")
                if (idx == 5) {
                    // 最新一份构造超过 64 KiB 的大日志，验证首尾信号/堆栈保留、字节上限 <= 64 KiB 且明文 UID/Token/动态密钥均脱敏
                    val head = buildString {
                        append("# privileged process pid=1005 died, fetched 2s later\n")
                        append("HEAD_SIGNAL_MARKER: signal 11 (SIGSEGV), code 1 (SEGV_MAPERR) fault addr 0x0\n")
                        append("UID: 987654321 Authorization: Bearer secret_bearer_token_abc123456\n")
                        append("api_key=sk-live1234567890abcdef custom=DynCrashSecret999\n")
                    }
                    val middle = (1..1400).joinToString("\n") { lineNo ->
                        "mid_frame_$lineNo filler=" + "a".repeat(64)
                    }
                    val tail = buildString {
                        append("\nbacktrace:\n")
                        append("  #00 pc 0000000000123456 /data/app/libonnxruntime.so (OrtRun+128)\n")
                        append("TAIL_STACK_MARKER: uid=1122334455 token=DynCrashSecret999\n")
                    }
                    f.writeText(head + middle + tail)
                } else {
                    f.writeText(
                        "# privileged process pid=${1000 + idx} died\n" +
                            "UID: 55667788$idx secret=DynCrashSecret999\n" +
                            "backtrace: #00 frame_$idx\n",
                    )
                }
                f.setLastModified(baseTime + idx * 10_000L)
                f
            }
            File(deathDir, "unrelated_note.txt").apply {
                writeText("should not be collected")
                setLastModified(baseTime + 999_000L)
            }

            val snap = AuthoritativeRunSnapshot(
                appSessionId = "app-session-crash",
                executionId = "exec-crash-1",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                diagnosticsHealth = DiagnosticsHealth(),
                updatedAtEpochMs = baseTime + 60_000L,
            )
            var tick = baseTime + 100_000L
            val svc = LogExportService(
                context = mockk<Context>(),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "device snapshot" },
                secrets = { listOf("DynCrashSecret999") },
                authoritativeSnapshotProvider = { snap },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = {
                    tick += 2_000L
                    tick
                },
            )

            val expectedNames = files.takeLast(3).map { "crashes/${it.name}" }.toSet()
            val excludedNames = files.take(2).map { "crashes/${it.name}" }.toSet()

            for (scope in listOf(
                DiagnosticExportScope.LatestFailure,
                DiagnosticExportScope.CurrentRun,
                DiagnosticExportScope.Session("exec-crash-1"),
            )) {
                val zip = svc.exportDiagnosticBundle(
                    scope = scope,
                    includeEvidence = false,
                    includeFrameworkLogs = false,
                )
                assertNotNull("Expected bundle for scope=${scope.label}", zip)
                ZipFile(zip!!).use { archive ->
                    val crashEntries = archive.entries().toList()
                        .map { it.name }
                        .filter { it.startsWith("crashes/") }
                        .toSet()
                    assertEquals("Scope ${scope.label} must contain newest 3 death files", expectedNames, crashEntries)
                    assertTrue(excludedNames.none { it in crashEntries })
                    assertFalse("crashes/unrelated_note.txt" in crashEntries)

                    // 校验超 64 KiB 大文件的字节上限、首尾保留与脱敏
                    val bigName = "crashes/${files[4].name}"
                    val bigBytes = archive.getInputStream(archive.getEntry(bigName)).readBytes()
                    assertTrue(
                        "Crash forensics file must be <= 64 KiB, got ${bigBytes.size}",
                        bigBytes.size <= LogExportCollector.DEFAULT_PRIVILEGED_DEATH_MAX_BYTES,
                    )
                    val bigText = bigBytes.decodeToString()
                    assertTrue("Must preserve head signal marker: $bigText", "HEAD_SIGNAL_MARKER" in bigText)
                    assertTrue("Must preserve tail stack marker: $bigText", "TAIL_STACK_MARKER" in bigText)
                    assertFalse("Must redact UID 987654321", "987654321" in bigText)
                    assertFalse("Must redact UID 1122334455", "1122334455" in bigText)
                    assertFalse("Must redact Bearer token", "secret_bearer_token_abc123456" in bigText)
                    assertFalse("Must redact sk- token", "sk-live1234567890abcdef" in bigText)
                    assertFalse("Must redact dynamic secret", "DynCrashSecret999" in bigText)

                    // 校验 manifest.json 中登记了 crashes/* 且无缺失报错
                    val manifestText = archive.getInputStream(archive.getEntry("manifest.json")).readBytes().decodeToString()
                    val manifest = Json.decodeFromString(DiagnosticExportManifest.serializer(), manifestText)
                    val manifestCrashFiles = manifest.files
                        .filter { it.category == "crashes" }
                        .map { it.path }
                        .toSet()
                    assertEquals(expectedNames, manifestCrashFiles)
                    val missingPaths = manifest.missingFiles.map { it.path }
                    assertTrue(
                        "missingFiles must not report crash errors: $missingPaths",
                        missingPaths.none { it.startsWith("crashes/") },
                    )
                }
            }
        }

    @Test
    fun `exportDiagnosticBundle skips gracefully without missing error when privileged_death directory is absent or empty`() =
        runTest {
            val snap = AuthoritativeRunSnapshot(
                appSessionId = "app-session-no-crash",
                executionId = "exec-no-crash",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                diagnosticsHealth = DiagnosticsHealth(),
                updatedAtEpochMs = 2_000L,
            )
            val svc = LogExportService(
                context = mockk<Context>(),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "device snapshot" },
                authoritativeSnapshotProvider = { snap },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
            )

            // 1. 目录不存在
            val zipAbsent = svc.exportDiagnosticBundle(
                scope = DiagnosticExportScope.LatestFailure,
                includeEvidence = false,
                includeFrameworkLogs = false,
            )!!
            ZipFile(zipAbsent).use { archive ->
                assertTrue(archive.entries().toList().none { it.name.startsWith("crashes/") })
                val manifest = Json.decodeFromString(
                    DiagnosticExportManifest.serializer(),
                    archive.getInputStream(archive.getEntry("manifest.json")).readBytes().decodeToString(),
                )
                val missingPaths = manifest.missingFiles.map { it.path }
                assertTrue(missingPaths.none { it.startsWith("crashes/") || "privileged_death" in it })
            }

            // 2. 目录存在但为空
            File(base, "log/privileged_death").mkdirs()
            val zipEmpty = svc.exportDiagnosticBundle(
                scope = DiagnosticExportScope.CurrentRun,
                includeEvidence = false,
                includeFrameworkLogs = false,
            )!!
            ZipFile(zipEmpty).use { archive ->
                assertTrue(archive.entries().toList().none { it.name.startsWith("crashes/") })
                val manifest = Json.decodeFromString(
                    DiagnosticExportManifest.serializer(),
                    archive.getInputStream(archive.getEntry("manifest.json")).readBytes().decodeToString(),
                )
                val missingPaths = manifest.missingFiles.map { it.path }
                assertTrue(missingPaths.none { it.startsWith("crashes/") || "privileged_death" in it })
            }
        }

    private fun packedText(zip: File, name: String): String? = ZipFile(zip).use { archive ->
        archive.getEntry(name)?.let { archive.getInputStream(it).readBytes().decodeToString() }
    }

    private fun frameworkLog(path: String, vararg lines: String) = File(base, path).apply {
        parentFile!!.mkdirs()
        writeText(lines.joinToString("\n", postfix = "\n"))
    }

    private val eventLine =
        "[2026-12-19 16:10:19.000][INF][EventDispatcher.hpp] !!!OnEventNotify!!! [msg=Node.Recognition.Failed]"

    @Test
    fun `flushes app log writer before collecting files`() = runTest {
        var flushed = false
        val zip = service(
            flushAppLog = {
                flushed = true
                File(base, "log/app.log").apply {
                    parentFile!!.mkdirs()
                    writeText("flushed line")
                }
            },
        ).exportZip()

        assertTrue(flushed)
        assertEquals("flushed line", packedText(zip!!, "log/app.log"))
    }

    @Test
    fun `falls back to cache export dir when external export dir is unavailable`() = runTest {
        // 用同名普通文件占住 export，模拟外置导出目录不可写
        File(base, LogExportCollector.EXPORT_DIR_NAME).writeText("blocked")

        val zip = service().exportZip()

        assertNotNull(zip)
        assertEquals(cacheExportDir.canonicalFile, zip!!.parentFile!!.canonicalFile)
        ZipFile(zip).use { archive ->
            assertEquals(listOf("device_info.txt"), archive.entries().toList().map { it.name })
        }
    }

    @Test
    fun `streams directly to saf uri when both export directories are unavailable`() = runTest {
        File(base, LogExportCollector.EXPORT_DIR_NAME).writeText("blocked")
        val blockedFallback = File(cacheExportDir, "blocked_file").apply { writeText("not a dir") }
        val output = ByteArrayOutputStream()
        val uri = mockk<Uri>()
        val resolver = mockk<ContentResolver> {
            every { openOutputStream(uri) } returns output
            every { query(uri, any(), any(), any(), any()) } returns null
        }
        val ctx = mockk<Context> {
            every { contentResolver } returns resolver
        }

        val name = service(context = ctx, fallbackDir = blockedFallback).exportTo(uri, sizeLimited = true)

        assertNotNull(name)
        val entries = mutableListOf<String>()
        ZipInputStream(ByteArrayInputStream(output.toByteArray())).use { zis ->
            while (true) {
                val entry = zis.nextEntry ?: break
                entries += entry.name
            }
        }
        assertEquals(listOf("device_info.txt"), entries)
    }

    @Test
    fun `a target that fails halfway is deleted`() = runTest {
        File(base, "log/app.log").apply { parentFile!!.mkdirs(); writeText("line") }
        val target = mockk<Uri>()
        val resolver = mockk<ContentResolver> {
            every { openOutputStream(target) } returns object : OutputStream() {
                override fun write(b: Int) = throw IOException("no space left")
            }
        }
        mockkStatic(DocumentsContract::class)
        try {
            every { DocumentsContract.deleteDocument(resolver, target) } returns true

            assertNull(service(context = mockk { every { contentResolver } returns resolver }).exportTo(target, sizeLimited = true))

            verify(exactly = 1) { DocumentsContract.deleteDocument(resolver, target) }
        } finally {
            unmockkStatic(DocumentsContract::class)
        }
    }

    @Test
    fun `shareIntent returns null when FileProvider throws`() = runTest {
        val ctx = mockk<Context> {
            every { packageName } returns "com.example.app"
        }
        mockkStatic(FileProvider::class)
        try {
            every { FileProvider.getUriForFile(any(), any(), any()) } throws IllegalArgumentException("unmapped path")

            assertNull(service(context = ctx).shareIntent())
        } finally {
            unmockkStatic(FileProvider::class)
        }
    }

    /** 事件行在外壳与每个 agent 的 maafw.log 里各写一份，限体积时只留外壳那份 */
    @Test
    fun `duplicate events are dropped from agent framework logs`() = runTest {
        frameworkLog("log/maafw.log", eventLine, "shell")
        frameworkLog("pi/debug/maafw.log", eventLine, "agent custom=secret12", eventLine)
        frameworkLog("pi/debug/go-service.log", "$eventLine quoted")

        val limited = service(secrets = listOf("secret12"), maxZipBytes = 1_000_000).exportZip()!!
        assertEquals("$eventLine\nshell\n", packedText(limited, "log/maafw.log"))
        assertEquals("agent custom=***\n", packedText(limited, "pi/debug/maafw.log"))
        assertEquals("$eventLine quoted\n", packedText(limited, "pi/debug/go-service.log"))
        assertEquals(
            "pi/debug/maafw.log: 2 event lines left out, duplicates of the shell maafw.log",
            packedText(limited, "export_skipped.txt"),
        )

        val full = service(maxZipBytes = 1_000_000).exportZip(sizeLimited = false)!!
        assertEquals("$eventLine\nagent custom=secret12\n$eventLine\n", packedText(full, "pi/debug/maafw.log"))
        assertNull(packedText(full, "export_skipped.txt"))
    }

    @Test
    fun `agent events stay when the shell framework log is missing`() = runTest {
        frameworkLog("pi/debug/maafw.log", eventLine, "agent")

        val zip = service(maxZipBytes = 1_000_000).exportZip()!!

        assertEquals("$eventLine\nagent\n", packedText(zip, "pi/debug/maafw.log"))
    }

    @Test
    fun `oversized logs keep only whole lines from the tail`() = runTest {
        val lines = (100..199).map { "line $it" }.toTypedArray()
        frameworkLog("log/maafw.log", *lines)
        frameworkLog("pi/debug/go-service.log", *lines)

        // 每行 9 字节，切点落在行中间
        val zip = service(maxZipBytes = 1_000_000, logTailBytes = 40).exportZip()!!

        assertEquals("line 196\nline 197\nline 198\nline 199\n", packedText(zip, "log/maafw.log"))
        assertEquals("line 198\nline 199\n", packedText(zip, "pi/debug/go-service.log"))
        assertEquals(
            setOf(
                "log/maafw.log: first 860 bytes left out, only the tail is packed",
                "pi/debug/go-service.log: first 880 bytes left out, only the tail is packed",
            ),
            packedText(zip, "export_skipped.txt")!!.lines().toSet(),
        )

        val full = service(logTailBytes = 40).exportZip(sizeLimited = false)!!
        assertEquals(900, packedText(full, "log/maafw.log")!!.length)
    }

    /** 截图再多，运行记录、agent 日志与最近一份主日志备份也得在包里 */
    @Test
    fun `run records agent logs and the newest backup survive a flood of screenshots`() = runTest {
        val now = System.currentTimeMillis()
        fun randomPng(path: String, size: Int, ageMs: Long) = File(base, path).apply {
            parentFile!!.mkdirs()
            writeBytes(ByteArray(size).also { Random(path.hashCode().toLong()).nextBytes(it) })
            setLastModified(now - ageMs)
        }
        fun gzipLog(path: String, approxCompressedBytes: Int, ageMs: Long) = File(base, path).apply {
            parentFile!!.mkdirs()
            // 构造难以压缩的高熵 ASCII 行，确保合法 gzip 且文件体积满足预算占位
            val rng = Random(path.hashCode().toLong())
            val alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
            GZIPOutputStream(outputStream()).bufferedWriter(Charsets.UTF_8).use { writer ->
                val line = CharArray(120)
                val lineCount = (approxCompressedBytes / 90).coerceAtLeast(1)
                repeat(lineCount) {
                    for (i in line.indices) line[i] = alphabet[rng.nextInt(alphabet.length)]
                    writer.write(line)
                    writer.write("\n")
                }
            }
            setLastModified(now - ageMs)
        }
        frameworkLog("log/maafw.log", "shell")
        frameworkLog("log/run/run_a.jsonl", "run").setLastModified(now - 3_600_000L)
        frameworkLog("pi/debug/go-service.log", "agent").setLastModified(now - 3_600_000L)
        gzipLog("log/maafw.bak.2026.12.19-16.10.20.077.log.gz", 100_000, 3_000_000L)
        gzipLog("log/maafw.bak.2026.12.19-14.21.38.903.log.gz", 100_000, 9_000_000L)
        gzipLog("pi/debug/maafw.bak.2026.12.19-14.21.38.903.log.gz", 100_000, 1_000L)
        for (i in 1..20) randomPng("log/on_error/e$i.png", 40_000, i * 1_000L)

        ZipFile(service(maxZipBytes = 300_000).exportZip()!!).use { archive ->
            val names = archive.entries().toList().map { it.name }.toSet()
            assertTrue("log/run/run_a.jsonl" in names)
            assertTrue("pi/debug/go-service.log" in names)
            assertTrue("log/maafw.bak.2026.12.19-16.10.20.077.log" in names)
            assertTrue("log/on_error/e1.png" in names)
            assertFalse("pi/debug/maafw.bak.2026.12.19-14.21.38.903.log" in names)
        }
    }

    private fun service(
        context: Context = mockk<Context>(),
        secrets: List<String> = emptyList(),
        maxZipBytes: Long = Long.MAX_VALUE,
        debugMode: Boolean = false,
        flushAppLog: suspend () -> Unit = {},
        fallbackDir: File = cacheExportDir,
        logTailBytes: Long = Long.MAX_VALUE,
    ) = LogExportService(
        context = context,
        baseDir = { base },
        roots = { listOf(File(base, "log"), File(base, "debug")) },
        piLogs = { LogExportCollector.PiLogs(File(base, "pi"), listOf("debug/**/*.log")) },
        debugMode = { debugMode },
        deviceInfo = { "device snapshot" },
        secrets = { secrets },
        maxZipBytes = maxZipBytes,
        logTailBytes = logTailBytes,
        flushAppLog = flushAppLog,
        fallbackExportDir = { fallbackDir },
    )
}
