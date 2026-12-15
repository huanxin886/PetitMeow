package com.aliothmoon.maafw.remote.internal

import android.content.Context
import android.view.Surface
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.remote.resolveBackgroundControllerResolution
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.util.zip.ZipFile
import kotlin.io.path.createTempDirectory

/**
 * 核验 Commit 3 交付项：
 * 1. VirtualDisplayManager 几何/方向核验（竖屏容器宽高翻转 ORIENTATION_SWAPPED、ROTATION_NON_ZERO）；
 * 2. MaaRunner 后台控制器分辨率优先采信实测确认尺寸；
 * 3. StaleFrameGuard 在 API 29 首帧较慢或 verifyTargetWindow 不可观测时绝不误杀正常输入；
 * 4. LogExportService / LogExportController 在 App 重启后（liveSnapshot IDLE）从 SQLite 恢复最近运行现场。
 */
class VdGeometryAndExportScopeTest {

    private lateinit var base: File

    @Before
    fun setUp() {
        base = createTempDirectory("vd-geometry-export").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Default
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    @Test
    fun `evaluateConfirmation flags ORIENTATION_SWAPPED and ROTATION_NON_ZERO accurately`() {
        val req = VirtualDisplayManager.DisplayConfig(width = 1280, height = 720, dpi = 240)

        val swapped = VirtualDisplayManager.evaluateConfirmation(
            requested = req,
            displayGeneration = 1L,
            displayId = 4,
            actualWidth = 720,
            actualHeight = 1280,
            actualDpi = 240,
            rotation = Surface.ROTATION_0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = null,
        )
        assertFalse(swapped.ok)
        assertFalse(swapped.configMatched)
        assertEquals(DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH, swapped.failureCode)
        assertEquals("ORIENTATION_SWAPPED", swapped.geometryMismatchReason)

        val rotatedNonStrict = VirtualDisplayManager.evaluateConfirmation(
            requested = req,
            displayGeneration = 2L,
            displayId = 4,
            actualWidth = 1280,
            actualHeight = 720,
            actualDpi = 240,
            rotation = Surface.ROTATION_90,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = false,
            imePolicyWarning = null,
        )
        assertTrue(rotatedNonStrict.ok)
        assertFalse(rotatedNonStrict.configMatched)
        assertEquals("ROTATION_NON_ZERO", rotatedNonStrict.geometryMismatchReason)

        val exact = VirtualDisplayManager.evaluateConfirmation(
            requested = req,
            displayGeneration = 3L,
            displayId = 4,
            actualWidth = 1280,
            actualHeight = 720,
            actualDpi = 240,
            rotation = Surface.ROTATION_0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = null,
        )
        assertTrue(exact.ok)
        assertTrue(exact.configMatched)
        assertNull(exact.geometryMismatchReason)
    }

    @Test
    fun `resolveBackgroundControllerResolution prefers confirmed actual VD size and logs mismatch`() {
        val warnings = mutableListOf<String>()
        val confirm = VirtualDisplayManager.DisplayConfirmationResult(
            ok = true,
            displayGeneration = 1L,
            displayId = 5,
            requestedWidth = 1280,
            requestedHeight = 720,
            requestedDpi = 240,
            actualWidth = 720,
            actualHeight = 1280,
            actualDpi = 240,
            rotation = Surface.ROTATION_0,
            flagTier = 0,
            effectiveFlags = 0,
            effectiveFlagsDesc = "[]",
            configMatched = false,
            geometryMismatchReason = "ORIENTATION_SWAPPED",
        )

        val resolved = resolveBackgroundControllerResolution(
            payloadWidth = 1280,
            payloadHeight = 720,
            configuredWidth = 1280,
            configuredHeight = 720,
            confirmation = confirm,
            logWarn = { warnings += it },
        )
        assertEquals(720 to 1280, resolved)
        assertEquals(1, warnings.size)
        assertTrue(warnings.single().contains("ORIENTATION_SWAPPED"))
    }

    @Test
    fun `StaleFrameGuard tolerates unobservable API 29 window checks and slow first frame without false-blocking`() {
        val unobservable = ActivityUtils.TargetWindowVerification(
            targetPackage = "com.miHoYo.Planet",
            expectedDisplayId = 3,
            observedDisplayId = null,
            taskId = null,
            targetVisible = null,
            bounds = null,
            boundsSource = ActivityUtils.WindowBoundsSource.UNAVAILABLE,
            confidence = ActivityUtils.ObservationConfidence.NONE,
            matched = false,
            mismatchReason = null,
            unknownReason = ActivityUtils.UNKNOWN_TASK_INFO_UNAVAILABLE,
        )
        assertNull(
            StaleFrameGuard.resolveTargetOnExpectedDisplay(
                verification = unobservable,
                sdkInt = AndroidVersions.API_29_ANDROID_10,
                producedFrameSeq = 10L,
                isBlankSeeded = false,
            ),
        )

        val api29NotFound = unobservable.copy(mismatchReason = ActivityUtils.MISMATCH_TARGET_NOT_FOUND)
        assertNull(
            StaleFrameGuard.resolveTargetOnExpectedDisplay(
                verification = api29NotFound,
                sdkInt = AndroidVersions.API_29_ANDROID_10,
                producedFrameSeq = 0L,
                isBlankSeeded = true,
            ),
        )

        val trulyOnMainDisplay = unobservable.copy(
            observedDisplayId = 0,
            mismatchReason = ActivityUtils.MISMATCH_TARGET_ON_MAIN_DISPLAY,
        )
        assertEquals(
            false,
            StaleFrameGuard.resolveTargetOnExpectedDisplay(
                verification = trulyOnMainDisplay,
                sdkInt = AndroidVersions.API_29_ANDROID_10,
                producedFrameSeq = 10L,
                isBlankSeeded = false,
            ),
        )

        // API 29 首帧超时放宽至 30s：20s 时仍停留在宽限态（不触发 CAPTURE_STALE 恢复/中止），
        // 一旦真实首帧到达且窗口核验为未知（null），立即放行正常业务输入；满 30s 仍无帧才升级 CAPTURE_STALE。
        val policy29 = FrameHealthPolicy.forSdk(AndroidVersions.API_29_ANDROID_10)
        assertEquals(30_000L, policy29.noFirstFrameTimeoutMs)
        val triage = FrameHealthTriage(policy29)
        val sampleStart = FrameHealthSample(
            nowElapsedMs = 1_000L,
            displayModeBackground = true,
            displayId = 3,
            expectedDisplayGeneration = 1L,
            observedDisplayGeneration = 1L,
            targetOnExpectedDisplay = null,
            targetObservedDisplayId = null,
            producedFrameSeq = 0L,
            lastNewFrameElapsedMs = 0L,
            bufferReadCount = 1L,
            isSolidWhite = false,
            isSolidBlack = true,
            isBlankSeeded = true,
            lumaMin = 0,
            lumaMax = 0,
            lumaMean = 0,
            contentHash = 0L,
            targetProcessAlive = true,
        )
        val waitingAt20s = triage.evaluate(sampleStart.copy(nowElapsedMs = 21_000L))
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, waitingAt20s.status)
        assertEquals(RecoveryAction.NONE, waitingAt20s.recoveryAction)

        val firstRealFrame = triage.evaluate(
            sampleStart.copy(
                nowElapsedMs = 22_000L,
                producedFrameSeq = 1L,
                lastNewFrameElapsedMs = 22_000L,
                isSolidBlack = false,
                isBlankSeeded = false,
                lumaMin = 12,
                lumaMax = 210,
                lumaMean = 95,
                contentHash = 0x1234L,
            ),
        )
        assertEquals(FrameHealthStatus.OK, firstRealFrame.status)
        assertTrue(firstRealFrame.allowBusinessInput)

        // 独立实例验证超过 30s 仍无任何真实帧才会报 CAPTURE_STALE
        val triageTimeout = FrameHealthTriage(policy29)
        assertEquals(FrameHealthStatus.SINGLE_SOLID_TOLERATED, triageTimeout.evaluate(sampleStart).status)
        assertEquals(
            FrameHealthStatus.CAPTURE_STALE,
            triageTimeout.evaluate(sampleStart.copy(nowElapsedMs = 31_500L)).status,
        )
    }

