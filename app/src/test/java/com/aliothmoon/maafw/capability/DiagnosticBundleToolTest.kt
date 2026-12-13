package com.aliothmoon.maafw.capability

import android.content.Context
import com.aliothmoon.maafw.di.applyDisplayPolicySource
import com.aliothmoon.maafw.log.LogExportCollector
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.mockk.coEvery
import io.mockk.mockk
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import kotlinx.serialization.json.put
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipFile

/** 验证 `export_diagnostic_bundle` 只读 MCP 工具：scope 解析、6 件核心工件完整性、display.json 状态、dropped 计数与零凭据外泄。 */
class DiagnosticBundleToolTest {

    private class InMemoryStructuredBackend : StructuredSqliteLogBackend {
        val structured = mutableListOf<StructuredLogEvent>()
        val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()

        override fun initializeSchema() = Unit
        override fun schemaVersion(): Int = 2
        override fun insertBatch(events: List<LogEvent>) = Unit
        override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
        override fun pruneOldestBeyond(maxRows: Int): Int = 0
        override fun countAll(): Int = 0
        override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
            structured += events
        }

        override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> =
            structured.filter { ev ->
                (filter.executionId == null || ev.executionId == filter.executionId) &&
                    (filter.appSessionId == null || ev.appSessionId == filter.appSessionId)
            }.take(filter.limit)

