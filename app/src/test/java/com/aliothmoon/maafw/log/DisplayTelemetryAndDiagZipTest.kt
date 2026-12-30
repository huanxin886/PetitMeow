package com.aliothmoon.maafw.log

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.remote.internal.PowerController
import com.aliothmoon.maafw.runner.DisplayActualInfo
import com.aliothmoon.maafw.runner.DisplayCaptureInfo
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayFrameHealthInfo
import com.aliothmoon.maafw.runner.DisplayRequestedSpec
import com.aliothmoon.maafw.runner.DisplaySizeInfo
import com.aliothmoon.maafw.runner.DisplayWindowInfo
import com.aliothmoon.maafw.third.wrappers.PowerManager
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.double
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
 * 核验 Commit 5 全链路遥测补齐与隐私脱敏红线：
 * 1. display.json 完整输出全部 14 项关键字段（帧率口径 SF/CAP、建屏路径、保活、唤醒态、触控后端与计数、远端身份、实测几何）；
 * 2. 未观测字段显式输出 null 并附明确 telemetryUnknownReasons，绝不伪造帧率或数据；
 * 3. current_run 诊断包正确附带 runs/report.json 与脱敏 app/app_tail.log，严格零裸 UID、零明文 Token、零内网 IP。
 */
class DisplayTelemetryAndDiagZipTest {

    private lateinit var base: File
    private val defaultPowerManager = PowerController.powerManager

    @Before
    fun setUp() {
        base = createTempDirectory("display-telemetry-diag").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Default
    }

    @After
    fun tearDown() {
        PowerController.powerManager = defaultPowerManager
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    @Test
    fun `display_json serializes all 14 observed telemetry fields accurately`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-telemetry-1",
            mode = "background",
            requested = DisplayRequestedSpec(1280, 720, 240, "manual"),
            displayGeneration = 3L,
            display = DisplayActualInfo(
                id = 5,
                width = 1280,
                height = 720,
                dpi = 240,
                rotation = 0,
                flagTier = 0,
                flags = "[TRUSTED, OWN_DISPLAY_GROUP]",
            ),
            window = DisplayWindowInfo(
                displayId = 5,
                targetPackage = "com.miHoYo.Planet",
                targetVisible = true,
                bounds = listOf(0, 0, 1280, 720),
                source = "task_info",
                confidence = "high",
            ),
            capture = DisplayCaptureInfo(1280, 720, frameId = 42L, ageMs = 16L),
            controllerRaw = DisplaySizeInfo(1280, 720),
            cachedImage = DisplaySizeInfo(1280, 720),
            frameHealth = DisplayFrameHealthInfo(status = "OK"),
            creationPath = "config_builder_60hz",
            requestedRefreshRate = 60.0,
            displayGroupId = 2,
            renderFrameRate = 60.0,
            fpsSource = "task_fps",
            fpsSourceDetail = "task_fps",
            observedFps = 59.8,
            keepAliveMode = PowerController.KEEP_ALIVE_MODE_TASK,
            displayAwakeState = "awake",
            touchBackend = "shell_fallback",
            touchInjectDropCount = 4L,
            touchSecurityExceptionCount = 2L,
            touchConsecutiveFailureCount = 2,
            touchLastRejectionReason = "SECURITY_EXCEPTION_INJECT_EVENTS",
            touchShellFallbackCount = 7L,
            touchShellFallbackSuccessCount = 7L,
            remoteUid = 0,
            focusBoostEnabled = true,
            focusBoostState = "focused_vd",
        )

        val encoded = DisplayDiagnosticsBuilder.encodeToJson(snapshot)
        val json = Json.parseToJsonElement(encoded).jsonObject

