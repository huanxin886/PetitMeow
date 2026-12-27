package com.aliothmoon.maafw.log

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.capability.summarizeDiagnosticBundleZip
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.util.zip.ZipInputStream
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportManifest
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.util.zip.ZipFile
import kotlin.io.path.createTempDirectory

/**
 * 统一诊断导出入口（LOG-01）回归测试：
 * 1. 无任何任务启动（`executionId == null`）时导出授权/启动诊断，含全部 6 个核心工件与完整授权时间线；
 * 2. 严格白名单脱敏：禁导锁屏 PIN、Shizuku token、API 密钥、原始 OCR 文本、原始 UID、设备连接地址；
 * 3. 截图脱敏失败绝不导出原图，并在 `manifest.json` 记 `SCREENSHOT_REDACTION_FAILED` 与拒导计数；
 * 4. 校验 `manifest.json` 含 SHA-256、缺失说明、dropped 计数与与权威快照一致的 `snapshotRevision`。
 */
class UnifiedDiagnosticExportTest {

    private lateinit var base: File
    private val json = Json { ignoreUnknownKeys = true }

    @Before
    fun setUp() {
        base = createTempDirectory("unified-diag-export").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    @Test
    fun `auth and boot export succeeds with null executionId and contains all required artifacts and timeline`() =
        runTest {
            val extDebug = File(base, "debug").apply { mkdirs() }
            val internalDebug = File(base, "internal_debug").apply { mkdirs() }
            ServiceBootLogger.resetForTest(externalDebugDir = extDebug, internalFallbackDir = internalDebug)
            val attemptId = ServiceBootLogger.nextAttemptId("auth")
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_binder_pending",
                attemptId = attemptId,
                executionId = null,
                outcome = "FAILED",
                errorCode = ObservabilityErrorCode.AUTH_BINDER_PENDING,
                evidence = mapOf(
                    "backend" to "SHIZUKU",
                    "binderPing" to "false",
                    "shizuku_token" to "shz_live_secret_987654321",
                ),
                nextAction = "obs_action_open_shizuku_manager",
                critical = true,
            )

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(File(base, "log"), extDebug) },
                debugMode = { false },
                deviceInfo = { "model=TestPhone device_address=192.168.1.99:5555" },
                rawConfigProvider = {
                    mapOf(
                        "backend" to "SHIZUKU",
                        "patrolOnly" to "true",
                        "lock_pin" to "654321",
                        "api_key" to "sk-secret-key-1234567890",
                        "raw_ocr" to "Sensitive Screen OCR Content",
                        "player_uid" to "102863335",
                        "adb_address" to "10.0.0.5:5555",
                    )
                },
            )

            val zip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.AuthAndBoot)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val names = archive.entries().toList().map { it.name }.toSet()
                listOf(
                    "summary.txt",
                    "events.jsonl",
                    "progress.json",
                    "display.json",
                    "config.redacted.json",
                    "manifest.json",
                ).forEach { required ->
                    assertTrue("Missing required entry $required in $names", required in names)
                }

                val summary = archive.readUtf8("summary.txt")
                assertTrue(summary.contains("execution_id: null"))
                assertTrue(summary.contains("AUTH_BINDER_PENDING"))

                val eventsJsonl = archive.readUtf8("events.jsonl")
                assertTrue(eventsJsonl.contains("AUTH_BINDER_PENDING"))
                assertFalse(eventsJsonl.contains("shz_live_secret_987654321"))

                val configJson = archive.readUtf8("config.redacted.json")
                assertTrue(configJson.contains("SHIZUKU"))
                assertTrue(configJson.contains("patrolOnly"))
                listOf(
                    "654321",
                    "sk-secret-key-1234567890",
                    "Sensitive Screen OCR Content",
                    "102863335",
                    "10.0.0.5",
                ).forEach { leaked ->
                    assertFalse("config.redacted.json leaked $leaked", configJson.contains(leaked))
                }

                val deviceInfoText = archive.readUtf8("device_info.txt")
                assertFalse("device_info.txt must redact IP:port", deviceInfoText.contains("192.168.1.99"))

                val displayJson = archive.readUtf8("display.json")
                assertTrue(displayJson.contains(""""displayGeneration": null"""))
                assertTrue(displayJson.contains("DISPLAY_DIAGNOSTICS_UNAVAILABLE"))

                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), archive.readUtf8("manifest.json"))
                assertEquals("auth_and_boot", manifest.exportScope)
                assertNull(manifest.executionId)
                assertTrue(manifest.eventCount >= 1)
                assertEquals(5, manifest.droppedCounts.omittedConfigKeys)
                assertTrue(manifest.files.all { it.sha256.length == 64 })
            }
        }

    @Test
    fun `failed screenshot redaction omits raw image and records SCREENSHOT_REDACTION_FAILED in manifest`() =
        runTest {
            val agg = RunProgressAggregator("app-shot-test", clock = { 1_765_526_500_000L })
            agg.beginRun(
                executionId = "run-shot-1",
                plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
                startedAtEpochMs = 1_765_526_500_000L,
            )
            agg.onTaskStarted("run-shot-1", "start-1", taskAttempt = 1)
            agg.onTaskSettled(
                executionId = "run-shot-1",
                taskInstanceId = "start-1",
                taskAttempt = 1,
                status = TaskLifecycleStatus.FAILED,
                eventId = "ev-timeout-1",
                errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                postTimeoutInputEvidenceCount = 0,
            )
            val ended = agg.endRun("run-shot-1", SessionOutcome.FAILED, endedAtEpochMs = 1_765_526_800_000L)

            val rawShot = File(base, "debug/runs/run-shot-1/raw_uid_shot.png").apply {
                parentFile!!.mkdirs()
                writeBytes(byteArrayOf(0x01, 0x02, 0x03, 0x04))
                setLastModified(1_765_526_700_000L)
            }
            val maskedShot = File(base, "debug/runs/run-shot-1/ok_shot.png").apply {
                parentFile!!.mkdirs()
                writeBytes(byteArrayOf(0x05, 0x06, 0x07, 0x08))
                setLastModified(1_765_526_750_000L)
            }
            File(base, "log/maafw.bak.2026.12.12-16.18.12.913.log").apply {
                parentFile!!.mkdirs()
                writeText("rotated framework log uid: 102863335 tcp:18421")
                setLastModified(1_765_526_760_000L)
            }

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "model=HBN" },
                authoritativeSnapshotProvider = { ended },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                screenshotRedactor = { file ->
                    if (file.name == rawShot.name) null else byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x01)
                },
                nowProvider = { 1_765_526_850_000L },
            )

            val zip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val names = archive.entries().toList().map { it.name }.toSet()
                assertFalse("Unredacted screenshot MUST NOT be exported", "evidence/raw_uid_shot.jpg" in names)
                assertTrue("Redacted screenshot should be exported", "evidence/ok_shot.jpg" in names)
                assertTrue("Rotated framework log in time window should be exported", "framework/maafw.bak.2026.12.12-16.18.12.913.log" in names)

                val fwLog = archive.readUtf8("framework/maafw.bak.2026.12.12-16.18.12.913.log")
                assertFalse(fwLog.contains("102863335"))
                assertFalse(fwLog.contains("tcp:18421"))

                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), archive.readUtf8("manifest.json"))
                assertEquals(ended.snapshotRevision, manifest.snapshotRevision)
                assertEquals(1, manifest.droppedCounts.rejectedUnredactedScreenshots)
                assertTrue(
                    manifest.missingFiles.any {
                        it.errorCode == ObservabilityErrorCode.SCREENSHOT_REDACTION_FAILED &&
                            it.path == "evidence/raw_uid_shot.jpg"
                    },
                )
            }
            assertTrue(rawShot.exists())
            assertTrue(maskedShot.exists())
        }

    @Test
    fun `real UI exportTo entry auto-selects AuthAndBoot when executionId is null and writes unified diagnostic zip`() =
        runTest {
            val extDebug = File(base, "debug").apply { mkdirs() }
            ServiceBootLogger.resetForTest(externalDebugDir = extDebug, internalFallbackDir = null)
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_denied",
                attemptId = "att-ui-1",
                executionId = null,
                outcome = "FAILED",
                errorCode = ObservabilityErrorCode.AUTH_DENIED,
                evidence = mapOf("backend" to "SHIZUKU"),
                critical = true,
            )

            val outputBytes = ByteArrayOutputStream()
            val resolver = mockk<ContentResolver>(relaxed = true)
            val uri = mockk<Uri>(relaxed = true)
            every { resolver.openOutputStream(uri) } returns outputBytes
            val context = mockk<Context>(relaxed = true)
            every { context.contentResolver } returns resolver

            val service = LogExportService(
                context = context,
                baseDir = { base },
                roots = { listOf(File(base, "log"), extDebug) },
                debugMode = { false },
                deviceInfo = { "model=OnePlus" },
            )

            assertEquals(DiagnosticExportScope.AuthAndBoot, service.resolveDefaultScope())
            val savedName = service.exportTo(uri)
            assertNotNull(savedName)

            val entries = linkedMapOf<String, String>()
            ZipInputStream(ByteArrayInputStream(outputBytes.toByteArray())).use { zis ->
                var entry = zis.nextEntry
                while (entry != null) {
                    entries[entry.name] = zis.readBytes().decodeToString()
                    zis.closeEntry()
                    entry = zis.nextEntry
                }
            }
            listOf("summary.txt", "events.jsonl", "progress.json", "display.json", "config.redacted.json", "manifest.json")
                .forEach { required ->
                    assertTrue("exportTo(uri) missing $required, got ${entries.keys}", required in entries)
                }
            assertTrue(entries.getValue("summary.txt").contains("AUTH_DENIED"))
            assertTrue(entries.getValue("summary.txt").contains("execution_id: null"))
        }

    @Test
    fun `unified zip exports redacted debug logcat and persisted displaySummary metadata under budget`() =
        runTest {
            val nowMs = 1_765_526_850_000L
            val agg = RunProgressAggregator("app-logcat-test", clock = { nowMs })
            agg.beginRun(
                executionId = "run-lock-17",
                plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
                startedAtEpochMs = nowMs - 60_000L,
            )
            agg.updateDisplaySummary(
                DisplaySnapshotSummary(
                    displayId = 13,
                    displayGeneration = 1L,
                    requestedSize = "1280x720@240",
                    actualSize = "1280x720@240",
                    readyForBusinessInput = true,
                    flagTier = 4,
                    displayGroupId = 0,
                    creationPath = "config_builder_60hz",
                    effectiveFlags = "[TOUCH_FEEDBACK_DISABLED]",
                ),
            )
            val snap = agg.endRun("run-lock-17", SessionOutcome.CANCELLED, endedAtEpochMs = nowMs - 15_000L)

            val coreLogcat = File(base, "debug/logcat/core/core_20261215.log").apply {
                parentFile!!.mkdirs()
                writeText(
                    "12-15 18:36:23.900 I VirtualDisplayManager: VD effective: displayId=13, group=0, flags=[TOUCH_FEEDBACK_DISABLED]\n" +
                        "12-15 18:36:24.000 D LeakTest: uid: 102863335 api_key=sk-secret-abc123456789 192.168.1.44:5555\n",
                )
                setLastModified(nowMs - 30_000L)
            }
            File(base, "debug/logcat/app/app_20261215.log").apply {
                parentFile!!.mkdirs()
                writeText("12-15 18:36:25.000 W DisplayHazards: virtualDisplayCompat=true\n")
                setLastModified(nowMs - 20_000L)
            }

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { true },
                deviceInfo = { "model=Xiaomi2307BRPDCC" },
                authoritativeSnapshotProvider = { snap },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { nowMs },
            )

            val zip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val names = archive.entries().toList().map { it.name }.toSet()
                assertTrue("Expected core logcat in $names", "debug/logcat/core/${coreLogcat.name}" in names)
                assertTrue("Expected app logcat in $names", "debug/logcat/app/app_20261215.log" in names)

                val packedCore = archive.readUtf8("debug/logcat/core/${coreLogcat.name}")
                assertTrue(packedCore.contains("VD effective: displayId=13, group=0"))
                assertFalse("logcat must redact player UID", packedCore.contains("102863335"))
                assertFalse("logcat must redact api_key", packedCore.contains("sk-secret-abc123456789"))
                assertFalse("logcat must redact IP:port", packedCore.contains("192.168.1.44"))

                val progressJson = archive.readUtf8("progress.json")
                assertTrue(progressJson.contains(""""flagTier": 4"""))
                assertTrue(progressJson.contains(""""displayGroupId": 0"""))
                assertTrue(progressJson.contains(""""creationPath": "config_builder_60hz""""))
                assertTrue(progressJson.contains(""""effectiveFlags": "[TOUCH_FEEDBACK_DISABLED]""""))

                val fallbackDisplay = archive.readUtf8("display.json")
                assertTrue(fallbackDisplay.contains(""""flagTier": 4"""))
                assertTrue(fallbackDisplay.contains(""""displayGroupId": 0"""))
                assertTrue(fallbackDisplay.contains(""""creationPath": "config_builder_60hz""""))

                val summary = archive.readUtf8("summary.txt")
                assertTrue(summary.contains("flag_tier: 4"))
                assertTrue(summary.contains("display_group_id: 0"))
                assertTrue(summary.contains("creation_path: config_builder_60hz"))
            }

            // 预算不足时应将 logcat 记入 missingFiles 并保持 ZIP 合法
            val tinyBudgetService = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { true },
                deviceInfo = { "model=Xiaomi2307BRPDCC" },
                maxZipBytes = 1024L,
                authoritativeSnapshotProvider = { snap },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { nowMs },
            )
            val tinyZip = tinyBudgetService.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
            assertNotNull(tinyZip)
            ZipFile(tinyZip!!).use { archive ->
                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), archive.readUtf8("manifest.json"))
                assertTrue(manifest.droppedCounts.overBudgetFiles >= 1)
                assertTrue(manifest.missingFiles.any { it.path.startsWith("debug/logcat/") })
            }
        }

    @Test
    fun `unified zip disambiguates duplicate relative debug logcat paths across multiple roots without ZipException`() =
        runTest {
            val nowMs = 1_765_526_900_000L
            val agg = RunProgressAggregator("app-logcat-dedupe", clock = { nowMs })
            agg.beginRun(
                executionId = "run-dedupe-1",
                plannedTasks = listOf(PlannedTaskSpec("start-1", "PetitStartApp", "Start Game")),
                startedAtEpochMs = nowMs - 30_000L,
            )
            val snap = agg.endRun("run-dedupe-1", SessionOutcome.COMPLETED, endedAtEpochMs = nowMs - 5_000L)

            val rootA = File(base, "rootA").apply { mkdirs() }
            val rootB = File(base, "rootB").apply { mkdirs() }
            File(rootA, "logcat/core/shared.log").apply {
                parentFile!!.mkdirs()
                writeText("rootA core logcat line\n")
                setLastModified(nowMs - 10_000L)
            }
            File(rootB, "logcat/core/shared.log").apply {
                parentFile!!.mkdirs()
                writeText("rootB core logcat line\n")
                setLastModified(nowMs - 12_000L)
            }

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(rootA, rootB) },
                debugMode = { true },
                deviceInfo = { "model=TestDevice" },
                authoritativeSnapshotProvider = { snap },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { nowMs },
            )

            val zip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val names = archive.entries().toList().map { it.name }.toSet()
                assertTrue("Expected primary deduped entry in $names", "debug/logcat/core/shared.log" in names)
                assertTrue("Expected disambiguated entry in $names", "debug/logcat/core/shared_2.log" in names)
                val contents = setOf(
                    archive.readUtf8("debug/logcat/core/shared.log").trim(),
                    archive.readUtf8("debug/logcat/core/shared_2.log").trim(),
                )
                assertEquals(setOf("rootA core logcat line", "rootB core logcat line"), contents)
                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), archive.readUtf8("manifest.json"))
                assertEquals(0, manifest.droppedCounts.skippedUnreadableFiles)
            }
        }

    @Test
    fun `manifest and DiagnosticBundleTool expose appLogDropped and debug index categorizes bmp images`() =
        runTest {
            val nowMs = 1_765_527_000_000L
            val logDir = File(base, "log").apply { mkdirs() }
            val debugDir = File(base, "debug").apply { mkdirs() }
            File(debugDir, "inspect/sample.bmp").apply {
                parentFile!!.mkdirs()
                writeBytes(byteArrayOf(0x42, 0x4D, 0x00, 0x01))
                setLastModified(nowMs - 5_000L)
            }

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(logDir, debugDir) },
                debugMode = { true },
                deviceInfo = { "SELinux     : enforcing\nLog Dropped : 42\n" },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { nowMs },
                devicePropertiesProvider = { null },
                appLogDroppedProvider = { 42L },
            )

            val bundleZip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.AuthAndBoot)
            assertNotNull(bundleZip)
            ZipFile(bundleZip!!).use { archive ->
                val manifest = json.decodeFromString(
                    DiagnosticExportManifest.serializer(),
                    archive.readUtf8("manifest.json"),
                )
                assertEquals(42L, manifest.droppedCounts.appLogDropped)
                assertTrue(archive.readUtf8("device_info.txt").contains("Log Dropped : 42"))
            }

            val toolSummary = summarizeDiagnosticBundleZip(bundleZip)
            assertEquals(
                42L,
                toolSummary["dropped_counts"]!!.jsonObject["app_log_dropped"]!!.jsonPrimitive.long,
            )

            // 提供器抛错或返回负值时必须安全回落 0L，绝不拖垮诊断包导出
            val faultTolerantService = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(logDir, debugDir) },
                debugMode = { false },
                deviceInfo = { "model=FaultTolerant" },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { nowMs + 1_000L },
                appLogDroppedProvider = { error("provider failure") },
            )
            val fallbackZip = faultTolerantService.exportDiagnosticBundle(scope = DiagnosticExportScope.AuthAndBoot)
            assertNotNull(fallbackZip)
            assertEquals(
                0L,
                summarizeDiagnosticBundleZip(fallbackZip!!)["dropped_counts"]!!
                    .jsonObject["app_log_dropped"]!!.jsonPrimitive.long,
            )

            // 同步验证旧导出路径 diagnostics_index.json 将 .bmp 归类到 images
            val legacyZip = service.exportZip()
            assertNotNull(legacyZip)
            ZipFile(legacyZip!!).use { archive ->
                val indexObj = json.parseToJsonElement(archive.readUtf8("diagnostics_index.json")).jsonObject
                val categories = indexObj["categories"]!!.jsonObject
                assertEquals(1, categories["images"]!!.jsonPrimitive.int)
            }
        }

    @Test
    fun `oversized uncompressed maafw log uses bounded tail with truncation notice and redaction without OOM`() =
        runTest {
            val startedAtMs = 1_765_527_000_000L
            val endedAtMs = 1_765_527_120_000L
            val agg = RunProgressAggregator("app-oom-guard", clock = { startedAtMs })
            agg.beginRun(
                executionId = "run-huge-fw-1",
                plannedTasks = listOf(PlannedTaskSpec("task-1", "PetitDaily", "Daily")),
                startedAtEpochMs = startedAtMs,
            )
            agg.onTaskStarted("run-huge-fw-1", "task-1", taskAttempt = 1)
            agg.onTaskSettled(
                executionId = "run-huge-fw-1",
                taskInstanceId = "task-1",
                taskAttempt = 1,
                status = TaskLifecycleStatus.SUCCEEDED,
                eventId = "ev-ok-1",
            )
            val ended = agg.endRun("run-huge-fw-1", SessionOutcome.COMPLETED, endedAtEpochMs = endedAtMs)

            val hugeLog = File(base, "log/maafw.log").apply {
                parentFile!!.mkdirs()
                bufferedWriter(Charsets.UTF_8).use { writer ->
                    writer.write("OLD_HEAD_MARKER initial framework boot line\n")
                    val fillerLine = "2026-12-27 08:00:00.000 [INF] [Px1234] routine pipeline heartbeat payload 0123456789abcdef0123456789abcdef\n"
                    val targetBytes = LogExportService.MAX_UNIFIED_LOGCAT_BYTES + 400L * 1024L
                    var written = 64L
                    while (written < targetBytes) {
                        writer.write(fillerLine)
                        written += fillerLine.length
                    }
                    writer.write("2026-12-27 08:02:00.000 [ERR] TAIL_CRITICAL_ERROR_MARKER uid: 102863335 tcp:18421 secret=SuperSecretPw99\n")
                }
                setLastModified(endedAtMs - 1_000L)
            }
            assertTrue(hugeLog.length() > LogExportService.MAX_UNIFIED_LOGCAT_BYTES)

            val service = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(File(base, "log"), File(base, "debug")) },
                debugMode = { false },
                deviceInfo = { "Build Inference: onnx" },
                secrets = { listOf("SuperSecretPw99") },
                // 若仍按整文件大小估算，超过预算的文件可能被误判 OVER_BUDGET；有界估算应顺利打包
                maxZipBytes = 3L * 1024 * 1024,
                authoritativeSnapshotProvider = { ended },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
                nowProvider = { endedAtMs + 5_000L },
            )

            val zip = service.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val manifest = json.decodeFromString(
                    DiagnosticExportManifest.serializer(),
                    archive.readUtf8("manifest.json"),
                )
                assertFalse(
                    "framework/maafw.log must not fail or be skipped as missing: ${manifest.missingFiles}",
                    manifest.missingFiles.any { it.path == "framework/maafw.log" },
                )
                assertNotNull("framework/maafw.log must exist in zip", archive.getEntry("framework/maafw.log"))
                val exported = archive.readUtf8("framework/maafw.log")
                assertFalse("Truncated tail must drop ancient head", exported.contains("OLD_HEAD_MARKER"))
                assertTrue("Truncated tail must keep latest critical error line", exported.contains("TAIL_CRITICAL_ERROR_MARKER"))
                assertTrue("Truncated tail must include truncation notice", exported.contains("[truncated framework log]"))
                assertFalse("Exported log must redact UID", exported.contains("102863335"))
                assertFalse("Exported log must redact tcp port", exported.contains("tcp:18421"))
                assertFalse("Exported log must redact dynamic secret", exported.contains("SuperSecretPw99"))
            }
        }

    private fun ZipFile.readUtf8(entryName: String): String =
        getInputStream(getEntry(entryName)).readBytes().decodeToString()
}