        override fun pruneStructuredBeyond(maxRows: Int): Int = 0
        override fun countStructured(): Int = structured.size
        override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
            val key = snapshot.executionId ?: "app:${snapshot.appSessionId}"
            snapshots[key] = snapshot
        }

        override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> =
            emptyList()

        override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
            snapshots.values.lastOrNull { snap ->
                (executionId == null || snap.executionId == executionId) &&
                    (!onlyFailed || snap.sessionOutcome == SessionOutcome.FAILED)
            }

        override fun close() = Unit
    }

    @Test
    fun parseScopeSupportsLatestAuthBootExecutionIdAndRejectsInvalidCombinations() {
        assertEquals(DiagnosticExportScope.CurrentRun, parseDiagnosticBundleScope(JsonObject(emptyMap())))
        assertEquals(
            DiagnosticExportScope.CurrentRun,
            parseDiagnosticBundleScope(buildJsonObject { put("scope", "latest") }),
        )
        assertEquals(
            DiagnosticExportScope.LatestFailure,
            parseDiagnosticBundleScope(buildJsonObject { put("scope", "latest_failure") }),
        )
        assertEquals(
            DiagnosticExportScope.AuthAndBoot,
            parseDiagnosticBundleScope(buildJsonObject { put("scope", "auth_boot") }),
        )
        assertEquals(
            DiagnosticExportScope.Session("exec-99"),
            parseDiagnosticBundleScope(buildJsonObject { put("execution_id", "exec-99") }),
        )
        assertEquals(
            DiagnosticExportScope.Session("exec-100"),
            parseDiagnosticBundleScope(
                buildJsonObject {
                    put("scope", "session")
                    put("execution_id", "exec-100")
                },
            ),
        )

        assertTrue(
            runCatching {
                parseDiagnosticBundleScope(buildJsonObject { put("scope", "session") })
            }.isFailure,
        )
        assertTrue(
            runCatching {
                parseDiagnosticBundleScope(
                    buildJsonObject {
                        put("scope", "auth_boot")
                        put("execution_id", "exec-1")
                    },
                )
            }.isFailure,
        )
        assertTrue(
            runCatching {
                parseDiagnosticBundleScope(buildJsonObject { put("scope", "unknown") })
            }.isFailure,
        )
    }

    @Test
    fun readOnlyExportDiagnosticBundleProducesCompleteRedactedSixArtifactSummary() = runBlocking {
        val tempDir = Files.createTempDirectory("mcp-diag-bundle-test").toFile()
        val secretToken = "deadbeef01234567".repeat(4)
        val secretPassword = "MyUltraSecretPassword#991"
        val backend = InMemoryStructuredBackend()
        val store = SingleWriterLogStore(
            backend = backend,
            baseDispatcher = Dispatchers.IO,
            appSessionId = "app-session-test-1",
        )
        try {
            val execId = "exec-20261213-01"
            store.appendStructured(
                StructuredLogEvent(
                    eventId = "ev-1",
                    appSessionId = "app-session-test-1",
                    executionId = execId,
                    stage = "run",
                    event = "patrol_tick",
                    outcome = EventOutcome.SUCCEEDED,
                    source = "app",
                    wallTime = "2026-12-13T01:00:00Z",
                    wallTimeEpochMs = 1_797_123_600_000L,
                    evidence = mapOf("authHeader" to "Bearer $secretToken"),
                ),
            )
            backend.upsertSessionSnapshot(
                AuthoritativeRunSnapshot(
                    appSessionId = "app-session-test-1",
                    executionId = execId,
                    sessionPhase = SessionLifecyclePhase.ENDED,
                    sessionOutcome = SessionOutcome.FAILED,
                    snapshotRevision = 4L,
                    updatedAtEpochMs = 1_797_123_605_000L,
                ),
            )

            val liveDisplayJson = """
                {
                  "schemaVersion": 1,
                  "executionId": "$execId",
                  "displayGeneration": 2,
                  "mode": "background",
                  "readyForBusinessInput": true,
                  "display": { "displayId": 7, "width": 1920, "height": 1080, "dpi": 280 }
                }
            """.trimIndent()
            val exportService = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { tempDir },
                roots = { listOf(File(tempDir, "log")) },
                piLogs = { LogExportCollector.PiLogs(File(tempDir, "pi"), emptyList()) },
                debugMode = { true },
                deviceInfo = { "Device: TestPhone\nToken: $secretToken\n" },
                secrets = { listOf(secretToken, secretPassword) },
                nowProvider = { 1_797_123_610_000L },
                structuredLogStore = { store },
                authoritativeSnapshotProvider = { backend.queryLatestSnapshot(execId, false) },
                displayJsonProvider = { liveDisplayJson },
                rawConfigProvider = {
                    mapOf(
                        "backend" to "SHIZUKU",
                        "resolutionPreset" to "1080p",
                        "password" to secretPassword,
                        "bearer_token" to secretToken,
                    )
                },
                bootFilesProvider = { emptyList() },
            )

            val recordedScopes = mutableListOf<DiagnosticExportScope>()
            val platform = mockk<CapabilityPlatform>(relaxed = true)
            coEvery { platform.exportDiagnosticBundle(any(), any(), any()) } coAnswers {
                val sc = firstArg<DiagnosticExportScope>()
                recordedScopes += sc
                val file = exportService.exportDiagnosticBundle(
                    scope = sc,
                    includeEvidence = secondArg(),
                    includeFrameworkLogs = thirdArg(),
                )
                if (file != null) Result.success(file) else Result.failure(IllegalStateException("null zip"))
            }

            val tool = buildExportDiagnosticBundleTool(platform)
            assertEquals(PermissionTier.READ_ONLY, tool.tier)
            assertFalse(tool.requiresConfirmationInAi)

            val registry = CapabilityRegistry(tools = listOf(tool), resources = emptyList())
            val readOnlyCtx = DefaultCapabilityContext(
                platform = platform,
                permissionChecker = { it == PermissionTier.READ_ONLY },
            )

            val result = registry.invokeTool(
                name = "export_diagnostic_bundle",
                args = buildJsonObject {
                    put("scope", "session")
                    put("execution_id", execId)
                },
                allowedTiers = setOf(PermissionTier.READ_ONLY),
                ctx = readOnlyCtx,
            )

            assertTrue("期望导出成功，实际: $result", result is CapabilityResult.Success)
            val data = (result as CapabilityResult.Success).data
            assertEquals(listOf(DiagnosticExportScope.Session(execId)), recordedScopes)

            val zipPath = data["zip_path"]!!.jsonPrimitive.content
            val zipFile = File(zipPath)
            assertTrue(zipFile.isFile)
            assertEquals(LogExportCollector.EXPORT_DIR_NAME, zipFile.parentFile?.name)
            assertEquals(64, data["zip_sha256"]!!.jsonPrimitive.content.length)
            assertTrue(data["core_artifacts_complete"]!!.jsonPrimitive.boolean)
            assertTrue(data["core_artifacts_missing"]!!.jsonArray.isEmpty())
            assertEquals(6, data["core_artifacts_present"]!!.jsonArray.size)

            val displayStatus = data["display_json_status"]!!.jsonObject
            assertTrue(displayStatus["present"]!!.jsonPrimitive.boolean)
            assertFalse(displayStatus["fallback"]!!.jsonPrimitive.boolean)
            assertEquals("background", displayStatus["mode"]!!.jsonPrimitive.content)
            assertEquals(7, displayStatus["display_id"]!!.jsonPrimitive.int)
            assertEquals(2L, displayStatus["display_generation"]!!.jsonPrimitive.long)
            assertTrue(displayStatus["ready_for_business_input"]!!.jsonPrimitive.boolean)

            val dropped = data["dropped_counts"]!!.jsonObject
            assertEquals(0L, dropped["dropped_metrics"]!!.jsonPrimitive.long)
            assertTrue(dropped["omitted_config_keys"]!!.jsonPrimitive.int >= 2)

            // 严禁在返回摘要或 ZIP 任意文件内暴露明文凭据
            val serializedResponse = data.toString()
            assertFalse(serializedResponse.contains(secretToken))
            assertFalse(serializedResponse.contains(secretPassword))
            ZipFile(zipFile).use { archive ->
                for (entry in archive.entries().toList()) {
                    if (entry.isDirectory) continue
                    val content = archive.getInputStream(entry).use { it.readBytes().toString(Charsets.UTF_8) }
                    assertFalse("ZIP 条目 ${entry.name} 不得含明文 Token", content.contains(secretToken))
                    assertFalse("ZIP 条目 ${entry.name} 不得含明文密码", content.contains(secretPassword))
                }
            }
        } finally {
            store.close()
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun authBootScopeReportsFallbackDisplayJsonStatusWhenLiveDisplayUnavailable() = runBlocking {
        val tempDir = Files.createTempDirectory("mcp-diag-auth-test").toFile()
        val exportService = LogExportService(
            context = mockk<Context>(relaxed = true),
            baseDir = { tempDir },
            roots = { listOf(File(tempDir, "log")) },
            piLogs = { LogExportCollector.PiLogs(File(tempDir, "pi"), emptyList()) },
            debugMode = { false },
            deviceInfo = { "Device: TestPhone" },
            secrets = { emptyList() },
            nowProvider = { 1_797_123_700_000L },
            structuredLogStore = { null },
            authoritativeSnapshotProvider = { null },
            displayJsonProvider = { null },
            rawConfigProvider = { emptyMap() },
            bootFilesProvider = { emptyList() },
        )
        try {
            val zip = exportService.exportDiagnosticBundle(DiagnosticExportScope.AuthAndBoot)!!
            val summary = summarizeDiagnosticBundleZip(zip)
            assertTrue(summary["core_artifacts_complete"]!!.jsonPrimitive.boolean)
            val displayStatus = summary["display_json_status"]!!.jsonObject
            assertTrue(displayStatus["present"]!!.jsonPrimitive.boolean)
            assertTrue(displayStatus["fallback"]!!.jsonPrimitive.boolean)
            assertEquals("DISPLAY_DIAGNOSTICS_UNAVAILABLE", displayStatus["unknown_reason"]!!.jsonPrimitive.content)
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun summarizeReadsRealDisplayIdAndFallsBackToWindowDisplayId() = runBlocking {
        val tempDir = Files.createTempDirectory("mcp-diag-display-id-test").toFile()
        try {
            // 1. 真实 display.json 结构（DisplayActualInfo 使用 display.id 而非 display.displayId）
            val realSchemaDisplayJson = """
                {
                  "schemaVersion": 1,
                  "executionId": "exec-1080p",
                  "displayGeneration": 2,
                  "mode": "background",
                  "requested": { "width": 1920, "height": 1080, "dpi": 280, "source": "follow_resource" },
                  "display": { "id": 11, "width": 1920, "height": 1080, "dpi": 280, "rotation": 0 },
                  "window": { "displayId": 11, "targetPackage": "com.miHoYo.Planet", "targetVisible": true },
                  "readyForBusinessInput": true
                }
            """.trimIndent()
            val overlaid = applyDisplayPolicySource(realSchemaDisplayJson, DisplayResolutionPolicy.MANUAL_FIXED.wire)
            val exportService = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { tempDir },
                roots = { listOf(File(tempDir, "log")) },
                piLogs = { LogExportCollector.PiLogs(File(tempDir, "pi"), emptyList()) },
                debugMode = { true },
                deviceInfo = { "Device: TestPhone" },
                secrets = { emptyList() },
                nowProvider = { 1_797_123_800_000L },
                structuredLogStore = { null },
                authoritativeSnapshotProvider = { null },
                displayJsonProvider = { overlaid },
                rawConfigProvider = {
                    mapOf(
                        "resolutionPreset" to "1080p",
                        "displayPolicySource" to DisplayResolutionPolicy.MANUAL_FIXED.wire,
                        "manualResolutionPinned" to "true",
                    )
                },
                bootFilesProvider = { emptyList() },
            )
            val zip = exportService.exportDiagnosticBundle(DiagnosticExportScope.CurrentRun)!!
            val summary = summarizeDiagnosticBundleZip(zip)
            val displayStatus = summary["display_json_status"]!!.jsonObject
            assertEquals(11, displayStatus["display_id"]!!.jsonPrimitive.int)
            assertEquals(2L, displayStatus["display_generation"]!!.jsonPrimitive.long)
            assertTrue(displayStatus["ready_for_business_input"]!!.jsonPrimitive.boolean)

            // 验证 ZIP 内 display.json 的 requested.source 已准确切换为 "manual"，且原字段无损保留
            ZipFile(zip).use { archive ->
                val displayEntry = archive.getEntry("display.json")!!
                val displayObj = Json.parseToJsonElement(
                    archive.getInputStream(displayEntry).use { it.readBytes().toString(Charsets.UTF_8) },
                ).jsonObject
                val requestedObj = displayObj["requested"]!!.jsonObject
                assertEquals("manual", requestedObj["source"]!!.jsonPrimitive.content)
                assertEquals(1920, requestedObj["width"]!!.jsonPrimitive.int)
                assertEquals(1080, requestedObj["height"]!!.jsonPrimitive.int)
                assertEquals(280, requestedObj["dpi"]!!.jsonPrimitive.int)
                assertEquals(11, displayObj["display"]!!.jsonObject["id"]!!.jsonPrimitive.int)
            }

            // 切回 follow_resource 同样准确还原
            val reverted = applyDisplayPolicySource(overlaid, DisplayResolutionPolicy.FOLLOW_RESOURCE.wire)
            val revertedRequested = Json.parseToJsonElement(reverted).jsonObject["requested"]!!.jsonObject
            assertEquals("follow_resource", revertedRequested["source"]!!.jsonPrimitive.content)

            // 2. display 为 null 时回退读取 window.displayId
            val windowFallbackJson = """
                {
                  "schemaVersion": 1,
                  "displayGeneration": 3,
                  "mode": "background",
                  "requested": { "width": 1920, "height": 1080, "dpi": 280, "source": "manual" },
                  "display": null,
                  "window": { "displayId": 12, "targetPackage": "com.miHoYo.Planet", "targetVisible": true },
                  "readyForBusinessInput": false
                }
            """.trimIndent()
            val fallbackService = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { tempDir },
                roots = { listOf(File(tempDir, "log")) },
                piLogs = { LogExportCollector.PiLogs(File(tempDir, "pi"), emptyList()) },
                debugMode = { true },
                deviceInfo = { "Device: TestPhone" },
                secrets = { emptyList() },
                nowProvider = { 1_797_123_801_000L },
                structuredLogStore = { null },
                authoritativeSnapshotProvider = { null },
                displayJsonProvider = { windowFallbackJson },
                rawConfigProvider = { emptyMap() },
                bootFilesProvider = { emptyList() },
            )
            val fallbackZip = fallbackService.exportDiagnosticBundle(DiagnosticExportScope.CurrentRun)!!
            val fallbackSummary = summarizeDiagnosticBundleZip(fallbackZip)
            assertEquals(
                12,
                fallbackSummary["display_json_status"]!!.jsonObject["display_id"]!!.jsonPrimitive.int,
            )
        } finally {
            tempDir.deleteRecursively()
        }
    }
}
