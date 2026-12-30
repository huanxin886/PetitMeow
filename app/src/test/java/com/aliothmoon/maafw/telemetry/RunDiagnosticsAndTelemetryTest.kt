package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.log.LogExportCollector
import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.runner.RunLogComposer
import com.aliothmoon.maafw.runner.RunLogContext
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.SlidingFpsTracker
import com.aliothmoon.maafw.runner.isPetitMetricLine
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import com.aliothmoon.maafw.runner.parseStructuredAgentLine
import com.aliothmoon.maafw.runner.splitUserFacing
import com.aliothmoon.maafw.runner.toLogText
import com.aliothmoon.maafw.settings.AppSettings
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.update.UpdateChannel
import io.mockk.every
import io.mockk.mockk
import io.sentry.Attachment
import io.sentry.Breadcrumb
import io.sentry.Hint
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.buildJsonObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import kotlin.coroutines.CoroutineContext
import kotlin.io.path.createTempDirectory

@OptIn(ExperimentalCoroutinesApi::class)
class RunDiagnosticsAndTelemetryTest {

    private lateinit var tempRoot: File
    private val validDsn = "https://0123456789abcdef@o12345.ingest.us.sentry.io/999"

    private class CapturingRuntime : TelemetryRuntime {
        val inits = java.util.concurrent.CopyOnWriteArrayList<ActiveTelemetry>()
        val secondaryStates = java.util.concurrent.CopyOnWriteArrayList<Boolean>()
        val events = java.util.concurrent.CopyOnWriteArrayList<SentryEvent>()
        val maskedAttachments = java.util.concurrent.CopyOnWriteArrayList<ByteArray?>()
        @Volatile
        var closes = 0

        override fun init(
            telemetry: ActiveTelemetry,
            release: String,
            appVersion: String,
            buildType: String,
            secretsProvider: () -> List<String>,
        ) {
            inits += telemetry
        }

        override fun setSecondaryCaptureEnabled(enabled: Boolean) {
            secondaryStates += enabled
        }

        override fun endSessionAndClose() {
            closes++
        }

        override fun startTransaction(name: String, op: String): ISpan = NoOpSpan.getInstance()
        override fun setTag(key: String, value: String) = Unit
        override fun addBreadcrumb(breadcrumb: Breadcrumb) = Unit

        override fun captureEvent(event: SentryEvent): String {
            maskedAttachments += null
            events += event
            return event.eventId.toString()
        }

        override fun captureEventWithMaskedSnapshot(event: SentryEvent, jpegBytes: ByteArray?): String {
            maskedAttachments += jpegBytes
            events += event
            return event.eventId.toString()
        }

        fun awaitEvents(expectedCount: Int, timeoutMs: Long = 3_000L) {
            val deadline = System.nanoTime() + timeoutMs * 1_000_000L
            while (events.size < expectedCount && System.nanoTime() < deadline) {
                Thread.sleep(10L)
            }
        }

        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }

    @Before
    fun setUp() {
        tempRoot = createTempDirectory("petit-diag-test").toFile()
    }

    @After
    fun tearDown() {
        tempRoot.deleteRecursively()
    }

    private fun sampleProject(dsn: String = validDsn): ProjectState.Ready =
        ProjectState.Ready(
            definition = ProjectDefinition(
                name = "PetitMeow",
                version = "0.3.0",
                telemetry = TelemetryDefinition(
                    dsn = dsn,
                    tracing = false,
                    tracesSampleRate = 0.0,
                    failureAttachmentsSampleRate = 1.0,
                    environment = "production",
                ),
                tasks = listOf(
                    TaskDefinition(
                        name = "PetitAutoWoodcutting",
                        entry = "PetitAutoWoodcutting",
                        label = "Auto Woodcutting",
                        description = null,
                        groups = listOf("mapping"),
                        optionNames = emptyList(),
                        pipelineOverride = buildJsonObject {},
                        controllers = emptyList(),
                        resources = emptyList(),
                        defaultCheck = false,
                    ),
                ),
                groups = emptyList(),
                options = emptyMap(),
                resources = emptyList(),
                controllers = emptyList(),
                templates = emptyList(),
            ),
            diagnostics = emptyList(),
        )

    @Test
    fun `telemetryEnabled and telemetryAttachScreenshots strictly default to false`() {
        val defaults = AppSettings()
        assertEquals("false", defaults.telemetryEnabled)
        assertEquals("false", defaults.telemetryAttachScreenshots)

        val inactive = TelemetryPolicy.resolveActive(
            project = sampleProject(),
            settingsLoaded = true,
            enabled = false,
            channel = UpdateChannel.STABLE,
            buildProjectVersion = "0.3.0",
            attachScreenshots = true,
        )
        assertNull("Secondary toggle must never activate telemetry when master is off", inactive)

        val defaultActive = TelemetryPolicy.resolveActive(
            project = sampleProject(),
            settingsLoaded = true,
            enabled = true,
            channel = UpdateChannel.STABLE,
            buildProjectVersion = "0.3.0",
        )
        assertNotNull(defaultActive)
        assertFalse(defaultActive!!.attachMaskedScreenshot)
        assertFalse(defaultActive.failureAttachmentsEnabled)
        assertFalse(defaultActive.attachScreenshot)
        assertFalse(defaultActive.attachViewHierarchy)
        assertFalse(defaultActive.sendDefaultPii)

        val dualOptIn = TelemetryPolicy.resolveActive(
            project = sampleProject(),
            settingsLoaded = true,
            enabled = true,
            channel = UpdateChannel.STABLE,
            buildProjectVersion = "0.3.0",
            attachScreenshots = true,
        )
        assertNotNull(dualOptIn)
        assertTrue(dualOptIn!!.attachMaskedScreenshot)
        assertTrue(dualOptIn.failureAttachmentsEnabled)
        // SDK auto-screenshot (unmasked), view hierarchy, and default PII remain permanently disabled
        assertFalse(dualOptIn.attachScreenshot)
        assertFalse(dualOptIn.attachViewHierarchy)
        assertFalse(dualOptIn.sendDefaultPii)
    }

    @Test
    fun `sanitizeAttachments strips everything when off and retains at most 1 masked jpeg when on`() {
        val validBytes = ByteArray(1024) { 0x42 }
        val secondValidBytes = ByteArray(512) { 0x24 }
        val oversizedBytes = ByteArray(RunDiagnosticsStore.MAX_SCREENSHOT_BYTES + 1) { 0x11 }

        // Toggle OFF -> strips all attachments including valid masked snapshot, threadDump & tombstone (NET-01)
        val offHint = Hint().apply {
            screenshot = Attachment(validBytes, "auto.png", "image/png")
            viewHierarchy = Attachment(validBytes, "vh.json", "application/json")
            threadDump = Attachment(validBytes, "thread-dump.txt", "text/plain")
            tombstone = Attachment(validBytes, "tombstone.bin", "application/octet-stream")
            addAttachment(Attachment(validBytes, RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME, "image/jpeg"))
        }
        TelemetryScrubber.sanitizeAttachments(offHint, allowMaskedSnapshot = false)
        assertNull(offHint.screenshot)
        assertNull(offHint.viewHierarchy)
        assertNull(offHint.threadDump)
        assertNull(offHint.tombstone)
        assertTrue(offHint.attachments.isEmpty())

        // Toggle ON -> drops auto screenshot, viewHierarchy, threadDump, tombstone, non-jpeg, wrong name, oversized, and extra copies
        val onHint = Hint().apply {
            screenshot = Attachment(validBytes, "auto.png", "image/png")
            viewHierarchy = Attachment(validBytes, "vh.json", "application/json")
            threadDump = Attachment(validBytes, "thread-dump.txt", "text/plain")
            tombstone = Attachment(validBytes, "tombstone.bin", "application/octet-stream")
            addAttachment(Attachment(validBytes, "raw_error.png", "image/png"))
            addAttachment(Attachment(oversizedBytes, RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME, "image/jpeg"))
            addAttachment(Attachment(validBytes, RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME, "image/jpeg"))
            addAttachment(Attachment(secondValidBytes, RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME, "image/jpeg"))
        }
        TelemetryScrubber.sanitizeAttachments(onHint, allowMaskedSnapshot = true)
        assertNull(onHint.screenshot)
        assertNull(onHint.viewHierarchy)
        assertNull(onHint.threadDump)
        assertNull(onHint.tombstone)
        assertEquals(1, onHint.attachments.size)
        val kept = onHint.attachments.single()
        assertEquals(RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME, kept.filename)
        assertEquals("image/jpeg", kept.contentType)
        assertEquals(validBytes.size, kept.bytes!!.size)

        // Toggle ON -> strips ZIP attachments from Sentry channel (optimize-images packs go through channel 3)
        val packHint = Hint().apply {
            addAttachment(Attachment(validBytes, "untrusted.zip", "application/zip"))
            addAttachment(Attachment(validBytes, "runtime_capture_pack_run_42.zip", "application/zip"))
        }
        TelemetryScrubber.sanitizeAttachments(packHint, allowMaskedSnapshot = true)
        assertTrue(packHint.attachments.isEmpty())

        // Toggle OFF -> strips all attachments completely
        TelemetryScrubber.sanitizeAttachments(packHint, allowMaskedSnapshot = false)
        assertTrue(packHint.attachments.isEmpty())
    }

