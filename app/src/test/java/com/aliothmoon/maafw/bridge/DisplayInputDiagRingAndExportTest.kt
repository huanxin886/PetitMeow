package com.aliothmoon.maafw.bridge

import android.content.Context
import android.os.SystemClock
import android.view.InputEvent
import android.view.MotionEvent
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.remote.internal.FrameHealthPolicy
import com.aliothmoon.maafw.remote.internal.FrameHealthSample
import com.aliothmoon.maafw.remote.internal.FrameHealthStatus
import com.aliothmoon.maafw.remote.internal.FrameHealthTriage
import com.aliothmoon.maafw.remote.internal.RecoveryAction
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard
import com.aliothmoon.maafw.remote.internal.executeStaleFrameVerdict
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.InputManager
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportManifest
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkObject
import io.mockk.unmockkStatic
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
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.zip.ZipFile
import kotlin.io.path.createTempDirectory

/**
 * Shift-Left 回归测试（P3-2）：
 * 1. 验证 [DisplayInputDiagRingBuffer] 定长有界驱逐（覆盖最旧项、按时间序输出纯 ASCII JSONL）；
 * 2. 验证多线程并发写入线程安全不丢序不崩；
 * 3. 验证 [InputControlUtils] / [DriverClass] / [StaleFrameGuard] / [executeStaleFrameVerdict] 写入关键字段且遵守敏感输入脱敏；
 * 4. 验证 [LogExportService] 将环形事件导出至 `runtime/display_input_events.jsonl` 并纳入 `manifest.json` 校验和、脱敏与体积预算。
 */
class DisplayInputDiagRingAndExportTest {

    private lateinit var base: File
    private lateinit var inputManager: InputManager
    private val json = Json { ignoreUnknownKeys = true }

    @Before
    fun setUp() {
        base = createTempDirectory("display-input-diag-ring").toFile()
        inputManager = mockk(relaxed = true)
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Default

        mockkStatic(Ln::class, SystemClock::class)
        every { SystemClock.elapsedRealtime() } returns 12_345L
        every { SystemClock.elapsedRealtimeNanos() } returns 12_345_000_000L
        every { SystemClock.uptimeMillis() } returns 5_000L
        every { SystemClock.sleep(any()) } just runs
        every { Ln.i(any<String>()) } just runs
        every { Ln.w(any<String>()) } just runs
        every { Ln.w(any<String>(), any()) } just runs

        InputControlUtils.manager = inputManager
        InputControlUtils.displayBridge = object : InputControlUtils.DisplayBridge {
            override fun setDisplayId(event: InputEvent, displayId: Int): Boolean = true
            override fun isDisplayPresent(displayId: Int): Boolean = true
            override fun displaySnapshot(displayId: Int): String = " displays=[0,5]"
            override fun eventDisplayIdForLog(event: InputEvent): String = "5"
        }
        InputControlUtils.eventFactory = InputControlUtils.EventFactory { _, _, action, _, _, coords ->
            mockk(relaxed = true) {
                every { getX(any()) } returns coords[0].x
                every { getY(any()) } returns coords[0].y
                every { actionMasked } returns (action and MotionEvent.ACTION_MASK)
                every { getPointerId(any()) } returns 0
            }
        }
        DriverClass.resetForTest()
        StaleFrameGuard.resetForTest()
        DisplayInputDiagRing.clear()
    }

    @After
    fun tearDown() {
        DriverClass.resetForTest()
        StaleFrameGuard.resetForTest()
        DisplayInputDiagRing.clear()
        InputControlUtils.manager = null
        InputControlUtils.displayBridge = InputControlUtils.DEFAULT_DISPLAY_BRIDGE
        InputControlUtils.eventFactory = InputControlUtils.DEFAULT_EVENT_FACTORY
        unmockkStatic(Ln::class, SystemClock::class)
        unmockkObject(MaaDispatchers)
        base.deleteRecursively()
    }

