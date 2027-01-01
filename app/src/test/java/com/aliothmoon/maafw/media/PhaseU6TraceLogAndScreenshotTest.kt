package com.aliothmoon.maafw.media

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.ExternalNotificationService
import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationRunPermit
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.ProviderSnapshot
import com.aliothmoon.maafw.notification.RunEventNotifier
import com.aliothmoon.maafw.notification.shouldMaskNotificationScreenshotUid
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.remote.canReuseLoadedAgents
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.EngageResult
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.NotificationHook
import com.aliothmoon.maafw.runner.PassthroughFocusContentResolver
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunContext
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogComposer
import com.aliothmoon.maafw.runner.RunLogContext
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunSessionRecord
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.runner.RuntimeTask
import com.aliothmoon.maafw.runner.parseStructuredAgentLine
import com.aliothmoon.maafw.runner.resolveEffectivePiEnv
import com.aliothmoon.maafw.runner.stripStructuredContextPrefix
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.telemetry.ActiveTelemetry
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTracer
import com.aliothmoon.maafw.telemetry.TelemetryController
import com.aliothmoon.maafw.telemetry.TelemetryRuntime
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.media.UidMaskSpec
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.slot
import io.mockk.unmockkObject
import io.mockk.verify
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU6TraceLogAndScreenshotTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
        runCatching { unmockkObject(AppPaths) }
    }

    @Test
    fun `PetitAgentEnv injects PETIT_LOG_LEVEL PETIT_TRACE_ID PETIT_SPAN_ID PETIT_RUN_ID and invalidates reuse on change`() {
        val piRoot = temp.newFolder("pi_u6_env")
        val traceId = "0123456789abcdef0123456789abcdef"
        val spanId = "fedcba9876543210"
        val plan = samplePlan(traceId = traceId, spanId = spanId)

        val envDebug = resolveEffectivePiEnv(plan, RemoteBackend.SHIZUKU, RunMode.BACKGROUND, piRoot, piRoot, PetitAgentEnv.SafeInsets.ZERO, debugMode = true, runId = "exec-u6-01")
        assertEquals("debug", envDebug[PetitAgentEnv.KEY_LOG_LEVEL])
        assertEquals(traceId, envDebug[PetitAgentEnv.KEY_TRACE_ID])
        assertEquals(spanId, envDebug[PetitAgentEnv.KEY_SPAN_ID])
        assertEquals("exec-u6-01", envDebug[PetitAgentEnv.KEY_RUN_ID])

        val envInfo = resolveEffectivePiEnv(plan, RemoteBackend.SHIZUKU, RunMode.BACKGROUND, piRoot, piRoot, PetitAgentEnv.SafeInsets.ZERO, debugMode = false, runId = "exec-u6-01")
        assertEquals("info", envInfo[PetitAgentEnv.KEY_LOG_LEVEL])

        // 切换调试模式（PETIT_LOG_LEVEL 变化）必须触发 agent 重建/重载
        val agents = listOf(AgentPayload("libpetit_agent.so", emptyList()))
        val resultDir = File(piRoot, "results")
        assertFalse(canReuseLoadedAgents(agents, agents, resultDir, resultDir, envInfo, envDebug, activeCount = 1, allAlive = { true }))

        // 非法 traceId / spanId 绝不注入
        val badEnv = PetitAgentEnv.build(
            backend = RemoteBackend.ACCESSIBILITY, runMode = RunMode.FOREGROUND, piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO, debugMode = false,
            traceId = "not-a-hex;rm", spanId = "0000000000000000", runId = "exec-clean\r\n",
        )
        assertEquals("info", badEnv[PetitAgentEnv.KEY_LOG_LEVEL])
        assertNull(badEnv[PetitAgentEnv.KEY_TRACE_ID])
        assertNull(badEnv[PetitAgentEnv.KEY_SPAN_ID])
        assertEquals("exec-clean", badEnv[PetitAgentEnv.KEY_RUN_ID])
    }

    @Test
    fun `AgentOutputText and RunLogComposer strip ctx prefix while preserving clean UI text and reporting context`() {
        val pBoth = parseStructuredAgentLine("@@PETIT:WARN@@ [ctx r=3 s=cast] cast retry timeout")
        assertNotNull(pBoth)
        assertEquals(RunLogKind.Warning, pBoth!!.kind)
        assertEquals("cast retry timeout", pBoth.text)
        assertEquals(3, pBoth.roundIndex)
        assertEquals("cast", pBoth.opStage)

        val pRoundOnly = parseStructuredAgentLine("@@PETIT:DEBUG@@ [ctx r=7] bite_cc=0.91")
        assertNotNull(pRoundOnly)
        assertEquals(RunLogKind.Debug, pRoundOnly!!.kind)
        assertEquals("bite_cc=0.91", pRoundOnly.text)
        assertEquals(7, pRoundOnly.roundIndex)
        assertNull(pRoundOnly.opStage)

        val pStageOnly = parseStructuredAgentLine("@@PETIT:ERR@@ [ctx s=nav_home] white line lost")
        assertNotNull(pStageOnly)
        assertEquals(RunLogKind.Error, pStageOnly!!.kind)
        assertEquals("white line lost", pStageOnly.text)
        assertNull(pStageOnly.roundIndex)
        assertEquals("nav_home", pStageOnly.opStage)

        // 未知/非法/重复键/越界字符机器头绝不误剥离（与 C++ telemetry.cpp 100% 对齐）
        for (invalid in listOf("[ctx foo=bar] keep me", "[ctx r=1 r=2] dup r", "[ctx s=a s=b] dup s", "[ctx s=a/b] slash")) {
            val (unchanged, badCtx) = stripStructuredContextPrefix(invalid)
            assertEquals(invalid, unchanged)
            assertNull(badCtx)
        }

        val reported = mutableListOf<Pair<Int?, String?>>()
        val composer = RunLogComposer(
            onMetric = null,
            onTraceContext = { r, s -> reported += (r to s) },
        )
        val entry = composer.compose(
            event = RunnerEvent.AgentOutput("@@PETIT:WARN@@ [ctx r=4 s=reel] line tension high", fromStderr = false),
            id = 1L,
            atMillis = 1000L,
            context = RunLogContext(executionId = "exec-1"),
        )
        assertNotNull(entry)
        assertEquals(RunLogKind.Warning, entry!!.kind)
        assertEquals(UiText.Verbatim("line tension high"), entry.text)
        assertEquals(listOf(4 to "reel"), reported)

        // round_metrics 指标行静默消费并回调 roundIndex
        val metricEntry = composer.compose(
            event = RunnerEvent.AgentOutput(
                """@@PETIT:METRIC@@ {"event":"round_metrics","task":"CoastalFishing","round_index":9,"round_ms":4200.0,"ops":[]}""",
                fromStderr = false,
            ),
            id = 2L,
            atMillis = 2000L,
            context = RunLogContext(executionId = "exec-1"),
        )
        assertNull(metricEntry)
        assertEquals(9 to null, reported.last())
    }

    @Test
    fun `RunLogRecorder fills traceId spanId roundIndex opStage on persisted JSONL lines`() = runTest(UnconfinedTestDispatcher()) {
        val logDir = temp.newFolder("run_log_u6")
        mockkObject(AppPaths)
        every { AppPaths.LOG_DIR } returns logDir

        val runner = FakeRunnerPort()
        val projectRepo = mockk<ProjectRepository> {
            every { state } returns MutableStateFlow<ProjectState>(ProjectState.Loading)
        }
        val dispatcher = FocusDispatcher(
            projectRepository = projectRepo,
            resolver = PassthroughFocusContentResolver,
            runnerPort = runner,
            scope = backgroundScope,
        )
        val recorder = RunLogRecorder(
            focusDispatcher = dispatcher,
            store = RunSessionLogStore(),
            renderText = { (it as? UiText.Verbatim)?.value ?: it.toString() },
            includeDetails = { true },
            scope = backgroundScope,
            clock = { 1_700_000_000_000L },
            progressAggregator = RunProgressAggregator(appSessionId = "app-u6"),
        )

        val traceId = "abcdef0123456789abcdef0123456789"
        val spanId = "1122334455667788"
        val plan = samplePlan(traceId = traceId, spanId = spanId)

        recorder.begin(plan, "exec-trace-1")
        runner.emit(
            RunnerEvent.Progress("CoastalFishing", 0, 1, taskInstanceId = "inst-1", taskAttempt = 1),
            "exec-trace-1",
            taskLabel = "CoastalFishing",
        )
        runner.emit(
            RunnerEvent.AgentOutput("@@PETIT:WARN@@ [ctx r=3 s=cast] aim retry", fromStderr = false),
            "exec-trace-1",
            taskLabel = "CoastalFishing",
        )
        // round_metrics 推进 activeTraceContext.roundIndex 至 5，后续普通结构化日志应继承 roundIndex=5
        runner.emit(
            RunnerEvent.AgentOutput(
                """@@PETIT:METRIC@@ {"event":"round_metrics","task":"CoastalFishing","round_index":5,"round_ms":3100.0,"ops":[]}""",
                fromStderr = false,
            ),
            "exec-trace-1",
            taskLabel = "CoastalFishing",
        )
        runner.emit(
            RunnerEvent.AgentOutput("@@PETIT:INFO@@ caught silver fish", fromStderr = false),
            "exec-trace-1",
            taskLabel = "CoastalFishing",
        )
        // 切换至下一任务实例时必须清空上一任务的 roundIndex / opStage，防止跨任务串味
        runner.emit(
            RunnerEvent.Progress("DailyTask", 1, 2, taskInstanceId = "inst-2", taskAttempt = 1),
            "exec-trace-1",
            taskLabel = "DailyTask",
        )
        runner.emit(
            RunnerEvent.AgentOutput("@@PETIT:INFO@@ second task started", fromStderr = false),
            "exec-trace-1",
            taskLabel = "DailyTask",
        )
        val okResult = ExecutionResult.Completed(emptyList())
        runner.emit(RunnerEvent.ExecutionFinished(okResult), "exec-trace-1")
        recorder.end("exec-trace-1", RunEndReason.Ran(okResult))

        val sessionFile = File(logDir, "run").listFiles()!!.single()
        val json = Json { ignoreUnknownKeys = true }
        val records = sessionFile.readLines()
            .filter(String::isNotBlank)
            .map { json.decodeFromString(RunSessionRecord.serializer(), it) }
        val header = records.filterIsInstance<RunSessionRecord.Header>().single()
        assertEquals(traceId, header.traceId)
        assertEquals(spanId, header.spanId)

        val lines = records.filterIsInstance<RunSessionRecord.Line>()
        val warnLine = lines.first { it.text == "aim retry" }
        assertEquals(traceId, warnLine.traceId)
        assertEquals(spanId, warnLine.spanId)
        assertEquals(3, warnLine.roundIndex)
        assertEquals("cast", warnLine.opStage)

        val infoLine = lines.first { it.text == "caught silver fish" }
        assertEquals(traceId, infoLine.traceId)
        assertEquals(spanId, infoLine.spanId)
        assertEquals(5, infoLine.roundIndex)
        assertEquals("cast", infoLine.opStage)

        val secondTaskLine = lines.first { it.text == "second task started" }
        assertEquals(traceId, secondTaskLine.traceId)
        assertEquals(spanId, secondTaskLine.spanId)
        assertNull("roundIndex must reset when switching task instance", secondTaskLine.roundIndex)
        assertNull("opStage must reset when switching task instance", secondTaskLine.opStage)

        val structuredHeader = RunSessionLogStore().readAsStructuredEvents(sessionFile.name)
            .first { it.event == "session_header" }
        assertEquals(traceId, structuredHeader.evidence["traceId"])
        assertEquals(spanId, structuredHeader.evidence["spanId"])
    }

    @Test
    fun `RunPlanBuilder generates unified default traceId and spanId when omitted or invalid`() {
        val cfgId = RunConfigurationId("cfg-default-trace")
        val def = ProjectDefinition(
            name = "PetitMeow",
            version = "1.0.0",
            controllers = listOf(ControllerDefinition(name = "Android", type = "Adb")),
            resources = listOf(ResourceDefinition(name = "Official", paths = listOf("./base"))),
            tasks = listOf(
                TaskDefinition(
                    name = "CoastalFishing",
                    entry = "PetitCoastalFishing",
                    description = null,
                    groups = emptyList(),
                    optionNames = emptyList(),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = emptyList(),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ),
            groups = emptyList(),
            options = emptyMap(),
            templates = emptyList(),
            agents = listOf(AgentDefinition(childExec = "libpetit_agent.so", childArgs = emptyList())),
        )
        val cfg = UserConfiguration(
            initialized = true,
            activeResourceName = "Official",
            configurations = listOf(RunConfiguration(cfgId, "Default", listOf(ConfiguredTask("CoastalFishing", instanceId = "inst-1")))),
            activeConfigurationId = cfgId,
        )
        val piRoot = temp.newFolder("pi_u6_plan_trace")
        for ((inTrace, inSpan) in listOf(null to null, "bad;trace" to "0000000000000000")) {
            val built = RunPlanBuilder.build(def, cfg, traceId = inTrace, spanId = inSpan)
            assertTrue("Expected Success, got $built", built is RunPlanResult.Success)
            val plan = (built as RunPlanResult.Success).plan
            assertNotNull(plan.traceId)
            assertNotNull(plan.spanId)
            assertEquals(plan.traceId, TraceContext.sanitizeTraceId(plan.traceId))
            assertEquals(plan.spanId, TraceContext.sanitizeSpanId(plan.spanId))
            val env = resolveEffectivePiEnv(plan, RemoteBackend.SHIZUKU, RunMode.BACKGROUND, piRoot, piRoot, PetitAgentEnv.SafeInsets.ZERO)
            assertEquals(plan.traceId, env[PetitAgentEnv.KEY_TRACE_ID])
            assertEquals(plan.spanId, env[PetitAgentEnv.KEY_SPAN_ID])
        }
    }

    @Test
    fun `RunDiagnosticsStore and TelemetryController persist trace_id span_id compatibly with zero Sentry init when disabled`() = runTest(UnconfinedTestDispatcher()) {
        val runsDir = temp.newFolder("diag_runs_u6")
        val store = RunDiagnosticsStore(runsDir)

        // 旧版 report.json 缺失 trace_id / span_id 时必须 100% 兼容读取
        val legacyDir = File(runsDir, "legacy_run").apply { mkdirs() }
        File(legacyDir, RunDiagnosticsStore.REPORT_FILE_NAME).writeText(
            """{"run_id":"legacy_run","started_at_ms":1700000000000,"outcome":"ok"}""",
            Charsets.UTF_8,
        )
        val legacy = store.loadReport("legacy_run")
        assertNotNull(legacy)
        assertNull(legacy!!.traceId)
        assertNull(legacy.spanId)

        // 新报告携带 trace_id / span_id 正常落盘与回读
        val traceId = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        val spanId = "bbbbbbbbbbbbbbbb"
        store.saveReport(
            RunDiagnosticReport(
                runId = "run_u6_trace",
                startedAtMs = 1_700_000_001_000L,
                outcome = RunDiagnosticReport.OUTCOME_OK,
                traceId = traceId.uppercase(),
                spanId = spanId.uppercase(),
            ),
        )
        val loaded = store.loadReport("run_u6_trace")
        assertNotNull(loaded)
        assertEquals(traceId, loaded!!.traceId)
        assertEquals(spanId, loaded.spanId)

        // 遥测关闭时：TelemetryController 完整落盘 trace_id/span_id，且绝不调用 runtime.init 或联网
        val runtime = RecordingTelemetryRuntime()
        val settings = fakeSettingsGateway(telemetryEnabled = false)
        val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
        val controller = TelemetryController(
            projectState = MutableStateFlow(ProjectState.Loading),
            settings = settings,
            runnerEvents = events,
            scope = backgroundScope,
            secrets = { emptyList() },
            runtime = runtime,
            logSources = { emptyList() },
            crashDir = { temp.newFolder("crash_u6") },
            collectRunTags = { emptyMap() },
            diagnosticsStoreProvider = { store },
            ioDispatcher = UnconfinedTestDispatcher(testScheduler),
        )
        controller.setup()
        testScheduler.runCurrent()

        val plan = samplePlan(traceId = traceId, spanId = spanId)
        controller.begin("exec-offline-u6", plan)
        events.emit(RunnerEventEnvelope("exec-offline-u6", "Fish", RunnerEvent.Progress("Fish", 0, 1, "inst-1", 1)))
        events.emit(
            RunnerEventEnvelope(
                "exec-offline-u6",
                "Fish",
                RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())),
            ),
        )
        testScheduler.advanceUntilIdle()

        assertEquals("Sentry runtime must never init when telemetryEnabled=false", 0, runtime.initCount)
        assertTrue("No Sentry tags may be sent when telemetry disabled", runtime.tags.isEmpty())
        val savedOffline = store.loadReport("exec-offline-u6")
        assertNotNull(savedOffline)
        assertEquals(traceId, savedOffline!!.traceId)
        assertEquals(spanId, savedOffline.spanId)

        // RunTracer 开启时关联写入同一 trace.id / span.id tag
        val capturedSpanTags = mutableMapOf<String, String>()
        val fakeSpan = mockk<ISpan>(relaxed = true) {
            every { setTag(any<String>(), any<String>()) } answers {
                capturedSpanTags[firstArg<String>()] = secondArg<String>()
            }
            every { startChild(any<String>(), any<String>()) } returns NoOpSpan.getInstance()
        }
        val tracer = RunTracer(startTransaction = { _, _ -> fakeSpan })
        tracer.begin("exec-online-u6", plan)
        tracer.onEvent("exec-online-u6", RunnerEvent.Progress("Fish", 0, 1, "inst-1", 1))
        assertEquals(traceId, capturedSpanTags["trace.id"])
        assertEquals(spanId, capturedSpanTags["span.id"])
    }

    @Test
    fun `ScreenshotPipeline enforces profile compression quotas pixel UID masking and safe cache cleanup`() {
        // 1. 统一像素管线：maskUid=true 涂黑右下角；maskUid=false 保留原像素；编码失败严格 fail-closed
        val w = 640
        val h = 360
        val white = 0xFFFFFFFF.toInt()
        val pixels = IntArray(w * h) { white }
        val rect = UidMaskSpec.computeMaskRect(w, h)
        val phoneRect = UidMaskSpec.computePhoneMaskRect(w, h)
        assertEquals(listOf(rect.x, rect.y, rect.width, rect.height), UidMasker.uidRectPx(w, h))
        assertEquals(listOf(phoneRect.x, phoneRect.y, phoneRect.width, phoneRect.height), UidMasker.phoneUidRectPx(w, h))

        var seenMaskedCorner = 0
        var seenMaskedPhone = 0
        val maskedBytes = ScreenshotPipeline.processArgbPixelsToBytes(
            pixels = pixels,
            width = w,
            height = h,
            profile = ScreenshotProfile.NOTIFICATION_ATTACHMENT,
            maskUid = true,
        ) { prepared, _, _, _ ->
            seenMaskedCorner = prepared[rect.top * w + rect.left]
            seenMaskedPhone = prepared[phoneRect.top * w + phoneRect.left]
            byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x01)
        }
        assertNotNull(maskedBytes)
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, seenMaskedCorner)
        assertEquals(UidMaskSpec.OPAQUE_BLACK_ARGB, seenMaskedPhone)

        var seenUnmaskedCorner = 0
        val unmaskedBytes = ScreenshotPipeline.processArgbPixelsToBytes(
            pixels = pixels,
            width = w,
            height = h,
            profile = ScreenshotProfile.NOTIFICATION_ATTACHMENT,
            maskUid = false,
        ) { prepared, _, _, _ ->
            seenUnmaskedCorner = prepared[rect.top * w + rect.left]
            byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x02)
        }
        assertNotNull(unmaskedBytes)
        assertEquals(white, seenUnmaskedCorner)

        // TELEMETRY_OPTIMIZE 严格遵循 960px + 78->66->54->42 + <= 112 KiB
        val attempts = mutableListOf<Triple<Int, Int, Int>>()
        val optOut = ScreenshotPipeline.selectCompressedPayload(
            width = 1920,
            height = 1080,
            profile = ScreenshotProfile.TELEMETRY_OPTIMIZE,
        ) { tw, th, q ->
            attempts += Triple(tw, th, q)
            if (q == 54) ByteArray(90 * 1024) else ByteArray(140 * 1024)
        }
        assertNotNull(optOut)
        assertTrue(optOut!!.size <= ScreenshotProfile.TELEMETRY_OPTIMIZE.maxBytes)
        assertEquals(Triple(960, 540, 78), attempts[0])
        assertEquals(Triple(960, 540, 66), attempts[1])
        assertEquals(Triple(960, 540, 54), attempts[2])

        // 损坏文件走 processForNotification(maskUid=true) 必须 fail-closed 返回 null
        val corruptFile = File(temp.newFolder("corrupt_shot"), "bad.jpg").apply { writeBytes(byteArrayOf(1, 2, 3)) }
        assertNull(ScreenshotPipeline.processForNotification(corruptFile, maskUid = true))

        // 2. 过期缓存清理：按时长/份数/总字节淘汰 + 拒绝非白名单目录（焕彩/账本）+ symlink 防护
        val nowMs = 1_700_000_000_000L
        val cacheDir = temp.newFolder("notification_screenshots")
        val expiredTmp = File(cacheDir, "end_screenshot_old.jpg.tmp").apply { writeBytes(ByteArray(100)); setLastModified(nowMs - 20L * 60L * 1000L) }
        val oldShot = File(cacheDir, "end_screenshot_1.jpg").apply { writeBytes(ByteArray(300)); setLastModified(nowMs - 3000L) }
        val midShot = File(cacheDir, "end_screenshot_2.jpg").apply { writeBytes(ByteArray(300)); setLastModified(nowMs - 2000L) }
        val newShot = File(cacheDir, "end_screenshot_3.jpg").apply { writeBytes(ByteArray(300)); setLastModified(nowMs - 1000L) }
        val fakeSymlink = File(cacheDir, "end_screenshot_link.jpg").apply { writeBytes(ByteArray(500)); setLastModified(nowMs - 999_999_999L) }

        val report = ScreenshotPipeline.cleanupExpiredScreenshotsInternal(
            cacheDir = cacheDir,
            policy = ScreenshotCleanupPolicy(maxFiles = 2, maxTotalBytes = 500L, maxAgeMs = 60_000L, tmpMaxAgeMs = 5L * 60L * 1000L),
            nowMs = nowMs,
            isSymlinkCheck = { it.name == fakeSymlink.name },
        )
        assertFalse(report.skippedUnsafeDir)
        assertEquals(1, report.skippedSymlinks)
        assertFalse("Expired .tmp must be deleted", expiredTmp.exists())
        assertFalse("Oldest shot exceeding byte/file quota must be evicted", oldShot.exists())
        assertFalse("Second oldest shot exceeding 500B total quota must be evicted", midShot.exists())
        assertTrue("Newest shot within quota must remain", newShot.exists())
        assertTrue("Symlink entry must be skipped safely", fakeSymlink.exists())

        // 受保护目录（焕彩纪念图 / 账本）绝不被清理触碰
        val ledgerDir = File(temp.root, "account_stats/notification_screenshots").apply { mkdirs() }
        val ledgerFile = File(ledgerDir, "end_screenshot_keep.jpg").apply { writeBytes(ByteArray(64)) }
        val unsafeLedgerReport = ScreenshotPipeline.cleanupExpiredScreenshots(ledgerDir, nowMs = nowMs)
        assertTrue(unsafeLedgerReport.skippedUnsafeDir)
        assertTrue("Protected account_stats path must never be touched", ledgerFile.exists())

        val radiantDir = temp.newFolder("radiant")
        val radiantImg = File(radiantDir, "end_screenshot_mem.jpg").apply { writeBytes(ByteArray(64)) }
        val unsafeRadiantReport = ScreenshotPipeline.cleanupExpiredScreenshots(radiantDir, nowMs = nowMs)
        assertTrue(unsafeRadiantReport.skippedUnsafeDir)
        assertTrue("Protected radiant directory must never be touched", radiantImg.exists())
    }

    @Test
    fun `resolveOptimizeFormat switches between API 30+ WEBP_LOSSY and API 28-29 JPEG while keeping DIAGNOSTIC_FAILURE JPEG`() {
        // API 28-29 回退 JPEG，API 30+ 切换 WEBP_LOSSY
        assertEquals(OutputImageFormat.JPEG, ScreenshotPipeline.resolveOptimizeFormat(28))
        assertEquals(OutputImageFormat.JPEG, ScreenshotPipeline.resolveOptimizeFormat(29))
        assertEquals(OutputImageFormat.WEBP_LOSSY, ScreenshotPipeline.resolveOptimizeFormat(30))
        assertEquals(OutputImageFormat.WEBP_LOSSY, ScreenshotPipeline.resolveOptimizeFormat(35))
        assertEquals("image/webp", OutputImageFormat.WEBP_LOSSY.mimeType)
        assertEquals("webp", OutputImageFormat.WEBP_LOSSY.ext)
        assertEquals("image/jpeg", OutputImageFormat.JPEG.mimeType)
        assertEquals("jpg", OutputImageFormat.JPEG.ext)

        // 既有 ScreenshotProfile.TELEMETRY_OPTIMIZE JPEG 枚举与 DIAGNOSTIC_FAILURE 严格保持原值不动
        assertArrayEquals(intArrayOf(78, 66, 54, 42), ScreenshotProfile.TELEMETRY_OPTIMIZE.qualitySteps)
        assertArrayEquals(intArrayOf(36, 30), ScreenshotProfile.TELEMETRY_OPTIMIZE.emergencyQualitySteps)
        assertArrayEquals(intArrayOf(82, 68, 52), ScreenshotProfile.DIAGNOSTIC_FAILURE.qualitySteps)
        assertArrayEquals(intArrayOf(40, 30), ScreenshotProfile.DIAGNOSTIC_FAILURE.emergencyQualitySteps)
        val (diagSteps, diagEmergency) = ScreenshotPipeline.qualityStepsFor(
            ScreenshotProfile.DIAGNOSTIC_FAILURE,
            OutputImageFormat.WEBP_LOSSY,
        )
        assertArrayEquals(intArrayOf(82, 68, 52), diagSteps)
        assertArrayEquals(intArrayOf(40, 30), diagEmergency)

        // API 30+ 走 WEBP_LOSSY [82, 72, 60, 48] + 紧急 [30, 24]
        val webpAttempts = mutableListOf<Triple<OutputImageFormat, Pair<Int, Int>, Int>>()
        val webpEncoded = ScreenshotPipeline.selectTelemetryOptimizeEncoded(
            width = 1920,
            height = 1080,
            sdkInt = 30,
            maxBytes = 100,
        ) { format, w, h, q ->
            webpAttempts += Triple(format, w to h, q)
            if (q == 24) ByteArray(80) { 0x57 } else ByteArray(150) { 0x57 }
        }
        assertNotNull(webpEncoded)
        assertEquals("image/webp", webpEncoded!!.mimeType)
        assertEquals("webp", webpEncoded.ext)
        assertEquals(80, webpEncoded.bytes.size)
        assertTrue(webpAttempts.all { it.first == OutputImageFormat.WEBP_LOSSY })
        assertEquals(listOf(82, 72, 60, 48), webpAttempts.take(4).map { it.third })
        assertEquals(listOf(30, 24), webpAttempts.takeLast(2).map { it.third })

        // API 28 与 API 29 走 JPEG [78, 66, 54, 42] + 紧急 [36, 30]
        for (legacySdk in listOf(28, 29)) {
            val jpegAttempts = mutableListOf<Triple<OutputImageFormat, Pair<Int, Int>, Int>>()
            val jpegEncoded = ScreenshotPipeline.selectTelemetryOptimizeEncoded(
                width = 1920,
                height = 1080,
                sdkInt = legacySdk,
                maxBytes = 100,
            ) { format, w, h, q ->
                jpegAttempts += Triple(format, w to h, q)
                if (q == 30) ByteArray(72) { 0x4A } else ByteArray(150) { 0x4A }
            }
            assertNotNull(jpegEncoded)
            assertEquals("image/jpeg", jpegEncoded!!.mimeType)
            assertEquals("jpg", jpegEncoded.ext)
            assertEquals(72, jpegEncoded.bytes.size)
            assertTrue(jpegAttempts.all { it.first == OutputImageFormat.JPEG })
            assertEquals(listOf(78, 66, 54, 42), jpegAttempts.take(4).map { it.third })
            assertEquals(listOf(36, 30), jpegAttempts.takeLast(2).map { it.third })
        }

        // EncodedScreenshot 基于 ByteArray 内容正确覆写 equals / hashCode
        val a = EncodedScreenshot(byteArrayOf(1, 2, 3), "image/webp", "webp")
        val b = EncodedScreenshot(byteArrayOf(1, 2, 3), "image/webp", "webp")
        val c = EncodedScreenshot(byteArrayOf(1, 2, 4), "image/webp", "webp")
        assertEquals(a, b)
        assertEquals(a.hashCode(), b.hashCode())
        assertFalse(a == c)
    }

    @Test
    fun `notification screenshot UID masking defaults on, supports opt-out, fails closed, and cleans cache on release`() = runTest {
        // 默认开启与旧配置空白值回落 true
        assertEquals("true", NotificationSettings().maskNotificationScreenshotUid)
        assertTrue(NotificationSettings().shouldMaskNotificationScreenshotUid())
        assertTrue(NotificationSettings(maskNotificationScreenshotUid = "").shouldMaskNotificationScreenshotUid())
        assertFalse(NotificationSettings(maskNotificationScreenshotUid = "false").shouldMaskNotificationScreenshotUid())

        val cacheDir = temp.newFolder("notification_screenshots")
        val nowMs = 1_700_000_000_000L
        val staleTmp = File(cacheDir, "end_screenshot_stale.jpg.tmp").apply {
            writeBytes(byteArrayOf(1, 2, 3))
            setLastModified(nowMs - 3_600_000L)
        }

        // 场景 A：默认开启打码（maskUid=true）成功输出脱敏图，释放后清理当前暂存与历史过期缓存
        var seenMaskFlag: Boolean? = null
        val maskedResultBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x42)
        val maskedCfg = NotificationSettings(
            attachScreenshot = "true",
            maskNotificationScreenshotUid = "true",
            sendOnComplete = "true",
            enabledProviders = "Telegram",
            telegramBotToken = "tok",
            telegramChatId = "chat-1",
        )
        val optOutCfg = maskedCfg.copy(maskNotificationScreenshotUid = "false")
        val externalMasked = mockExternalWithImagePermit(maskedCfg)
        val settingsMasked = mockSettingsManager { maskedCfg }
        val centerMasked = makeNotificationCenter(externalMasked, settingsMasked, nowMs, fileProcessor = { file, maskUid ->
            assertTrue(file.isFile)
            seenMaskFlag = maskUid
            maskedResultBytes
        })
        val ctxMasked = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)
        ctxMasked.endScreenshot.set(byteArrayOf(9, 8, 7, 6))
        (NotificationHook(centerMasked, clock = { nowMs }, screenshotCacheDir = { cacheDir }).engage(ctxMasked) as EngageResult.Engaged)
            .release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))

        assertEquals(true, seenMaskFlag)
        assertNull("Raw endScreenshot reference must be cleared after release", ctxMasked.endScreenshot.get())
        assertFalse("Stale temp file must be cleaned on release", staleTmp.exists())
        assertTrue("Current run temp file must be deleted on release", cacheDir.listFiles().orEmpty().isEmpty())
        val imgSlot = slot<NotificationImage>()
        verify(exactly = 1) {
            externalMasked.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, capture(imgSlot), any())
        }
        assertArrayEquals(maskedResultBytes, imgSlot.captured.bytes)

        // 场景 B：开启打码但处理失败 -> fail-closed 绝不外发原始未脱敏截图，仅发送文字报告
        val externalFailClosed = mockExternalWithImagePermit(maskedCfg)
        val centerFailClosed = makeNotificationCenter(externalFailClosed, settingsMasked, nowMs, fileProcessor = { _, maskUid ->
            assertTrue(maskUid)
            null
        })
        val ctxFail = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)
        ctxFail.endScreenshot.set(byteArrayOf(1, 2, 3, 4))
        (NotificationHook(centerFailClosed, clock = { nowMs }, screenshotCacheDir = { cacheDir }).engage(ctxFail) as EngageResult.Engaged)
            .release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        verify(exactly = 1) {
            externalFailClosed.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, null, any())
        }
        assertTrue("Temp file must still be deleted on fail-closed path", cacheDir.listFiles().orEmpty().isEmpty())

        // 场景 C：启动即关闭打码开关（maskNotificationScreenshotUid="false"）-> maskUid=false 透传
        var seenOptOutFlag: Boolean? = null
        val unmaskedBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x99.toByte())
        val externalOptOut = mockExternalWithImagePermit(optOutCfg)
        val centerOptOut = makeNotificationCenter(externalOptOut, mockSettingsManager { optOutCfg }, nowMs, fileProcessor = { _, maskUid ->
            seenOptOutFlag = maskUid
            unmaskedBytes
        })
        val ctxOptOut = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)
        ctxOptOut.endScreenshot.set(byteArrayOf(4, 3, 2, 1))
        (NotificationHook(centerOptOut, clock = { nowMs }, screenshotCacheDir = { cacheDir }).engage(ctxOptOut) as EngageResult.Engaged)
            .release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertEquals(false, seenOptOutFlag)
        val optOutImgSlot = slot<NotificationImage>()
        verify(exactly = 1) {
            externalOptOut.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, capture(optOutImgSlot), any())
        }
        assertArrayEquals(unmaskedBytes, optOutImgSlot.captured.bytes)

        // 场景 D（R1 隐私从严并集）：启动时开启打码，运行中途切关闭 -> 仍强制 maskUid=true，绝不发未打码原图
        var liveCfg = maskedCfg
        var seenMidRunMaskFlag: Boolean? = null
        val externalUnion = mockExternalWithImagePermit(maskedCfg)
        val centerUnion = makeNotificationCenter(externalUnion, mockSettingsManager { liveCfg }, nowMs, fileProcessor = { _, maskUid ->
            seenMidRunMaskFlag = maskUid
            maskedResultBytes
        })
        val ctxUnion = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)
        val releaseUnion = (NotificationHook(centerUnion, clock = { nowMs }, screenshotCacheDir = { cacheDir }).engage(ctxUnion) as EngageResult.Engaged).release
        liveCfg = optOutCfg
        ctxUnion.endScreenshot.set(byteArrayOf(7, 7, 7, 7))
        releaseUnion(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertEquals(true, seenMidRunMaskFlag)
        val unionSlot = slot<NotificationImage>()
        verify(exactly = 1) {
            externalUnion.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, capture(unionSlot), any())
        }
        assertArrayEquals(maskedResultBytes, unionSlot.captured.bytes)

        // 场景 E（直传 NotificationImage）：maskUid=true 同样走脱敏且失败 fail-closed 返回 null
        val rawDirectBytes = byteArrayOf(11, 22, 33, 44)
        val externalDirectOk = mockExternalWithImagePermit(maskedCfg)
        var directSeenMask: Boolean? = null
        val centerDirectOk = makeNotificationCenter(externalDirectOk, settingsMasked, nowMs, bytesProcessor = { raw, maskUid ->
            assertArrayEquals(rawDirectBytes, raw)
            directSeenMask = maskUid
            maskedResultBytes
        })
        val directPermitOk = centerDirectOk.createRunPermit("run-direct-ok", nowMs)
        centerDirectOk.onRunFinished(
            reason = RunEndReason.Ran(ExecutionResult.Completed(emptyList())),
            screenshot = NotificationImage(rawDirectBytes),
            permit = directPermitOk,
        )
        assertEquals(true, directSeenMask)
        val directSlot = slot<NotificationImage>()
        verify(exactly = 1) {
            externalDirectOk.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, capture(directSlot), any())
        }
        assertArrayEquals(maskedResultBytes, directSlot.captured.bytes)

        val externalDirectFail = mockExternalWithImagePermit(maskedCfg)
        val centerDirectFail = makeNotificationCenter(externalDirectFail, settingsMasked, nowMs, bytesProcessor = { _, maskUid ->
            assertTrue(maskUid)
            null
        })
        val directPermitFail = centerDirectFail.createRunPermit("run-direct-fail", nowMs)
        centerDirectFail.onRunFinished(
            reason = RunEndReason.Ran(ExecutionResult.Completed(emptyList())),
            screenshot = NotificationImage(rawDirectBytes),
            permit = directPermitFail,
        )
        verify(exactly = 1) {
            externalDirectFail.sendReport(match<NotificationReport> { it.status == NotificationReportStatus.SUCCESS }, null, any())
        }
    }

    private fun mockSettingsManager(provider: () -> NotificationSettings): NotificationSettingsManager =
        mockk(relaxed = true) { coEvery { current() } answers { provider() } }

    private fun makeNotificationCenter(
        external: ExternalNotificationService,
        settings: NotificationSettingsManager,
        nowMs: Long,
        fileProcessor: (File, Boolean) -> ByteArray? = { _, _ -> null },
        bytesProcessor: (ByteArray, Boolean) -> ByteArray? = { _, _ -> null },
    ): NotificationCenter = NotificationCenter(
        eventNotifier = mockk<RunEventNotifier>(relaxed = true),
        external = external,
        settings = settings,
        recorder = mockk(relaxed = true),
        renderText = UiText::toString,
        servicePort = FakePrivilegedServicePort(),
        clock = { nowMs },
        notificationScreenshotProcessor = fileProcessor,
        notificationScreenshotBytesProcessor = bytesProcessor,
    )

    private fun mockExternalWithImagePermit(cfg: NotificationSettings): ExternalNotificationService = mockk(relaxed = true) {
        every { buildRunPermit(any(), any(), any()) } answers {
            NotificationRunPermit(
                runId = firstArg(),
                startedAtMs = thirdArg(),
                initialSettings = cfg,
                initialImageAuthorized = true,
                initialRecipients = mapOf(
                    "Telegram" to ProviderSnapshot(
                        id = "Telegram",
                        destinationFingerprint = NotificationRunPermit.destinationFingerprint("Telegram", cfg),
                        frozenSettings = cfg,
                        supportsImage = true,
                    ),
                ),
            )
        }
    }

    private fun samplePlan(traceId: String? = null, spanId: String? = null): RunPlan = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "1.0.0",
        controller = ControllerDefinition(name = "Android", type = "Adb"),
        resource = ResourceDefinition(name = "Official", paths = listOf("./base")),
        runConfigurationId = RunConfigurationId("cfg-1"),
        tasks = listOf(RuntimeTask("CoastalFishing", "PetitCoastalFishing", emptyList(), "CoastalFishing", taskInstanceId = "inst-1")),
        agents = listOf(AgentDefinition(childExec = "libpetit_agent.so", childArgs = emptyList())),
        traceId = traceId,
        spanId = spanId,
    )

    private fun fakeSettingsGateway(telemetryEnabled: Boolean): AppSettingsGateway = mockk(relaxed = true) {
        every { loaded } returns MutableStateFlow(true)
        every { this@mockk.telemetryEnabled } returns MutableStateFlow(telemetryEnabled)
        every { telemetryAttachScreenshots } returns MutableStateFlow(false)
        every { updateChannel } returns MutableStateFlow(com.aliothmoon.maafw.update.UpdateChannel.STABLE)
        every { runMode } returns MutableStateFlow(RunMode.BACKGROUND)
        every { resolutionPreset } returns MutableStateFlow(com.aliothmoon.maafw.runner.ResolutionPresets.builtIn.first())
        every { aiInferenceEp } returns MutableStateFlow(com.aliothmoon.maafw.runner.InferenceEp.AUTO)
    }

    private class FakeRunnerPort : RunnerPort {
        private val _state = MutableStateFlow(RunnerState())
        override val state: StateFlow<RunnerState> = _state.asStateFlow()
        private val _events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 64)
        override val events: Flow<RunnerEventEnvelope> = _events
        override suspend fun start(plan: RunPlan, executionId: String) = RunnerCommandResult.Accepted
        override suspend fun stop() = RunnerCommandResult.Accepted
        fun emit(event: RunnerEvent, executionId: String, taskLabel: String? = null) {
            _events.tryEmit(RunnerEventEnvelope(executionId = executionId, taskLabel = taskLabel, event = event))
        }
    }

    private class RecordingTelemetryRuntime : TelemetryRuntime {
        var initCount = 0
        val tags = mutableMapOf<String, String>()
        override fun init(telemetry: ActiveTelemetry, release: String, appVersion: String, buildType: String, secretsProvider: () -> List<String>) { initCount++ }
        override fun endSessionAndClose() = Unit
        override fun startTransaction(name: String, op: String): ISpan = NoOpSpan.getInstance()
        override fun setTag(key: String, value: String) { tags[key] = value }
        override fun addBreadcrumb(breadcrumb: Breadcrumb) = Unit
        override fun captureEvent(event: SentryEvent): String = ""
        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }
}