    @Test
    fun `bottom-right UID pixel blackout sets Color BLACK inside exact scaled rect`() {
        val black = 0xFF000000.toInt()
        val white = 0xFFFFFFFF.toInt()

        // 1280x720 baseline: (1010..1280, 675..720)
        assertEquals(listOf(1010, 675, 270, 45), UidMasker.uidRectPx(1280, 720))
        val w720 = 1280
        val h720 = 720
        val src720 = IntArray(w720 * h720) { white }
        val masked720 = RunDiagnosticsStore.maskPixelsBottomRightUid(src720, w720, h720)
        assertEquals(white, masked720[0])
        assertEquals(white, masked720[360 * w720 + 640])
        assertEquals(white, masked720[674 * w720 + 1009])
        assertEquals(white, masked720[675 * w720 + 1009])
        assertEquals(white, masked720[674 * w720 + 1010])
        assertEquals(black, masked720[675 * w720 + 1010])
        assertEquals(black, masked720[719 * w720 + 1279])
        for (y in 675 until 720) {
            for (x in 1010 until 1280) {
                assertEquals("Pixel ($x,$y) must be blacked out", black, masked720[y * w720 + x])
            }
        }

        // Scaled high-res 640x360 check (half of 1280x720 -> x=505, y=337)
        val rectScaled = UidMasker.uidRectPx(640, 360)
        val srcScaled = IntArray(640 * 360) { white }
        val maskedScaled = RunDiagnosticsStore.maskPixelsBottomRightUid(srcScaled, 640, 360)
        assertEquals(black, maskedScaled[rectScaled[1] * 640 + rectScaled[0]])
        assertEquals(black, maskedScaled[359 * 640 + 639])
        assertEquals(white, maskedScaled[(rectScaled[1] - 1) * 640 + (rectScaled[0] - 1)])
    }

    @Test
    fun `selectCompressedPayload walks quality 82-68-52 and downscales under 250 KiB`() {
        val attempts = mutableListOf<Triple<Int, Int, Int>>()
        val maxBytes = RunDiagnosticsStore.MAX_SCREENSHOT_BYTES
        val result = RunDiagnosticsStore.selectCompressedPayload(1280, 720, maxBytes) { w, h, q ->
            attempts += Triple(w, h, q)
            // Simulate size proportional to pixels * quality; fits only after first 0.75x downscale at q=52
            val simulated = ((w.toLong() * h * q) / 150L).toInt()
            ByteArray(simulated)
        }
        assertNotNull(result)
        assertTrue("Encoded bytes must be <= 250 KiB", result!!.size <= maxBytes)
        assertEquals(Triple(1280, 720, 82), attempts[0])
        assertEquals(Triple(1280, 720, 68), attempts[1])
        assertEquals(Triple(1280, 720, 52), attempts[2])
        assertEquals(960, attempts[3].first)
        assertEquals(540, attempts[3].second)
        assertEquals(82, attempts[3].third)

        // If encoder always exceeds maxBytes, returns null rather than violating hard budget
        val impossible = RunDiagnosticsStore.selectCompressedPayload(640, 360, maxBytes) { _, _, _ ->
            ByteArray(maxBytes + 10)
        }
        assertNull(impossible)
    }

    @Test
    fun `petit metric lines parse accurately and never spam user log rows or flood window`() {
        val line = """@@PETIT:METRIC@@ {"phase":"reel","fps":29.5,"gate_ms":14.2,"bite_cc":0.89,"sigma_xy":3.4,"targets_done":7,"targets_total":12,"reprobes":2,"revision":5,"island_id":"home_01","error_code":"NONE","counters":{"fish_caught":7,"casts":9},"match_scores":{"bobber":0.93},"extra_hits":4}"""
        assertTrue(isPetitMetricLine(line))
        val parsed = parsePetitMetricLine(line)
        assertNotNull(parsed)
        assertEquals("reel", parsed!!.phase)
        assertEquals(29.5, parsed.fps!!, 1e-6)
        assertEquals(14.2, parsed.gateMs!!, 1e-6)
        assertEquals(0.89, parsed.biteCc!!, 1e-6)
        assertEquals(3.4, parsed.sigmaXy!!, 1e-6)
        assertEquals(7, parsed.targetsDone)
        assertEquals(12, parsed.targetsTotal)
        assertEquals(2, parsed.reprobes)
        assertEquals(5L, parsed.revision)
        assertEquals("home_01", parsed.islandId)
        assertEquals("NONE", parsed.errorCode)
        assertEquals(7.0, parsed.counters["fish_caught"]!!, 1e-6)
        assertEquals(4.0, parsed.counters["extra_hits"]!!, 1e-6)
        assertEquals(0.93, parsed.matchScores["bobber"]!!, 1e-6)
        assertEquals(0.89, parsed.matchScores["bite_cc"]!!, 1e-6)

        // Malformed JSON metric line is still detected (suppressed from logs) and parses to null
        val badLine = "@@PETIT:METRIC@@ {not valid json"
        assertTrue(isPetitMetricLine(badLine))
        assertNull(parsePetitMetricLine(badLine))

        // Mixed stdout batch splits metrics alongside @@PETIT:INFO|OK|WARN|ERR@@
        val batch = RunnerEvent.AgentOutput(
            listOf(
                "@@PETIT:INFO@@ starting cast",
                line,
                "@@PETIT:OK@@ caught bass",
                badLine,
                "@@PETIT:WARN@@ low bait",
                "@@PETIT:ERR@@ hook missed",
            ).joinToString("\n"),
            fromStderr = false,
        )
        val parts = batch.splitUserFacing()
        assertEquals(6, parts.size)
        assertEquals("", parts[1].toLogText())
        assertEquals("caught bass", parseStructuredAgentLine(parts[2].line)?.text)

        val collected = mutableListOf<ParsedMetricPayload>()
        val composer = RunLogComposer(onMetric = { collected += it })
        // Send 30 metric lines at identical timestamp -> zero log entries, zero flood warning
        repeat(30) { i ->
            assertNull(composer.compose(RunnerEvent.AgentOutput(line, fromStderr = false), i.toLong(), 1_000L, RunLogContext()))
        }
        assertEquals(30, collected.size)
        val infoEntry = composer.compose(parts[0], 100L, 1_000L, RunLogContext())
        assertEquals(RunLogKind.Info, infoEntry?.kind)
        val rawAfterMetrics = composer.compose(RunnerEvent.AgentOutput("normal log", fromStderr = false), 101L, 1_000L, RunLogContext())
        assertEquals(RunLogKind.Agent, rawAfterMetrics?.kind)
    }