    @Test
    fun `ring buffer enforces bounded capacity and evicts oldest entries in chronological order`() {
        val fakeWall = AtomicLong(1_766_900_000_000L)
        val fakeMono = AtomicLong(1_000L)
        val ring = DisplayInputDiagRingBuffer(
            capacity = 5,
            wallClockMs = { fakeWall.addAndGet(100L) },
            monoClockMs = { fakeMono.addAndGet(100L) },
        )

        for (i in 1..12) {
            ring.recordTouchEvent(
                source = "InputControlUtils",
                event = "inject_dropped",
                displayId = 5,
                action = "DOWN",
                contact = 0,
                x = 100 + i,
                y = 200 + i,
                failureKind = "DISPATCHER_DROPPED",
                reason = "drop_$i",
                backend = "inject",
                consecutive = i,
            )
        }

        assertEquals(5, ring.size())
        assertEquals(7L, ring.evictedCount())
        val snap = ring.snapshot()
        assertEquals(listOf(8L, 9L, 10L, 11L, 12L), snap.map { it.seq })
        assertEquals(listOf("drop_8", "drop_9", "drop_10", "drop_11", "drop_12"), snap.map { it.reason })

        val lines = ring.exportJsonl().trimEnd().lines()
        assertEquals(5, lines.size)
        val firstObj = json.parseToJsonElement(lines.first()).jsonObject
        assertEquals(8L, firstObj["seq"]!!.jsonPrimitive.long)
        assertEquals(5, firstObj["displayId"]!!.jsonPrimitive.int)
        assertEquals("InputControlUtils", firstObj["src"]!!.jsonPrimitive.content)
        assertEquals("inject_dropped", firstObj["event"]!!.jsonPrimitive.content)
        assertEquals("DISPATCHER_DROPPED", firstObj["failureKind"]!!.jsonPrimitive.content)
        assertEquals(108, firstObj["x"]!!.jsonPrimitive.int)
        assertEquals(208, firstObj["y"]!!.jsonPrimitive.int)
        assertTrue(lines.all { line -> line.all { ch -> ch.code in 0x20..0x7E } })
    }

    @Test
    fun `ring buffer handles concurrent multi-thread writes safely with monotonic sequence`() {
        val ring = DisplayInputDiagRingBuffer(capacity = 200)
        val threads = 8
        val perThread = 100
        val pool = Executors.newFixedThreadPool(threads)
        val ready = CountDownLatch(threads)
        val go = CountDownLatch(1)
        val done = CountDownLatch(threads)
        val failed = AtomicBoolean(false)

        try {
            repeat(threads) { tid ->
                pool.execute {
                    ready.countDown()
                    go.await(5, TimeUnit.SECONDS)
                    try {
                        for (i in 0 until perThread) {
                            ring.recordTouchEvent(
                                source = "DriverClass",
                                event = "touch_down_failed",
                                displayId = 5,
                                action = "DOWN",
                                contact = tid % 4,
                                x = tid * 10 + i,
                                y = 360,
                                failureKind = "DROPPED",
                                reason = "t${tid}_$i",
                                backend = "inject",
                                consecutive = i + 1,
                            )
                        }
                    } catch (_: Throwable) {
                        failed.set(true)
                    } finally {
                        done.countDown()
                    }
                }
            }
            assertTrue(ready.await(5, TimeUnit.SECONDS))
            go.countDown()
            assertTrue(done.await(10, TimeUnit.SECONDS))
        } finally {
            pool.shutdownNow()
        }

        assertFalse("Concurrent writes must not throw", failed.get())
        assertEquals(200, ring.size())
        assertEquals(600L, ring.evictedCount())
        val snap = ring.snapshot()
        assertEquals(200, snap.size)
        for (i in 1 until snap.size) {
            assertTrue("Sequence must stay strictly increasing", snap[i].seq > snap[i - 1].seq)
        }
        val lines = ring.exportJsonl().trimEnd().lines()
        assertEquals(200, lines.size)
        lines.forEach { line ->
            val obj = json.parseToJsonElement(line).jsonObject
            assertEquals("DriverClass", obj["src"]!!.jsonPrimitive.content)
            assertEquals(5, obj["displayId"]!!.jsonPrimitive.int)
        }
    }