        assertEquals("config_builder_60hz", json["creationPath"]!!.jsonPrimitive.content)
        assertEquals(60.0, json["requestedRefreshRate"]!!.jsonPrimitive.double, 0.001)
        assertEquals(2, json["displayGroupId"]!!.jsonPrimitive.int)
        assertEquals(60.0, json["renderFrameRate"]!!.jsonPrimitive.double, 0.001)
        assertEquals("SF", json["fpsSource"]!!.jsonPrimitive.content)
        assertEquals(59.8, json["observedFps"]!!.jsonPrimitive.double, 0.001)
        assertEquals("task", json["keepAliveMode"]!!.jsonPrimitive.content)
        assertEquals("awake", json["displayAwakeState"]!!.jsonPrimitive.content)
        assertEquals("shell_fallback", json["touchBackend"]!!.jsonPrimitive.content)
        assertEquals(4L, json["touchInjectDropCount"]!!.jsonPrimitive.long)
        assertEquals(2L, json["touchSecurityExceptionCount"]!!.jsonPrimitive.long)
        assertEquals(0, json["remoteUid"]!!.jsonPrimitive.int)
        assertEquals("root", json["remoteRole"]!!.jsonPrimitive.content)
        assertEquals(1280, json["actualDisplaySize"]!!.jsonObject["width"]!!.jsonPrimitive.int)
        assertEquals(720, json["actualDisplaySize"]!!.jsonObject["height"]!!.jsonPrimitive.int)
        assertEquals(0, json["actualRotation"]!!.jsonPrimitive.int)
        assertEquals("CAP", DisplayDiagnosticsBuilder.normalizeFpsSource("frame_count"))
        assertEquals("shell", DisplayDiagnosticsBuilder.remoteRoleForUid(2000))
        assertTrue(snapshot.telemetryUnknownReasons.isEmpty())
    }

    @Test
    fun `unobserved telemetry fields serialize as explicit null with explicit reasons and zero fabrication`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = null,
            mode = "background",
            requested = DisplayRequestedSpec(1280, 720, 240, "follow_resource"),
            displayGeneration = null,
            display = null,
            window = DisplayWindowInfo(displayId = null, targetVisible = null),
            capture = null,
            controllerRaw = null,
            cachedImage = null,
            frameHealth = DisplayFrameHealthInfo(status = "SINGLE_SOLID_TOLERATED"),
            creationPath = null,
            requestedRefreshRate = 0.0,
            displayGroupId = -1,
            renderFrameRate = -1.0,
            fpsSource = "none",
            observedFps = -1.0,
            keepAliveMode = null,
            displayAwakeState = null,
            touchBackend = null,
            remoteUid = null,
            telemetryUnknownReasons = mapOf(
                "displayAwakeState" to "api_below_34_per_display_power_unavailable",
                "fpsSource" to "fps_monitor_inactive",
            ),
        )

        val encoded = DisplayDiagnosticsBuilder.encodeToJson(snapshot)
        val json = Json.parseToJsonElement(encoded).jsonObject
        for (field in listOf(
            "creationPath",
            "requestedRefreshRate",
            "displayGroupId",
            "renderFrameRate",
            "fpsSource",
            "observedFps",
            "keepAliveMode",
            "displayAwakeState",
            "touchBackend",
            "remoteUid",
            "remoteRole",
            "actualDisplaySize",
            "actualRotation",
        )) {
            assertEquals("Unobserved field $field must be explicit null", JsonNull, json[field])
        }
        val reasons = json["telemetryUnknownReasons"]!!.jsonObject
        assertEquals("api_below_34_per_display_power_unavailable", reasons["displayAwakeState"]!!.jsonPrimitive.content)
        assertEquals("fps_monitor_inactive", reasons["fpsSource"]!!.jsonPrimitive.content)
        assertNotNull(reasons["renderFrameRate"])
        assertNotNull(reasons["actualDisplaySize"])
    }

    @Test
    fun `PowerController queryDisplayAwakeState reports awake asleep or null without touching Display 0`() {
        val pm = mockk<PowerManager>()
        PowerController.powerManager = { pm }

        // Display #0 或 API < 34 绝不查询并返回 null + 原因
        assertNull(PowerController.queryDisplayAwakeState(0, AndroidVersions.API_35_ANDROID_15))
        assertEquals("no_active_virtual_display", PowerController.queryDisplayAwakeUnknownReason(0, AndroidVersions.API_35_ANDROID_15))
        assertNull(PowerController.queryDisplayAwakeState(5, AndroidVersions.API_33_ANDROID_13))
        assertEquals("api_below_34_per_display_power_unavailable", PowerController.queryDisplayAwakeUnknownReason(5, AndroidVersions.API_33_ANDROID_13))

        every { pm.isScreenOnOrNull(5) } returns true
        assertEquals("awake", PowerController.queryDisplayAwakeState(5, AndroidVersions.API_34_ANDROID_14))
        assertNull(PowerController.queryDisplayAwakeUnknownReason(5, AndroidVersions.API_34_ANDROID_14))

        every { pm.isScreenOnOrNull(5) } returns false
        assertEquals("asleep", PowerController.queryDisplayAwakeState(5, AndroidVersions.API_34_ANDROID_14))

        every { pm.isScreenOnOrNull(5) } returns null
        assertNull(PowerController.queryDisplayAwakeState(5, AndroidVersions.API_34_ANDROID_14))
        assertEquals("power_manager_state_unavailable", PowerController.queryDisplayAwakeUnknownReason(5, AndroidVersions.API_34_ANDROID_14))
    }

    @Test
    fun `current_run diagnostic ZIP attaches redacted runs_report and bounded app_tail without PII leaks`() = runTest {
        val logDir = File(base, "log").apply { mkdirs() }
        val debugDir = File(base, "debug").apply { mkdirs() }
        val runDir = File(debugDir, "runs/exec-run-99").apply { mkdirs() }

        File(runDir, "report.json").writeText(
            """{"runId":"exec-run-99","note":"uid=100861234 connected 192.168.1.88:5555 token=super_secret_tok_999"}""",
        )

        // 生成 500 行 app.log，尾部含敏感 UID、Token、内网 IP 与常规关键事件
        val appLogLines = (1..498).map { "2026-12-15 12:00:00 I/App line-$it" } + listOf(
            "2026-12-15 12:01:00 W/Touch INJECT_EVENTS failed uid=100861234 Bearer sk-abc1234567890xyz host=10.0.0.42",
            "2026-12-15 12:01:01 I/Touch fallback=shell_fallback mySecretPin9876",
        )
        File(logDir, "app.log").writeText(appLogLines.joinToString("\n"))

        val liveSnapshot = AuthoritativeRunSnapshot(
            appSessionId = "app-session-1",
            executionId = "exec-run-99",
            sessionPhase = SessionLifecyclePhase.ENDED,
            sessionOutcome = SessionOutcome.COMPLETED,
            diagnosticsHealth = DiagnosticsHealth(),
            updatedAtEpochMs = 10_000L,
        )
        val svc = LogExportService(
            context = mockk<Context>(),
            baseDir = { base },
            roots = { listOf(logDir, debugDir) },
            debugMode = { false },
            deviceInfo = { "device=test" },
            secrets = { listOf("mySecretPin9876") },
            authoritativeSnapshotProvider = { liveSnapshot },
            bootEventsProvider = { emptyList() },
            bootFilesProvider = { emptyList() },
        )

        val zip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
        assertNotNull(zip)
        ZipFile(zip!!).use { archive ->
            val reportEntry = archive.getEntry("runs/report.json")
            assertNotNull("Expected runs/report.json in current_run ZIP", reportEntry)
            val reportBody = archive.getInputStream(reportEntry).readBytes().decodeToString()
            assertTrue("exec-run-99" in reportBody)
            assertFalse("Raw UID must be scrubbed from report.json", "100861234" in reportBody)
            assertFalse("LAN IP must be scrubbed from report.json", "192.168.1.88" in reportBody)
            assertFalse("Token must be scrubbed from report.json", "super_secret_tok_999" in reportBody)

            val tailEntry = archive.getEntry("app/app_tail.log")
            assertNotNull("Expected app/app_tail.log in current_run ZIP", tailEntry)
            val tailBody = archive.getInputStream(tailEntry).readBytes().decodeToString()
            assertTrue("Tail must contain latest touch fallback event", "fallback=shell_fallback" in tailBody)
            assertTrue("Tail must be bounded to <= 400 lines", tailBody.lines().size <= LogExportCollector.DEFAULT_APP_LOG_TAIL_LINES)
            assertFalse("Old line-1 must be trimmed by tail bound", "line-1\n" in tailBody)
            assertFalse("Raw UID must be scrubbed from app_tail.log", "100861234" in tailBody)
            assertFalse("Bearer token must be scrubbed from app_tail.log", "sk-abc1234567890xyz" in tailBody)
            assertFalse("LAN IP must be scrubbed from app_tail.log", "10.0.0.42" in tailBody)
            assertFalse("Dynamic secret must be scrubbed from app_tail.log", "mySecretPin9876" in tailBody)
        }
    }

    @Test
    fun `collectLatestRunReport and exportDiagnosticBundle strictly prevent cross-run report contamination`() = runTest {
        val debugDir = File(base, "debug").apply { mkdirs() }
        val otherRunDir = File(debugDir, "runs/exec-ok-2").apply { mkdirs() }
        File(otherRunDir, "report.json").writeText("""{"runId":"exec-ok-2","status":"ok"}""")

        // 无 runId 或目标轮次 exec-fail-1 无 report.json 时，绝不可串包塞入 exec-ok-2 的报告
        assertNull(LogExportCollector.collectLatestRunReport(listOf(debugDir), null))
        assertNull(LogExportCollector.collectLatestRunReport(listOf(debugDir), ""))
        assertNull(LogExportCollector.collectLatestRunReport(listOf(debugDir), "exec-fail-1"))
        assertNotNull(LogExportCollector.collectLatestRunReport(listOf(debugDir), "exec-ok-2"))

        val failedWithoutReport = AuthoritativeRunSnapshot(
            appSessionId = "app-session-1",
            executionId = "exec-fail-1",
            sessionPhase = SessionLifecyclePhase.ENDED,
            sessionOutcome = SessionOutcome.FAILED,
            diagnosticsHealth = DiagnosticsHealth(),
            updatedAtEpochMs = 10_000L,
        )
        val svc = LogExportService(
            context = mockk<Context>(),
            baseDir = { base },
            roots = { listOf(debugDir) },
            debugMode = { false },
            deviceInfo = { "device=test" },
            secrets = { emptyList() },
            authoritativeSnapshotProvider = { failedWithoutReport },
            bootEventsProvider = { emptyList() },
            bootFilesProvider = { emptyList() },
        )
        val zip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.LatestFailure)
        assertNotNull(zip)
        ZipFile(zip!!).use { archive ->
            assertNull(
                "Must not contaminate exec-fail-1 ZIP with exec-ok-2 report.json",
                archive.getEntry("runs/report.json"),
            )
        }
    }

    @Test
    fun `display diagnostics distinguish process-level touchShellFallbackCount from per-run runTouchShellFallbackCount`() {
        ShellTouchFallback.resetForTest()
        try {
            ShellTouchFallback.setExecutorForTest { _, _ ->
                ShellTouchFallback.ExecResult(true, false, 0, "")
            }
            // 轮次 1：发生 2 次 shell fallback
            assertTrue(ShellTouchFallback.dispatchTap(5, 100, 100, 20L, 1280, 720, false))
            assertTrue(ShellTouchFallback.dispatchTap(5, 120, 120, 20L, 1280, 720, false))
            val run1Diag = InputControlUtils.getDiagnostics()
            assertEquals(2L, run1Diag.shellFallbackAttemptCount)
            assertEquals(2L, run1Diag.runShellFallbackAttemptCount)
            assertEquals(2L, run1Diag.runShellFallbackSuccessCount)

            // 轮次 2 启动：仅清零当轮计数，进程级累计继续保留
            ShellTouchFallback.resetRunCounters()
            val run2StartDiag = InputControlUtils.getDiagnostics()
            assertEquals(2L, run2StartDiag.shellFallbackAttemptCount)
            assertEquals(0L, run2StartDiag.runShellFallbackAttemptCount)
            assertEquals(0L, run2StartDiag.runShellFallbackSuccessCount)

            // 轮次 2 发生 1 次 fallback：进程级=3，当轮=1
            assertTrue(ShellTouchFallback.dispatchTap(5, 140, 140, 20L, 1280, 720, false))
            val run2EndDiag = InputControlUtils.getDiagnostics()
            assertEquals(3L, run2EndDiag.shellFallbackAttemptCount)
            assertEquals(1L, run2EndDiag.runShellFallbackAttemptCount)
            assertEquals(1L, run2EndDiag.runShellFallbackSuccessCount)

            val snap = DisplayDiagnosticsBuilder.build(
                executionId = "exec-run-2",
                mode = "background",
                requested = DisplayRequestedSpec(1280, 720, 240, "follow_resource"),
                displayGeneration = 1L,
                display = DisplayActualInfo(5, 1280, 720, 240, 0, 0, "[TRUSTED]"),
                window = DisplayWindowInfo(5, "com.miHoYo.Planet", true, listOf(0, 0, 1280, 720)),
                capture = DisplayCaptureInfo(1280, 720, frameId = 10L, ageMs = 16L),
                controllerRaw = DisplaySizeInfo(1280, 720),
                cachedImage = DisplaySizeInfo(1280, 720),
                frameHealth = DisplayFrameHealthInfo(status = "OK"),
                touchShellFallbackCount = run2EndDiag.shellFallbackAttemptCount,
                touchShellFallbackSuccessCount = run2EndDiag.shellFallbackSuccessCount,
                runTouchShellFallbackCount = run2EndDiag.runShellFallbackAttemptCount,
                runTouchShellFallbackSuccessCount = run2EndDiag.runShellFallbackSuccessCount,
            )
            val encoded = Json.parseToJsonElement(DisplayDiagnosticsBuilder.encodeToJson(snap)).jsonObject
            assertEquals(3L, encoded["touchShellFallbackCount"]!!.jsonPrimitive.long)
            assertEquals(3L, encoded["touchShellFallbackSuccessCount"]!!.jsonPrimitive.long)
            assertEquals(1L, encoded["runTouchShellFallbackCount"]!!.jsonPrimitive.long)
            assertEquals(1L, encoded["runTouchShellFallbackSuccessCount"]!!.jsonPrimitive.long)
        } finally {
            ShellTouchFallback.resetForTest()
        }
    }

    @Test
    fun `display_json serializes L1 to L4 recovery and firstFrameMs telemetry and stays backward compatible with legacy JSON`() {
        val snapshot = DisplayDiagnosticsBuilder.build(
            executionId = "exec-l4-telemetry",
            mode = "background",
            requested = DisplayRequestedSpec(1280, 720, 240, "follow_resource"),
            displayGeneration = 4L,
            display = DisplayActualInfo(66, 1280, 720, 240, 0, 0, "[TRUSTED]"),
            window = DisplayWindowInfo(66, "com.miHoYo.Planet", true, listOf(0, 0, 1280, 720)),
            capture = DisplayCaptureInfo(1280, 720, frameId = 18L, ageMs = 12L),
            controllerRaw = DisplaySizeInfo(1280, 720),
            cachedImage = DisplaySizeInfo(1280, 720),
            frameHealth = DisplayFrameHealthInfo(status = "OK"),
            l1ToL3LastResult = "circuit_broken",
            l1ToL3CircuitBroken = true,
            l4TriggerCount = 1L,
            l4LastReason = "l1_to_l3_circuit_broken",
            l4RecreatedVd = true,
            l4PrevDisplayGeneration = 3L,
            l4NewDisplayGeneration = 4L,
            lastAppStartFirstFrameMs = 420L,
            lastAppStartOutcome = "package_not_found",
        )

        val encoded = DisplayDiagnosticsBuilder.encodeToJson(snapshot)
        val json = Json.parseToJsonElement(encoded).jsonObject
        assertEquals(1, json["schemaVersion"]!!.jsonPrimitive.int)
        assertEquals("circuit_broken", json["l1ToL3LastResult"]!!.jsonPrimitive.content)
        assertEquals(true, json["l1ToL3CircuitBroken"]!!.jsonPrimitive.boolean)
        assertEquals(1L, json["l4TriggerCount"]!!.jsonPrimitive.long)
        assertEquals("l1_to_l3_circuit_broken", json["l4LastReason"]!!.jsonPrimitive.content)
        assertEquals(true, json["l4RecreatedVd"]!!.jsonPrimitive.boolean)
        assertEquals(3L, json["l4PrevDisplayGeneration"]!!.jsonPrimitive.long)
        assertEquals(4L, json["l4NewDisplayGeneration"]!!.jsonPrimitive.long)
        assertEquals(420L, json["lastAppStartFirstFrameMs"]!!.jsonPrimitive.long)
        assertEquals("package_not_found", json["lastAppStartOutcome"]!!.jsonPrimitive.content)

        // 验证旧版 display.json（不含上述新增可选字段）可无损反序列化且保持 schemaVersion=1
        val legacyJson = """
            {
              "schemaVersion": 1,
              "mode": "background",
              "requested": {"width": 1280, "height": 720, "dpi": 240, "source": "follow_resource"},
              "window": {"displayId": 5, "targetVisible": true},
              "touchMapping": {"inputSpace": "cachedImage", "scaledBy": "MaaFramework", "verified": true},
              "frameHealth": {"status": "OK"}
            }
        """.trimIndent()
        val decodedLegacy = DisplayDiagnosticsBuilder.decodeFromJson(legacyJson)
        assertEquals(1, decodedLegacy.schemaVersion)
        assertNull(decodedLegacy.l1ToL3LastResult)
        assertNull(decodedLegacy.l1ToL3CircuitBroken)
        assertNull(decodedLegacy.l4TriggerCount)
        assertNull(decodedLegacy.l4LastReason)
        assertNull(decodedLegacy.l4RecreatedVd)
        assertNull(decodedLegacy.l4PrevDisplayGeneration)
        assertNull(decodedLegacy.l4NewDisplayGeneration)
        assertNull(decodedLegacy.lastAppStartFirstFrameMs)
        assertNull(decodedLegacy.lastAppStartOutcome)
    }
}