    @Test
    fun `sliding fps tracker computes exact avg p50 p95 and rejects invalid samples`() {
        val tracker = SlidingFpsTracker(windowSize = 5)
        // Invalid samples ignored
        tracker.record(Double.NaN)
        tracker.record(Double.POSITIVE_INFINITY)
        tracker.record(-5.0)
        tracker.record(500.0)
        assertEquals(0, tracker.snapshot().sampleCount)

        // Feed 10, 20, 30, 40, 50
        listOf(30.0, 10.0, 50.0, 20.0, 40.0).forEach(tracker::record)
        val s1 = tracker.snapshot()
        assertEquals(5, s1.sampleCount)
        assertEquals(40.0, s1.current, 1e-6)
        assertEquals(30.0, s1.avg, 1e-6)
        assertEquals(30.0, s1.p50, 1e-6)
        // pos = 0.95 * (5 - 1) = 3.8 -> 40 + 0.8 * (50 - 40) = 48.0
        assertEquals(48.0, s1.p95, 1e-6)

        // Evict oldest (30.0), window becomes [10, 20, 40, 50, 60]
        tracker.record(60.0)
        val s2 = tracker.snapshot()
        assertEquals(5, s2.sampleCount)
        assertEquals(60.0, s2.current, 1e-6)
        assertEquals(36.0, s2.avg, 1e-6)
        assertEquals(40.0, s2.p50, 1e-6)
        assertEquals(58.0, s2.p95, 1e-6)
    }

    @Test
    fun `legacy diagnostic report json with removed keys deserializes safely`() {
        val runsDir = File(tempRoot, "debug/legacy_runs")
        val reportFile = File(runsDir, "run_legacy/report.json").apply {
            parentFile!!.mkdirs()
            writeText(
                """{"run_id":"run_legacy","started_at_ms":1700000000000,"duration_ms":1200,"outcome":"ok","fps_avg":29.5,"legacy_removed_num":44.6,"legacy_removed_str":"throttle"}""",
                Charsets.UTF_8,
            )
        }
        assertTrue(reportFile.isFile)
        val loaded = RunDiagnosticsStore(runsDir).loadReport("run_legacy")
        assertNotNull(loaded)
        assertEquals("run_legacy", loaded!!.runId)
        assertEquals(29.5, loaded.fpsAvg, 1e-6)
    }

    @Test
    fun `run diagnostics store saves scrubs loads prunes to 30 and scans snapshots`() {
        val runsDir = File(tempRoot, "debug/runs")
        val logDir = File(tempRoot, "log")
        val piRoot = File(tempRoot, "pi")
        val store = RunDiagnosticsStore(runsDir, maxRetainedRuns = 30)

        assertFalse(RunDiagnosticsStore.isSafeRunId("../escape"))
        assertFalse(RunDiagnosticsStore.isSafeRunId("a/b"))
        assertFalse(RunDiagnosticsStore.isSafeRunId("a\\b"))
        assertFalse(RunDiagnosticsStore.isSafeRunId("run:1"))
        assertFalse(RunDiagnosticsStore.isSafeRunId(""))
        assertFalse(RunDiagnosticsStore.isSafeRunId("a".repeat(97)))
        assertTrue(RunDiagnosticsStore.isSafeRunId("run_2026_01"))

        // Save 35 reports -> automatically prunes oldest 5, retaining 30 newest
        for (i in 1..35) {
            store.saveReport(
                RunDiagnosticReport(
                    runId = "run_%02d".format(i),
                    startedAtMs = 1_000_000L + i * 1_000L,
                    durationMs = 5_200L,
                    outcome = if (i == 35) RunDiagnosticReport.OUTCOME_FAILED else RunDiagnosticReport.OUTCOME_OK,
                    backend = "shizuku",
                    displayMode = "virtual",
                    resolution = "1280x720",
                    fpsAvg = 29.4,
                    fpsP50 = 30.0,
                    fpsP95 = 30.0,
                    tasks = listOf(
                        RunTaskDiagnostic(
                            taskId = "PetitAutoWoodcutting",
                            group = "mapping",
                            status = if (i == 35) RunTaskDiagnostic.STATUS_FAILED else RunTaskDiagnostic.STATUS_OK,
                            durationMs = 5_000L,
                            stepCount = 14,
                            counters = mapOf("trees_cut" to 6.0),
                            matchScores = mapOf("trunk" to 0.91),
                            errorCode = if (i == 35) "LOW_STAMINA" else null,
                            errorMessage = if (i == 35) "UID: 99887766 token=super_secret_tok at /sdcard/pic.png" else null,
                        ),
                    ),
                    recentLogs = listOf("redeem=XBGD2026 email=alice@example.com MyDynPass123"),
                    stderrTail = listOf("unlock_pin=2580 Authorization: Bearer abcdef1234567890"),
                ),
                dynamicSecrets = listOf("MyDynPass123"),
            )
        }

        val all = store.listReports(limit = 50)
        assertEquals(30, all.size)
        assertEquals("run_35", all.first().runId)
        assertEquals("run_06", all.last().runId)
        assertNull(store.loadReport("run_01"))

        // Verify persisted report was scrubbed
        val latest = store.loadReport("run_35")!!
        val errMsg = latest.tasks.single().errorMessage!!
        assertFalse(errMsg.contains("99887766"))
        assertFalse(errMsg.contains("super_secret_tok"))
        assertFalse(errMsg.contains("/sdcard/pic.png"))
        val logLine = latest.recentLogs.single()
        assertFalse(logLine.contains("XBGD2026"))
        assertFalse(logLine.contains("alice@example.com"))
        assertFalse(logLine.contains("MyDynPass123"))
        val errTail = latest.stderrTail.single()
        assertFalse(errTail.contains("2580"))
        assertFalse(errTail.contains("abcdef1234567890"))

        val summary = RunDiagnosticsStore.formatRedactedTextSummary(latest)
        assertTrue(summary.contains("run_35"))
        assertTrue(summary.contains("LOW_STAMINA"))
        assertFalse(summary.contains("99887766"))

        // Verify snapshot scanning across debug/runs, log/on_error, and debug/inspect
        val now = System.currentTimeMillis()
        val runShot = File(runsDir, "run_35/err_1.jpg").apply { writeBytes(byteArrayOf(1, 2, 3)); setLastModified(now - 1_000L) }
        val onErrShot = File(logDir, "on_error/node_fail.png").apply { parentFile?.mkdirs(); writeBytes(byteArrayOf(4, 5)); setLastModified(now - 2_000L) }
        val inspectShot = File(piRoot, "debug/inspect/frame_0.png").apply { parentFile?.mkdirs(); writeBytes(byteArrayOf(6, 7)); setLastModified(now - 3_000L) }
        val scanned = store.scanAvailableSnapshots(logDir, piRoot)
        assertEquals(listOf(runShot.name, onErrShot.name, inspectShot.name), scanned.map { it.name })
        assertEquals(listOf(true, false, false), scanned.map { it.alreadyMasked })

        // Verify LogExportCollector picks up debug/runs/<run_id>/report.json & masked jpg
        val collected = LogExportCollector.collect(listOf(logDir, File(tempRoot, "debug")), now)
            .map { it.relativeTo(tempRoot).invariantSeparatorsPath }
        assertTrue("debug/runs/run_35/report.json" in collected)
        assertTrue("debug/runs/run_35/err_1.jpg" in collected)

        // Verify contextual hint classifier
        assertEquals(ErrorHintKind.LOW_STAMINA, RunDiagnosticsStore.classifyErrorHint("LOW_STAMINA", null))
        assertEquals(ErrorHintKind.DISPLAY_TARGET_DRIFTED, RunDiagnosticsStore.classifyErrorHint("DISPLAY_TARGET_MISMATCH", "TARGET_ON_MAIN_DISPLAY"))
        assertEquals(ErrorHintKind.VIRTUAL_DISPLAY_DISCONNECTED, RunDiagnosticsStore.classifyErrorHint(null, "virtual_display lost"))
        assertEquals(ErrorHintKind.WHITE_SPLASH_TIMEOUT, RunDiagnosticsStore.classifyErrorHint("WHITE_SCREEN", "boot_timeout"))
        assertEquals(ErrorHintKind.ACCESSIBILITY_PINCH, RunDiagnosticsStore.classifyErrorHint(null, "a11y pinch unsupported"))
        assertEquals(ErrorHintKind.CONFIG_VALIDATION_FAILED, RunDiagnosticsStore.classifyErrorHint("CONFIG_ORT_SPINNING_VIOLATION", null))
        assertEquals(ErrorHintKind.CONFIG_VALIDATION_FAILED, RunDiagnosticsStore.classifyErrorHint("CONFIG_ACK_TIMEOUT", "config ack timed out"))
        assertEquals(ErrorHintKind.CONFIG_VALIDATION_FAILED, RunDiagnosticsStore.classifyErrorHint("CONFIG_ACK_HASH_MISMATCH", null))
        assertEquals(ErrorHintKind.CONFIG_VALIDATION_FAILED, RunDiagnosticsStore.classifyErrorHint("CONFIG_SEMANTIC_HASH_MISMATCH", null))
        assertEquals(ErrorHintKind.APP_START_PACKAGE_NOT_FOUND, RunDiagnosticsStore.classifyErrorHint("APP_START_PACKAGE_NOT_FOUND", null))
        assertEquals(ErrorHintKind.APP_START_PACKAGE_NOT_FOUND, RunDiagnosticsStore.classifyErrorHint(null, "launch_intent_not_found"))
        assertEquals(ErrorHintKind.APP_START_ACTIVITY_FAILED, RunDiagnosticsStore.classifyErrorHint("APP_START_ACTIVITY_FAILED", "start_activity_returned_false"))
        assertEquals(ErrorHintKind.APP_START_ACTIVITY_FAILED, RunDiagnosticsStore.classifyErrorHint("APP_START_PIN_FAILED", null))
    }