    @Test
    fun `InputControlUtils DriverClass and StaleFrameGuard populate ring with key fields and honor sensitive redaction`() {
        // 1. InputControlUtils direct drop & SecurityException
        every { inputManager.injectInputEvent(any(), any()) } returns false
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_DISPATCHER_DROPPED
        assertEquals(InputControlUtils.TouchResult.DROPPED, InputControlUtils.down(410, 520, 0, 5))

        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_SECURITY_INJECT_EVENTS
        assertEquals(InputControlUtils.TouchResult.DROPPED, InputControlUtils.down(415, 525, 0, 5))

        // 2. Sensitive input must redact coordinates and reason
        InputControlUtils.beginSensitiveInput()
        try {
            assertEquals(InputControlUtils.TouchResult.DROPPED, InputControlUtils.down(999, 888, 0, 5))
        } finally {
            InputControlUtils.endSensitiveInput()
        }

        // 3. DriverClass touchDown failure & shell_fallback switch
        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.DISPATCHER_DROPPED
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_DISPATCHER_DROPPED
        assertFalse(DriverClass.touchDown(320, 440, 1, 5))

        every { inputManager.lastFailureKind } returns InputManager.InjectionFailureKind.SECURITY_EXCEPTION
        every { inputManager.lastFailureReason } returns InputManager.FAILURE_SECURITY_INJECT_EVENTS
        assertTrue(DriverClass.touchDown(330, 450, 0, 5))

        // 3b. shell_fallback touchUp failure must strip raw stderr/path tail after ':' before recording into ring
        ShellTouchFallback.setExecutorForTest { _, _ ->
            ShellTouchFallback.ExecResult(
                false,
                false,
                1,
                "/data/local/tmp/secret_path uid=102863335 permission denied",
            )
        }
        assertFalse(DriverClass.touchUp(330, 450, 0, 5))
        assertEquals(
            "SHELL_FALLBACK_EXIT_1",
            DriverClass.extractDiagErrorCodePrefix("SHELL_FALLBACK_EXIT_1:/data/local/tmp/foo"),
        )
        assertEquals(
            "SHELL_FALLBACK_TIMEOUT",
            DriverClass.extractDiagErrorCodePrefix("SHELL_FALLBACK_TIMEOUT"),
        )

        // 4. StaleFrameGuard verdict & executeStaleFrameVerdict recovery outcome
        val triage = FrameHealthTriage(FrameHealthPolicy(maxRecoveryAttempts = 1))
        val staleVerdict = StaleFrameGuard.evaluateSampleForTest(
            triage = triage,
            sample = FrameHealthSample(
                nowElapsedMs = 20_000L,
                displayModeBackground = true,
                displayId = 5,
                expectedDisplayGeneration = 2L,
                observedDisplayGeneration = 2L,
                targetOnExpectedDisplay = false,
                targetObservedDisplayId = 0,
                producedFrameSeq = 42L,
                lastNewFrameElapsedMs = 19_900L,
                bufferReadCount = 10L,
                isSolidWhite = false,
                isSolidBlack = false,
                isBlankSeeded = false,
                lumaMin = 10,
                lumaMax = 200,
                lumaMean = 100,
                contentHash = 1234L,
                targetProcessAlive = true,
            ),
        )
        assertEquals(FrameHealthStatus.DISPLAY_TARGET_MISMATCH, staleVerdict.status)
        assertEquals(RecoveryAction.CONTROLLED_RECOVER, staleVerdict.recoveryAction)

        // DriverClass touchDown while blocked by StaleFrameGuard
        assertFalse(DriverClass.touchDown(200, 300, 2, 5))

        val outcome = executeStaleFrameVerdict(
            verdict = staleVerdict,
            releaseAutomationTouches = {},
            recoveryInProgress = AtomicBoolean(false),
            isDestroyed = { false },
            isBackgroundMode = { true },
            isRunnerRunning = { true },
            activeVirtualDisplayId = { 5 },
            currentDisplayGeneration = { 2L },
            resolveTargetPackage = { "com.miHoYo.Planet" },
            isTargetOnDisplay = { _, _ -> false },
            ensureDisplayAwake = { true },
            refreshDisplayReadback = { true },
            repinAppToDisplay = { _, _ -> true },
            onStopForFailure = { _, _ -> },
            logInfo = {},
            logWarn = {},
        )
        assertNotNull(outcome)
        assertTrue(outcome!!.executed)

        val events = DisplayInputDiagRing.snapshot()
        assertTrue(
            events.any {
                it.source == "InputControlUtils" &&
                    it.event == "inject_dropped" &&
                    it.displayId == 5 &&
                    it.action == "DOWN" &&
                    it.failureKind == "DISPATCHER_DROPPED" &&
                    it.x == 410 &&
                    it.y == 520
            },
        )
        assertTrue(
            events.any {
                it.source == "InputControlUtils" &&
                    it.event == "inject_security_exception" &&
                    it.displayId == 5 &&
                    it.failureKind == "SECURITY_EXCEPTION"
            },
        )
        // Sensitive coordinates must never appear in ring
        assertFalse(events.any { it.x == 999 || it.y == 888 })
        assertTrue(
            events.any {
                it.source == "DriverClass" &&
                    it.event == "touch_down_failed" &&
                    it.displayId == 5 &&
                    it.contact == 1 &&
                    it.x == 320 &&
                    it.y == 440
            },
        )
        assertTrue(
            events.any {
                it.source == "DriverClass" &&
                    it.event == "touch_down_shell_fallback" &&
                    it.displayId == 5 &&
                    it.backend == "shell_fallback"
            },
        )
        assertTrue(
            events.any {
                it.source == "DriverClass" &&
                    it.event == "touch_up_shell_failed" &&
                    it.displayId == 5 &&
                    it.backend == "shell_fallback" &&
                    it.reason == "SHELL_FALLBACK_EXIT_1"
            },
        )
        assertFalse(events.any { it.reason?.contains("secret_path") == true || it.reason?.contains("102863335") == true })
        assertTrue(
            events.any {
                it.source == "DriverClass" &&
                    it.event == "touch_blocked" &&
                    it.displayId == 5 &&
                    it.failureKind == "STALE_FRAME_GUARD"
            },
        )
        assertTrue(
            events.any {
                it.source == "StaleFrameGuard" &&
                    it.event == "stale_frame_verdict" &&
                    it.displayId == 5 &&
                    it.frameId == 42L &&
                    it.recoveryAction == "CONTROLLED_RECOVER" &&
                    it.recoveryAttempts == 1 &&
                    it.recoveryBudget == 1
            },
        )
        assertTrue(
            events.any {
                it.source == "StaleFrameGuard" &&
                    it.event == "stale_frame_recovery" &&
                    it.displayId == 5 &&
                    it.frameId == 42L &&
                    it.recoveryResult == "inplace_repin_redrift:ok"
            },
        )
    }

