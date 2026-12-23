package com.aliothmoon.maafw.log

import android.content.Context
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.telemetry.AgentDiagTailBuffer
import com.aliothmoon.maafw.telemetry.AgentDiagTailBus
import com.aliothmoon.maafw.telemetry.LocalRunState
import com.aliothmoon.maafw.telemetry.TelemetryStdoutRouter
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
        AgentDiagTailBus.clear()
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