    @Test
    fun `LogExportService recovers historical SQLite run after app restart when live snapshot is IDLE`() = runTest {
        val idleLiveSnapshot = AuthoritativeRunSnapshot(
            appSessionId = "app-session-after-restart",
            executionId = null,
            sessionPhase = SessionLifecyclePhase.IDLE,
            sessionOutcome = SessionOutcome.PENDING,
            diagnosticsHealth = DiagnosticsHealth(),
            updatedAtEpochMs = 5_000L,
        )
        val historicalFailedRun = AuthoritativeRunSnapshot(
            appSessionId = "app-session-prev",
            executionId = "exec-prev-fail-42",
            sessionPhase = SessionLifecyclePhase.ENDED,
            sessionOutcome = SessionOutcome.FAILED,
            diagnosticsHealth = DiagnosticsHealth(),
            updatedAtEpochMs = 2_000L,
        )
        val fakeStore = mockk<SingleWriterLogStore>(relaxed = true)
        coEvery { fakeStore.queryLatestSnapshot(onlyFailed = true, executionId = null) } returns historicalFailedRun
        coEvery { fakeStore.queryLatestSnapshot(onlyFailed = false, executionId = null) } returns historicalFailedRun
        coEvery { fakeStore.queryStructured(any(), any()) } returns listOf(
            StructuredLogEvent(
                appSessionId = "app-session-prev",
                executionId = "exec-prev-fail-42",
                eventId = "evt-prev-fail-1",
                source = "remote",
                wallTime = "2026-12-15T00:00:02Z",
                wallTimeEpochMs = 2_000L,
                stage = "touch",
                event = "touch.failed",
                outcome = EventOutcome.FAILED,
            ),
        )

        val svc = LogExportService(
            context = mockk<Context>(),
            baseDir = { base },
            roots = { listOf(File(base, "log")) },
            debugMode = { false },
            deviceInfo = { "device" },
            secrets = { emptyList() },
            structuredLogStore = { fakeStore },
            authoritativeSnapshotProvider = { idleLiveSnapshot },
            bootEventsProvider = { emptyList() },
            bootFilesProvider = { emptyList() },
        )

        // 重启后 liveSnapshot 为 IDLE（executionId == null），resolveDefaultScope 必须命中 SQLite 历史失败现场
        val resolvedScope = svc.resolveDefaultScope()
        assertEquals(DiagnosticExportScope.LatestFailure, resolvedScope)

        val zip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.CurrentRun)
        ZipFile(zip!!).use { archive ->
            val progress = archive.getInputStream(archive.getEntry("progress.json")).readBytes().decodeToString()
            val events = archive.getInputStream(archive.getEntry("events.jsonl")).readBytes().decodeToString()
            assertTrue("CurrentRun after restart must load SQLite run, got: $progress", "exec-prev-fail-42" in progress)
            assertTrue("Events from SQLite historical run must be exported", "evt-prev-fail-1" in events)
        }
    }
}