    @Test
    fun `LogExportService exports runtime display_input_events jsonl into zip and manifest with sha256 and redaction`() =
        runTest {
            val logDir = File(base, "log").apply { mkdirs() }
            val debugDir = File(base, "debug").apply { mkdirs() }

            DisplayInputDiagRing.recordTouchEvent(
                source = "InputControlUtils",
                event = "inject_dropped",
                displayId = 5,
                action = "DOWN",
                contact = 0,
                x = 120,
                y = 360,
                failureKind = "DISPATCHER_DROPPED",
                reason = "uid=102863335 host=192.168.1.99 secret=myDynamicSecret42",
                backend = "inject",
                consecutive = 2,
            )
            DisplayInputDiagRing.recordFrameGuardEvent(
                source = "StaleFrameGuard",
                event = "stale_frame_recovery",
                displayId = 5,
                status = "CAPTURE_STALE",
                errorCode = "CAPTURE_STALE",
                recoveryAction = "CONTROLLED_RECOVER",
                recoveryResult = "inplace_repin_refresh:ok",
                frameId = 88L,
                recoveryAttempts = 1,
                recoveryBudget = 1,
                reason = "recovered_after_window_recreate",
            )

            val snapshot = AuthoritativeRunSnapshot(
                appSessionId = "app-diag-ring",
                executionId = "exec-ring-1",
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = SessionOutcome.FAILED,
                diagnosticsHealth = DiagnosticsHealth(),
                updatedAtEpochMs = 20_000L,
            )
            val svc = LogExportService(
                context = mockk<Context>(relaxed = true),
                baseDir = { base },
                roots = { listOf(logDir, debugDir) },
                debugMode = { false },
                deviceInfo = { "device=test" },
                secrets = { listOf("myDynamicSecret42") },
                authoritativeSnapshotProvider = { snapshot },
                bootEventsProvider = { emptyList() },
                bootFilesProvider = { emptyList() },
            )

            val zip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.LatestFailure)
            assertNotNull(zip)