    @Test
    fun `telemetry controller writes local offline report when disabled and enriches sentry events when opted in`() =
        runTest(UnconfinedTestDispatcher()) {
            val eventsFlow = MutableSharedFlow<RunnerEventEnvelope>()
            val projectFlow = MutableStateFlow<ProjectState>(sampleProject())
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
            }
            val attachFlow = MutableStateFlow(false)
            val runtime = CapturingRuntime()
            val metrics = LiveRunMetricsAccumulator(clock = { 10_000L })
            val store = RunDiagnosticsStore(File(tempRoot, "debug/runs"))
            val fakeMaskedJpeg = ByteArray(2048) { 0x7F }

            val controller = TelemetryController(
                projectState = projectFlow,
                settings = settings,
                runnerEvents = eventsFlow,
                scope = backgroundScope,
                secrets = { listOf("TopSecretDyn99") },
                runtime = runtime,
                logSources = { emptyList() },
                crashDir = { File(tempRoot, "log/crash") },
                collectRunTags = { emptyMap() },
                buildProjectVersion = "0.3.0",
                clientAppVersion = "0.3.0",
                clientBuildType = "debug",
                attachScreenshotsFlow = attachFlow,
                metricsAccumulator = metrics,
                diagnosticsStoreProvider = { store },
                maskedScreenshotProvider = { fakeMaskedJpeg },
                clock = { 10_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()
            advanceUntilIdle()

            // 1) Telemetry OFF -> zero Sentry init, yet local report.json is persisted
            eventsFlow.emit(RunnerEventEnvelope("run-offline", "Woodcut", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-offline",
                    "Woodcut",
                    RunnerEvent.AgentOutput("""@@PETIT:METRIC@@ {"phase":"chop","fps":28.0,"counters":{"trees":3}}""", false),
                ),
            )
            eventsFlow.emit(RunnerEventEnvelope("run-offline", "Woodcut", RunnerEvent.TaskFinished(0, success = true)))
            eventsFlow.emit(RunnerEventEnvelope("run-offline", "Woodcut", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
            advanceUntilIdle()
            assertTrue(runtime.inits.isEmpty())
            val offlineReport = store.loadReport("run-offline")
            assertNotNull(offlineReport)
            assertEquals("ok", offlineReport!!.outcome)
            assertEquals(28.0, offlineReport.fpsAvg, 1e-6)

            // 2) Telemetry ON + attachScreenshots OFF -> rich run_metrics context, ZERO screenshot attachment
            settings.setTelemetryEnabled(true)
            advanceUntilIdle()
            assertEquals(1, runtime.inits.size)

            eventsFlow.emit(RunnerEventEnvelope("run-fail-1", "Woodcut", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-fail-1",
                    "Woodcut",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"phase":"search","fps":25.0,"error_code":"LOW_STAMINA","island_id":"isle_7","match_scores":{"tree":0.82}}""",
                        false,
                    ),
                ),
            )
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-fail-1",
                    "Woodcut",
                    RunnerEvent.Callback(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"task_id":1,"node_id":10,"name":"FindTree"}"""),
                ),
            )
            eventsFlow.emit(
                RunnerEventEnvelope(
                    "run-fail-1",
                    "Woodcut",
                    RunnerEvent.Callback(MaaMsg.NODE_PIPELINE_NODE_FAILED, """{"task_id":1,"node_id":10,"name":"FindTree"}"""),
                ),
            )
            eventsFlow.emit(RunnerEventEnvelope("run-fail-1", "Woodcut", RunnerEvent.TaskFinished(0, success = false)))
            advanceUntilIdle()
            runtime.awaitEvents(1)

            assertEquals(1, runtime.events.size)
            assertNull("Must NOT attach screenshot when secondary toggle is off", runtime.maskedAttachments[0])
            val ev1 = runtime.events[0]
            assertEquals(ATTACHMENT_STATUS_DISABLED, ev1.getExtra("attachment.status"))
            @Suppress("UNCHECKED_CAST")
            val runMetrics = ev1.contexts["run_metrics"] as Map<String, Any>
            assertEquals("mapping", runMetrics["task_group"])
            assertEquals("LOW_STAMINA", runMetrics["error_code"])
            assertEquals(1, runMetrics["step_count"])

            // 3) Telemetry ON + attachScreenshots ON -> updates secondary capture state WITHOUT restarting main Sentry SDK (M-01)
            attachFlow.value = true
            advanceUntilIdle()
            assertEquals("M-01: toggling secondary switch must NOT restart Sentry SDK", 1, runtime.inits.size)
            assertEquals("M-01: toggling secondary switch must NOT close Sentry SDK", 0, runtime.closes)
            assertEquals(listOf(true), runtime.secondaryStates)
            assertTrue(controller.currentActive()!!.attachMaskedScreenshot)

            eventsFlow.emit(RunnerEventEnvelope("run-fail-2", "Woodcut", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            eventsFlow.emit(RunnerEventEnvelope("run-fail-2", "Woodcut", RunnerEvent.TaskFinished(0, success = false)))
            advanceUntilIdle()
            runtime.awaitEvents(2)

            assertEquals(2, runtime.events.size)
            assertNotNull(runtime.maskedAttachments[1])
            assertEquals(fakeMaskedJpeg.size, runtime.maskedAttachments[1]!!.size)
            assertEquals(ATTACHMENT_STATUS_MASKED_SNAPSHOT, runtime.events[1].getExtra("attachment.status"))
        }

    @Test
    fun `scrubber redacts secrets while keeping allowlisted metric keys`() {
        val failure = TaskFailure(
            runId = "run-scrub",
            task = "PetitAutoWoodcutting",
            taskId = 7L,
            startedAtMs = 1_000L,
            durationMs = 2_000L,
            failedNodes = 1,
            root = FailureSignal("Node_UID_123456", "recognition", 7L, 1L, 500L),
            terminal = null,
            options = mapOf("redeem_code" to "XBGD9999", "safe_opt" to "ok"),
            tags = mapOf("run.id" to "run-scrub"),
            span = NoOpSpan.getInstance(),
            stepCount = 4,
            taskGroup = "mapping",
            metrics = RunTelemetryMetrics(
                fpsAvg = 29.0,
                fpsP50 = 30.0,
                fpsP95 = 30.0,
                fpsSamples = 10,
                backend = "shizuku",
                displayMode = "virtual",
                resolution = "1280x720",
                taskGroup = "mapping",
                stepCount = 4,
                errorCode = "NODE_RECO_TIMEOUT",
                phase = "token=secret_phase_val \u5151\u6362\u7801:MWDX777",
            ),
        )
        val scrubbed = TelemetryScrubber.scrubEvent(failure.toSentryEvent("PetitMeow"), listOf("DynSecretXYZ"))
        @Suppress("UNCHECKED_CAST")
        val metricsCtx = scrubbed.contexts["run_metrics"] as Map<String, Any>
        assertEquals("NODE_RECO_TIMEOUT", metricsCtx["error_code"])
        assertEquals("mapping", metricsCtx["task_group"])
        assertEquals(4, metricsCtx["step_count"])
        val phase = metricsCtx["phase"] as String
        assertFalse(phase.contains("secret_phase_val"))
        assertFalse(phase.contains("MWDX777"))
        assertEquals(TelemetryScrubber.REDACTED_CODE, scrubbed.getExtra("option.redeem_code"))
    }

    @Test
    fun `telemetry controller dispatches apply and begin work on injected ioDispatcher`() =
        runTest(UnconfinedTestDispatcher()) {
            val pending = ArrayDeque<Runnable>()
            val dispatchCount = AtomicInteger(0)
            val countingIo = object : CoroutineDispatcher() {
                override fun dispatch(context: CoroutineContext, block: Runnable) {
                    dispatchCount.incrementAndGet()
                    pending.addLast(block)
                }
            }
            fun drainIo() {
                while (pending.isNotEmpty()) {
                    pending.removeFirst().run()
                }
            }
            val secretCalls = AtomicInteger(0)
            val tagCalls = AtomicInteger(0)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = MutableSharedFlow(),
                scope = backgroundScope,
                secrets = {
                    secretCalls.incrementAndGet()
                    listOf("DynSecret")
                },
                runtime = CapturingRuntime(),
                logSources = { emptyList() },
                crashDir = { File(tempRoot, "log/crash") },
                collectRunTags = {
                    tagCalls.incrementAndGet()
                    mapOf("backend" to "shizuku")
                },
                ioDispatcher = countingIo,
            )
            controller.setup()
            assertEquals(0, dispatchCount.get())

            // apply() schedules secret loading via injected ioDispatcher
            settings.setTelemetryEnabled(true)
            assertEquals(1, dispatchCount.get())
            assertEquals(0, secretCalls.get())
            drainIo()
            assertEquals(1, secretCalls.get())

            // begin() schedules secret + run-tag loading via injected ioDispatcher
            controller.begin("run-io-check", mockk<RunPlan>(relaxed = true))
            assertEquals(2, dispatchCount.get())
            assertEquals(0, tagCalls.get())
            drainIo()
            assertEquals(2, secretCalls.get())
            assertEquals(1, tagCalls.get())
        }

    @Test
    fun `h06 telemetry controller begin and forget for rejected runB preserve active runA state and report`() =
        runTest(UnconfinedTestDispatcher()) {
            val events = MutableSharedFlow<RunnerEventEnvelope>()
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
            }
            val metrics = LiveRunMetricsAccumulator(clock = { 10_000L })
            val store = RunDiagnosticsStore(File(tempRoot, "h06-controller"))
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = CapturingRuntime(),
                logSources = { emptyList() },
                crashDir = { tempRoot },
                collectRunTags = { emptyMap() },
                metricsAccumulator = metrics,
                diagnosticsStoreProvider = { store },
                clock = { 10_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()

            controller.begin("run-A", mockk<RunPlan>(relaxed = true))
            events.emit(RunnerEventEnvelope("run-A", "Woodcut", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1, "inst-a", 1)))
            events.emit(
                RunnerEventEnvelope(
                    "run-A",
                    "Woodcut",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"task":"PetitAutoWoodcutting","event":"route_phase_snapshot","metric_run":"run-A","metric_instance":"inst-a","metric_attempt":"1","metric_seq":"1","counters":{"navigation_ms":350,"navigation_count":1,"navigation_max_ms":350}}""",
                        false,
                    ),
                ),
            )
            assertEquals("run-A", metrics.snapshot().runId)
            assertEquals(350.0, metrics.snapshot().routeTimingCounters["navigation_ms"]!!, 1e-6)

            // 竞态/直接调用路径：runA 仍在跑时 begin(runB) 后立刻 forget(runB)
            controller.begin("run-B", mockk<RunPlan>(relaxed = true))
            controller.forget("run-B")
            assertEquals("run-A", metrics.snapshot().runId)
            assertEquals(350.0, metrics.snapshot().routeTimingCounters["navigation_ms"]!!, 1e-6)

            // runA 后续指标与结束事件仍正常落入 runA 的 report.json
            events.emit(
                RunnerEventEnvelope(
                    "run-A",
                    "Woodcut",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"task":"PetitAutoWoodcutting","event":"route_phase_snapshot","metric_run":"run-A","metric_instance":"inst-a","metric_attempt":"1","metric_seq":"2","counters":{"navigation_ms":910,"navigation_count":2,"navigation_max_ms":560}}""",
                        false,
                    ),
                ),
            )
            events.emit(RunnerEventEnvelope("run-A", "Woodcut", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "inst-a", taskAttempt = 1)))
            events.emit(RunnerEventEnvelope("run-A", "Woodcut", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
            advanceUntilIdle()

            val report = store.loadReport("run-A")
            assertNotNull(report)
            assertEquals(RunDiagnosticReport.OUTCOME_OK, report!!.outcome)
            assertEquals("inst-a", report.tasks.single().taskInstanceId)
            assertEquals(1, report.tasks.single().taskAttempt)
            assertEquals(910.0, report.tasks.single().routeTimingCounters["navigation_ms"]!!, 1e-6)
        }

    @Test
    fun `local reports isolate metrics by run instance attempt and monotonic sequence`() =
        runTest(UnconfinedTestDispatcher()) {
            val events = MutableSharedFlow<RunnerEventEnvelope>()
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
            }
            val metrics = LiveRunMetricsAccumulator(clock = { 10_000L })
            val store = RunDiagnosticsStore(File(tempRoot, "attempts"))
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = CapturingRuntime(),
                logSources = { emptyList() },
                crashDir = { tempRoot },
                collectRunTags = { emptyMap() },
                metricsAccumulator = metrics,
                diagnosticsStoreProvider = { store },
                clock = { 10_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()

            val run = "run-attempts"
            val task = "PetitCoastalFishing"
            val instance = "inst-coastal-1"
            controller.begin(run, mockk<RunPlan>(relaxed = true))
            suspend fun send(event: RunnerEvent) = events.emit(RunnerEventEnvelope(run, task, event))
            fun metricLine(body: String, seq: Int, sourceAttempt: Int, name: String = task) =
                """@@PETIT:METRIC@@ {"task":"$name","metric_run":"$run","metric_instance":"$instance","metric_attempt":"$sourceAttempt","metric_seq":"$seq",$body}"""

            for (attempt in 1..2) {
                val expectedMs = 1000 + attempt * 50
                send(RunnerEvent.Progress(task, 1, 2, instance, attempt))
                if (attempt == 2) {
                    // 迟到的旧尝试完成回调不得提前结束 attempt 2
                    send(RunnerEvent.TaskFinished(1, false, taskInstanceId = instance, taskAttempt = 1, late = true))
                }
                send(
                    RunnerEvent.AgentOutput(
                        listOf(
                            metricLine(""""event":"route_phase_snapshot","counters":{"navigation_ms":12}""", 1, attempt),
                            metricLine(""""event":"route_stall_end","stall_id":"1","stall_duration_ms":"400","stall_result":"recovered","counters":{"navigation_ms":$expectedMs,"stall_ms":400}""", 2, attempt),
                        ).joinToString("\n"),
                        false,
                    ),
                )
                // 以下三条脏/迟到/乱序批次均必须被隔离丢弃
                val poison = """"event":"route_phase_snapshot","counters":{"navigation_ms":99999}"""
                send(RunnerEvent.AgentOutput(metricLine(poison, 3, attempt - 1), false))
                send(RunnerEvent.AgentOutput(metricLine(poison, 4, attempt, name = "PetitAutoNavigate"), false))
                send(RunnerEvent.AgentOutput(metricLine(poison, 2, attempt), false))

                assertEquals(task, metrics.snapshot().activeTaskName)
                assertEquals(expectedMs.toDouble(), metrics.snapshot().routeTimingCounters["navigation_ms"]!!, 1e-6)
                send(RunnerEvent.TaskFinished(1, attempt == 2, false, instance, attempt))
            }
            send(RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())))
            advanceUntilIdle()

            val report = store.loadReport(run)!!
            assertEquals(listOf(1, 2), report.tasks.map { it.taskAttempt })
            assertTrue(report.tasks.all { it.taskInstanceId == instance && it.taskId == task })
            assertEquals(1050.0, report.tasks[0].routeTimingCounters["navigation_ms"]!!, 1e-6)
            assertEquals(1100.0, report.tasks[1].routeTimingCounters["navigation_ms"]!!, 1e-6)
        }

    @Test
    fun `NET-04 fault snapshot lookup forbids cross-run fallback, zero timestamp, and pre-consent snapshots`() =
        runTest(UnconfinedTestDispatcher()) {
            val runsDir = File(tempRoot, "net04/runs")
            val logDir = File(tempRoot, "net04/log")
            val store = RunDiagnosticsStore(runsDir)

            // 轮次 A 与全局 on_error/ 均有最新快照，但轮次 B 没有
            File(runsDir, "run-A/err_a.jpg").apply {
                parentFile?.mkdirs()
                writeBytes(byteArrayOf(1, 2, 3))
                setLastModified(50_000L)
            }
            File(logDir, "on_error/global_err.png").apply {
                parentFile?.mkdirs()
                writeBytes(byteArrayOf(4, 5, 6))
                setLastModified(90_000L)
            }

            // 1) 轮次 B 无图 -> 必须返回 null，严禁回退到轮次 A 或全局 on_error/
            assertNull(
                store.selectMatchedFaultSnapshot(
                    logDir = logDir,
                    runId = "run-B",
                    minTimestampMs = 40_000L,
                    consentGrantedAtMs = 40_000L,
                ),
            )
            // 2) 空 runId 或 minTimestampMs == 0L -> 必须返回 null
            assertNull(
                store.selectMatchedFaultSnapshot(
                    logDir = logDir,
                    runId = "",
                    minTimestampMs = 40_000L,
                    consentGrantedAtMs = 40_000L,
                ),
            )
            assertNull(
                store.selectMatchedFaultSnapshot(
                    logDir = logDir,
                    runId = "run-A",
                    minTimestampMs = 0L,
                    consentGrantedAtMs = 1_000L,
                ),
            )
            // 3) 同轮次但生成时间早于二级同意时间 -> 必须返回 null（绝不追认同意前旧图）
            assertNull(
                store.selectMatchedFaultSnapshot(
                    logDir = logDir,
                    runId = "run-A",
                    minTimestampMs = 45_000L,
                    consentGrantedAtMs = 60_000L,
                ),
            )
            // 4) 同轮次且不早于运行起点与同意时间 -> 精准命中
            val matched = store.selectMatchedFaultSnapshot(
                logDir = logDir,
                runId = "run-A",
                minTimestampMs = 45_000L,
                consentGrantedAtMs = 50_000L,
            )
            assertNotNull(matched)
            assertEquals("run-A", matched!!.runId)
            assertEquals("err_a.jpg", matched.name)

            // 5) TelemetryController.sendAgentExit 查不到匹配 localRun 时绝不传 0L，直接降级纯文本
            val eventsFlow = MutableSharedFlow<RunnerEventEnvelope>()
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
                telemetryAttachScreenshots.value = true
            }
            val runtime = CapturingRuntime()
            val providerCalls = AtomicInteger(0)
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = eventsFlow,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = runtime,
                logSources = { emptyList() },
                crashDir = { File(tempRoot, "net04/crash") },
                collectRunTags = { emptyMap() },
                attachScreenshotsFlow = settings.telemetryAttachScreenshots,
                maskedScreenshotProvider = {
                    providerCalls.incrementAndGet()
                    ByteArray(128) { 0x55 }
                },
                clock = { 100_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()
            advanceUntilIdle()

            // 先完成一轮使 "run-finished" 进入 finishedLocalReports 且 localRun == null，
            // 再到达延迟的 AgentExited（此时查不到活跃 localRun，绝不传 0L 捞取旧图，直接降级纯文本）
            eventsFlow.emit(RunnerEventEnvelope("run-finished", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            eventsFlow.emit(RunnerEventEnvelope("run-finished", "Wood", RunnerEvent.TaskFinished(0, success = true)))
            eventsFlow.emit(RunnerEventEnvelope("run-finished", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
            advanceUntilIdle()

            eventsFlow.emit(
                RunnerEventEnvelope(
                    executionId = "run-finished",
                    taskLabel = "Wood",
                    event = RunnerEvent.AgentExited(
                        index = 0,
                        exec = "petit-agent",
                        exitCode = 1,
                        name = "petit-agent",
                    ),
                ),
            )
            advanceUntilIdle()
            runtime.awaitEvents(1)
            assertEquals(1, runtime.events.size)
            assertEquals("AgentExited without matching active localRun must downgrade to text-only without calling provider with 0L", 0, providerCalls.get())
            assertNull(runtime.maskedAttachments[0])
            assertEquals(ATTACHMENT_STATUS_DISABLED, runtime.events[0].getExtra("attachment.status"))
        }

    @Test
    fun `pruneOldRuns enforces maxTotalBytes even under maxRetainedRuns and always retains newest run`() {
        val runsDir = File(tempRoot, "debug/byte_budget_runs")
        val store = RunDiagnosticsStore(
            runsDir = runsDir,
            maxRetainedRuns = 30,
            maxTotalBytes = 10_000L,
        )

        // 先写入 5 份轻量 report.json（总计 < 10 KiB 不会提前触发 saveReport 内部裁剪），再附带 4 KiB 截图 -> 总计 > 20 KiB，测试单次按字节裁剪
        for (i in 1..5) {
            val runId = "run_byte_%02d".format(i)
            store.saveReport(
                RunDiagnosticReport(
                    runId = runId,
                    startedAtMs = 2_000_000L + i * 1_000L,
                    outcome = RunDiagnosticReport.OUTCOME_OK,
                ),
            )
        }
        for (i in 1..5) {
            val runId = "run_byte_%02d".format(i)
            File(runsDir, "$runId/shot.jpg").writeBytes(ByteArray(4_096) { i.toByte() })
        }

        val deleted = store.pruneOldRuns()
        assertEquals(3, deleted)
        val keptIds = store.listReports(limit = 30).map { it.runId }
        assertEquals(listOf("run_byte_05", "run_byte_04"), keptIds)

        // 即使最新单个目录体积本身超过 maxTotalBytes，仍必须保底保留最新 1 个运行目录
        File(runsDir, "run_byte_05/huge.jpg").writeBytes(ByteArray(20_000) { 0x11 })
        val deletedWithOversizedLatest = store.pruneOldRuns(maxRuns = 30, maxBytes = 10_000L)
        assertEquals(1, deletedWithOversizedLatest)
        assertEquals(listOf("run_byte_05"), store.listReports(limit = 30).map { it.runId })
    }

    @Test
    fun `listReports resolves same-second burst writes accurately and skips stale dirs outside tie window`() {
        val runsDir = File(tempRoot, "debug/burst_runs")
        val store = RunDiagnosticsStore(runsDir, maxRetainedRuns = 30)

        val baseMtime = System.currentTimeMillis() - 10_000L
        // 1) 同秒突发写盘：dirName 字典序更小的 run_a 实际 startedAtMs 更大，两者 mtime 相同
        val reportZ = store.saveReport(
            RunDiagnosticReport(runId = "run_z", startedAtMs = 1_700_000_010_000L, outcome = RunDiagnosticReport.OUTCOME_OK),
        )
        val reportA = store.saveReport(
            RunDiagnosticReport(runId = "run_a", startedAtMs = 1_700_000_020_000L, outcome = RunDiagnosticReport.OUTCOME_OK),
        )
        // 验证 saveReport 绝不用合成/历史 startedAtMs 覆写文件真实 mtime
        assertTrue(
            "saveReport must not overwrite report.json mtime with startedAtMs",
            kotlin.math.abs(reportA.lastModified() - System.currentTimeMillis()) < 60_000L,
        )

        // 手动对齐同秒并列窗，再放一个 6 秒前的旧 mtime 目录（其 JSON 内含极大伪造 started_at_ms 用于验证早停）
        val oldDir = File(runsDir, "run_stale_far").apply { mkdirs() }
        val oldReport = File(oldDir, RunDiagnosticsStore.REPORT_FILE_NAME).apply {
            writeText(
                """{"run_id":"run_stale_far","started_at_ms":9999999999999,"outcome":"ok"}""",
                Charsets.UTF_8,
            )
            setLastModified(baseMtime - 6_000L)
        }
        oldDir.setLastModified(baseMtime - 6_000L)

        // 放一个最新 mtime 但 JSON 损坏的目录，验证流式解析自动跳过损坏文件
        val corruptDir = File(runsDir, "run_zz_corrupt").apply { mkdirs() }
        File(corruptDir, RunDiagnosticsStore.REPORT_FILE_NAME).apply {
            writeText("{broken json", Charsets.UTF_8)
            setLastModified(baseMtime + 500L)
        }
        corruptDir.setLastModified(baseMtime + 500L)

        reportZ.setLastModified(baseMtime)
        reportZ.parentFile!!.setLastModified(baseMtime)
        reportA.setLastModified(baseMtime - 200L)
        reportA.parentFile!!.setLastModified(baseMtime - 200L)

        val latest = store.latestReport()
        assertNotNull(latest)
        assertEquals("run_a", latest!!.runId)
        assertTrue(oldReport.isFile)
    }

    @Test
    fun `scanAvailableSnapshots recognizes bmp and webp screenshots across all sources`() {
        val runsDir = File(tempRoot, "debug/runs")
        val logDir = File(tempRoot, "log")
        val piRoot = File(tempRoot, "pi")
        val store = RunDiagnosticsStore(runsDir)

        val now = System.currentTimeMillis()
        val runWebp = File(runsDir, "run_img/shot.webp").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(1, 2))
            setLastModified(now - 1_000L)
        }
        val onErrBmp = File(logDir, "on_error/err.bmp").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(3, 4))
            setLastModified(now - 2_000L)
        }
        val inspectBmp = File(tempRoot, "debug/inspect/ui.bmp").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(5, 6))
            setLastModified(now - 3_000L)
        }
        val piInspectWebp = File(piRoot, "debug/inspect/pi_ui.webp").apply {
            parentFile!!.mkdirs()
            writeBytes(byteArrayOf(7, 8))
            setLastModified(now - 4_000L)
        }

        val scanned = store.scanAvailableSnapshots(logDir, piRoot)
        assertEquals(
            listOf(runWebp.name, onErrBmp.name, inspectBmp.name, piInspectWebp.name),
            scanned.map { it.name },
        )
    }

    @Test
    fun `diagnostic report serializes 8 device health and drop fields when present and omits them when null`() {
        val runsDir = File(tempRoot, "debug/health_fields_runs")
        val store = RunDiagnosticsStore(runsDir)

        // 1) 全 8 个新增字段为 null 时受 @EncodeDefault(NEVER) 约束绝不写入 JSON
        val minimalFile = store.saveReport(
            RunDiagnosticReport(
                runId = "run_minimal_health",
                startedAtMs = 1_700_000_000_000L,
                outcome = RunDiagnosticReport.OUTCOME_OK,
            ),
        )
        val minimalJson = minimalFile.readText(Charsets.UTF_8)
        for (key in listOf(
            "\"battery_pct\"",
            "\"charging\"",
            "\"battery_temp_c\"",
            "\"thermal_status\"",
            "\"avail_mem_mb\"",
            "\"low_memory\"",
            "\"app_log_dropped\"",
            "\"dropped_non_critical_logs\"",
        )) {
            assertFalse("Null field $key must be omitted by @EncodeDefault(NEVER)", minimalJson.contains(key))
        }

        // 2) 旧版 JSON 不含任何新增键时 100% 向后兼容反序列化（全部回落 null）
        val legacyDir = File(runsDir, "run_legacy_no_health").apply { mkdirs() }
        File(legacyDir, RunDiagnosticsStore.REPORT_FILE_NAME).writeText(
            """{"run_id":"run_legacy_no_health","started_at_ms":1700000001000,"outcome":"ok"}""",
            Charsets.UTF_8,
        )
        val legacyLoaded = store.loadReport("run_legacy_no_health")
        assertNotNull(legacyLoaded)
        assertNull(legacyLoaded!!.batteryPct)
        assertNull(legacyLoaded.charging)
        assertNull(legacyLoaded.batteryTempC)
        assertNull(legacyLoaded.thermalStatus)
        assertNull(legacyLoaded.availMemMb)
        assertNull(legacyLoaded.lowMemory)
        assertNull(legacyLoaded.appLogDropped)
        assertNull(legacyLoaded.droppedNonCriticalLogs)

        // 3) 8 字段全部填充时按契约精确键名序列化并完整回读
        val populated = RunDiagnosticReport(
            runId = "run_full_health",
            startedAtMs = 1_700_000_002_000L,
            durationMs = 4_200L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            batteryPct = 82,
            charging = true,
            batteryTempC = 38.5f,
            thermalStatus = "MODERATE",
            availMemMb = 2048L,
            lowMemory = false,
            appLogDropped = 4L,
            droppedNonCriticalLogs = 9L,
        )
        val populatedFile = store.saveReport(populated)
        val populatedJson = populatedFile.readText(Charsets.UTF_8)
        assertTrue(populatedJson.contains("\"battery_pct\""))
        assertTrue(populatedJson.contains("\"charging\""))
        assertTrue(populatedJson.contains("\"battery_temp_c\""))
        assertTrue(populatedJson.contains("\"thermal_status\""))
        assertTrue(populatedJson.contains("\"avail_mem_mb\""))
        assertTrue(populatedJson.contains("\"low_memory\""))
        assertTrue(populatedJson.contains("\"app_log_dropped\""))
        assertTrue(populatedJson.contains("\"dropped_non_critical_logs\""))

        val reloaded = store.loadReport("run_full_health")!!
        assertEquals(82, reloaded.batteryPct)
        assertEquals(true, reloaded.charging)
        assertEquals(38.5f, reloaded.batteryTempC!!, 1e-4f)
        assertEquals("MODERATE", reloaded.thermalStatus)
        assertEquals(2048L, reloaded.availMemMb)
        assertEquals(false, reloaded.lowMemory)
        assertEquals(4L, reloaded.appLogDropped)
        assertEquals(9L, reloaded.droppedNonCriticalLogs)

        // 4) 非有限浮点温度（NaN）自动清洗为 null 防止 JSON 序列化抛异常，且 thermalStatus 经过脱敏
        store.saveReport(
            RunDiagnosticReport(
                runId = "run_nan_temp",
                startedAtMs = 1_700_000_003_000L,
                outcome = RunDiagnosticReport.OUTCOME_OK,
                batteryTempC = Float.NaN,
                thermalStatus = "LIGHT DynLeak99",
            ),
            dynamicSecrets = listOf("DynLeak99"),
        )
        val sanitized = store.loadReport("run_nan_temp")!!
        assertNull(sanitized.batteryTempC)
        assertFalse(sanitized.thermalStatus!!.contains("DynLeak99"))
    }

    @Test
    fun `formatRedactedTextSummary renders compact redacted device health line only when metrics exist`() {
        val emptyMetrics = RunDiagnosticReport(
            runId = "run_no_health",
            startedAtMs = 1_700_000_000_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
        )
        val emptySummary = RunDiagnosticsStore.formatRedactedTextSummary(emptyMetrics)
        assertFalse("Summary must omit device_health line when all 8 fields are null", emptySummary.contains("device_health:"))

        val fullMetrics = RunDiagnosticReport(
            runId = "run_with_health",
            startedAtMs = 1_700_000_001_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            batteryPct = 82,
            charging = true,
            batteryTempC = 38.5f,
            thermalStatus = "MODERATE",
            availMemMb = 2048L,
            lowMemory = false,
            appLogDropped = 4L,
            droppedNonCriticalLogs = 9L,
        )
        val fullSummary = RunDiagnosticsStore.formatRedactedTextSummary(fullMetrics)
        assertTrue(
            "Expected compact device_health summary line, got:\n$fullSummary",
            fullSummary.contains(
                "device_health: battery=82%(charging) temp=38.5C thermal=MODERATE avail_mem=2048MB low_mem=false app_log_dropped=4 dropped_non_critical_logs=9",
            ),
        )

        // 仅存在丢弃计数时同样输出紧凑摘要行，并对敏感词脱敏
        val dropOnly = RunDiagnosticReport(
            runId = "run_drop_only",
            startedAtMs = 1_700_000_002_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            thermalStatus = "token=secret_health_tok",
            droppedNonCriticalLogs = 3L,
        )
        val dropOnlySummary = RunDiagnosticsStore.formatRedactedTextSummary(
            dropOnly,
            dynamicSecrets = listOf("secret_health_tok"),
        )
        assertTrue(dropOnlySummary.contains("device_health:"))
        assertTrue(dropOnlySummary.contains("dropped_non_critical_logs=3"))
        assertFalse(dropOnlySummary.contains("secret_health_tok"))
    }

    @Test
    fun `report json falls back to observedFps when agent metrics emit no fps samples and preserves agent fps`() =
        runTest {
            val tempRoot = java.nio.file.Files.createTempDirectory("petit_telemetry_observed_fps_test").toFile()
            try {
                val eventsFlow = MutableSharedFlow<RunnerEventEnvelope>()
                val projectFlow = MutableStateFlow<ProjectState>(sampleProject())
                val settings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = false
                }
                val metrics = LiveRunMetricsAccumulator(clock = { 20_000L })
                val store = RunDiagnosticsStore(File(tempRoot, "debug/runs"))
                var observedFpsCalls = 0

                val controller = TelemetryController(
                    projectState = projectFlow,
                    settings = settings,
                    runnerEvents = eventsFlow,
                    scope = backgroundScope,
                    secrets = { emptyList() },
                    runtime = CapturingRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File(tempRoot, "log/crash") },
                    collectRunTags = { emptyMap() },
                    buildProjectVersion = "0.3.0",
                    clientAppVersion = "0.3.0",
                    clientBuildType = "debug",
                    attachScreenshotsFlow = MutableStateFlow(false),
                    metricsAccumulator = metrics,
                    diagnosticsStoreProvider = { store },
                    clock = { 20_000L },
                    ioDispatcher = UnconfinedTestDispatcher(testScheduler),
                    observedFpsProvider = {
                        observedFpsCalls++
                        30.47
                    },
                )
                controller.setup()
                advanceUntilIdle()

                // 1) 无常规 Agent FPS 样本时，收口自动回落到显示实测 observedFps（不再输出 0.0）
                eventsFlow.emit(RunnerEventEnvelope("run-observed-fallback", "Daily", RunnerEvent.Progress("PetitDaily", 0, 1)))
                eventsFlow.emit(RunnerEventEnvelope("run-observed-fallback", "Daily", RunnerEvent.TaskFinished(0, success = true)))
                eventsFlow.emit(
                    RunnerEventEnvelope(
                        "run-observed-fallback",
                        "Daily",
                        RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())),
                    ),
                )
                advanceUntilIdle()

                val fallbackReport = store.loadReport("run-observed-fallback")
                assertNotNull(fallbackReport)
                assertEquals(1, observedFpsCalls)
                assertEquals(30.47, fallbackReport!!.fpsAvg, 1e-6)
                assertEquals(30.47, fallbackReport.fpsP50, 1e-6)
                assertEquals(30.47, fallbackReport.fpsP95, 1e-6)

                // 2) 当存在常规 Agent FPS 样本时，优先使用 Agent 样本且不触发多余 observedFps IPC
                eventsFlow.emit(RunnerEventEnvelope("run-agent-fps", "Woodcut", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
                eventsFlow.emit(
                    RunnerEventEnvelope(
                        "run-agent-fps",
                        "Woodcut",
                        RunnerEvent.AgentOutput("""@@PETIT:METRIC@@ {"phase":"chop","fps":24.5}""", false),
                    ),
                )
                eventsFlow.emit(RunnerEventEnvelope("run-agent-fps", "Woodcut", RunnerEvent.TaskFinished(0, success = true)))
                eventsFlow.emit(
                    RunnerEventEnvelope(
                        "run-agent-fps",
                        "Woodcut",
                        RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())),
                    ),
                )
                advanceUntilIdle()

                val agentReport = store.loadReport("run-agent-fps")
                assertNotNull(agentReport)
                assertEquals(1, observedFpsCalls)
                assertEquals(24.5, agentReport!!.fpsAvg, 1e-6)
            } finally {
                tempRoot.deleteRecursively()
            }
        }

    @Test
    fun `LiveRunMetricsAccumulator records observed fps as fallback and prioritizes agent fps`() {
        val acc = LiveRunMetricsAccumulator(clock = { 10_000L })
        acc.beginRun("run-obs-1")

        // 非法值与不匹配的 runId 被忽略
        acc.recordObservedFps(0.0, expectedRunId = "run-obs-1")
        acc.recordObservedFps(-5.0, expectedRunId = "run-obs-1")
        acc.recordObservedFps(Double.NaN, expectedRunId = "run-obs-1")
        acc.recordObservedFps(30.0, expectedRunId = "run-other")
        assertFalse(acc.snapshot().fps.hasSamples)

        // 记录来自显示监控的多拍真实观测 FPS
        acc.recordObservedFps(29.0, expectedRunId = "run-obs-1")
        acc.recordObservedFps(31.0, expectedRunId = "run-obs-1")
        val observedSnap = acc.snapshot().fps
        assertTrue(observedSnap.hasSamples)
        assertEquals(2, observedSnap.sampleCount)
        assertEquals(30.0, observedSnap.avg, 1e-6)
        assertEquals(30.0, observedSnap.p50, 1e-6)

        // 一旦 Agent 上报自身算法 FPS，立刻切换为纯净 Agent 样本，绝不被显示帧率混染
        acc.onAgentStdoutLine("""@@PETIT:METRIC@@ {"phase":"reel","fps":14.0}""")
        val agentSnap = acc.snapshot().fps
        assertEquals(1, agentSnap.sampleCount)
        assertEquals(14.0, agentSnap.avg, 1e-6)

        // 后续继续收到显示帧率不会覆盖已有的 Agent 样本
        acc.recordObservedFps(30.5, expectedRunId = "run-obs-1")
        assertEquals(14.0, acc.snapshot().fps.avg, 1e-6)
    }

    @Test
    fun `buildObservedFpsProvider prefers getGameFps and falls back to display diagnostics observedFps`() =
        runTest {
            val fakeService = com.aliothmoon.maafw.privileged.FakePrivilegedService().apply {
                currentGameFps = 29.75f
            }
            val port = mockk<com.aliothmoon.maafw.privileged.PrivilegedServicePort>(relaxed = true)
            every { port.serviceOrNull() } returns fakeService
            val provider = TelemetryController.buildObservedFpsProvider(port)

            // 1) getGameFps 为正时直接返回
            assertEquals(29.75, provider("run-1")!!, 1e-4)

            // 2) getGameFps 不可用（-1f）时回落解析 getDisplayDiagnosticsJson 的 observedFps
            fakeService.currentGameFps = -1f
            val diagSnapshot = com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder.build(
                executionId = "run-2",
                mode = "background",
                requested = com.aliothmoon.maafw.runner.DisplayRequestedSpec(1280, 720, 320, "auto"),
                displayGeneration = 1L,
                display = null,
                window = com.aliothmoon.maafw.runner.DisplayWindowInfo(
                    displayId = 5,
                    targetPackage = "com.miHoYo.Planet",
                    targetVisible = true,
                    bounds = listOf(0, 0, 1280, 720),
                    source = "task_info",
                    confidence = "high",
                ),
                capture = null,
                controllerRaw = null,
                cachedImage = null,
                frameHealth = com.aliothmoon.maafw.runner.DisplayFrameHealthInfo(status = "OK"),
                observedFps = 30.47,
            )
            fakeService.displayDiagnosticsJson =
                com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder.encodeToJson(diagSnapshot)
            assertEquals(30.47, provider("run-2")!!, 1e-4)
        }
}