            ZipFile(zip!!).use { archive ->
                val entry = archive.getEntry(LogExportService.DISPLAY_INPUT_EVENTS_ENTRY)
                assertNotNull("Expected runtime/display_input_events.jsonl in diagnostic ZIP", entry)
                val bytes = archive.getInputStream(entry).readBytes()
                val body = bytes.decodeToString()
                val lines = body.trimEnd().lines()
                assertEquals(2, lines.size)

                // Zero PII/secret leakage
                assertFalse("UID must be scrubbed", "102863335" in body)
                assertFalse("LAN IP must be scrubbed", "192.168.1.99" in body)
                assertFalse("Dynamic secret must be scrubbed", "myDynamicSecret42" in body)

                val line1 = json.parseToJsonElement(lines[0]).jsonObject
                assertEquals("InputControlUtils", line1["src"]!!.jsonPrimitive.content)
                assertEquals("inject_dropped", line1["event"]!!.jsonPrimitive.content)
                assertEquals(5, line1["displayId"]!!.jsonPrimitive.int)

                val line2 = json.parseToJsonElement(lines[1]).jsonObject
                assertEquals("StaleFrameGuard", line2["src"]!!.jsonPrimitive.content)
                assertEquals("stale_frame_recovery", line2["event"]!!.jsonPrimitive.content)
                assertEquals(88L, line2["frameId"]!!.jsonPrimitive.long)

                val manifestText = archive.getInputStream(archive.getEntry("manifest.json")).readBytes().decodeToString()
                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), manifestText)
                val manifestEntry = manifest.files.firstOrNull { it.path == LogExportService.DISPLAY_INPUT_EVENTS_ENTRY }
                assertNotNull("manifest.json must list runtime/display_input_events.jsonl", manifestEntry)
                assertEquals("runtime_diag", manifestEntry!!.category)
                assertEquals(bytes.size.toLong(), manifestEntry.sizeBytes)
                assertEquals(DiagnosticExportFormatter.sha256Hex(bytes), manifestEntry.sha256)
            }

            // When ring is empty, entry is omitted cleanly without adding missingFiles error
            DisplayInputDiagRing.clear()
            val emptyZip = svc.exportDiagnosticBundle(scope = DiagnosticExportScope.LatestFailure)
            assertNotNull(emptyZip)
            ZipFile(emptyZip!!).use { archive ->
                assertNull(archive.getEntry(LogExportService.DISPLAY_INPUT_EVENTS_ENTRY))
                val manifestText = archive.getInputStream(archive.getEntry("manifest.json")).readBytes().decodeToString()
                val manifest = json.decodeFromString(DiagnosticExportManifest.serializer(), manifestText)
                assertFalse(manifest.missingFiles.any { it.path == LogExportService.DISPLAY_INPUT_EVENTS_ENTRY })
            }
        }
}
