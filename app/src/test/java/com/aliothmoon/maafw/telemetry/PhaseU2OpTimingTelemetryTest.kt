package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.overlay.buildLiveDebugUiState
import com.aliothmoon.maafw.overlay.formatLiveDebugRoundMs
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.ui.tasks.formatSharePct
import com.aliothmoon.maafw.ui.tasks.safeShareFraction
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpExchange
import com.sun.net.httpserver.HttpServer
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ALLOWED_CATEGORIES
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SafeOpTimingMetric
import io.github.huanxin886.petitmeow.core.logging.SafeTelemetryTimingSummary
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.mockk
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.double
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import okhttp3.OkHttpClient
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.File
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.zip.GZIPInputStream
import kotlin.io.path.createTempDirectory

@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU2OpTimingTelemetryTest {

    private lateinit var tempRoot: File
    private val fakePmkKey = "pmk_0123456789abcdef0123456789abcdef"
    private val fakeDsn = "https://$fakePmkKey@telemetry.petitmeow.cn/1"
    private val fakeAnonId = "b".repeat(64)

    private class NoOpRuntime : TelemetryRuntime {
        override fun init(
            telemetry: ActiveTelemetry,
            release: String,
            appVersion: String,
            buildType: String,
            secretsProvider: () -> List<String>,
        ) = Unit

        override fun endSessionAndClose() = Unit
        override fun startTransaction(name: String, op: String): ISpan = NoOpSpan.getInstance()
        override fun setTag(key: String, value: String) = Unit
        override fun addBreadcrumb(breadcrumb: Breadcrumb) = Unit
        override fun captureEvent(event: SentryEvent): String = "ev-u2"
        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }

    private data class CapturedReq(val path: String, val rawBody: ByteArray)

    private class LoopbackServer(
        private val handler: (HttpExchange) -> Pair<Int, String> = { 202 to """{"ok":true}""" },
    ) {
        val requests = CopyOnWriteArrayList<CapturedReq>()
        private val executor = Executors.newCachedThreadPool()
        private val server: HttpServer = HttpServer.create(
            InetSocketAddress(InetAddress.getLoopbackAddress(), 0),
            0,
        ).apply {
            this.executor = this@LoopbackServer.executor
            createContext("/") { ex ->
                val raw = ex.requestBody.use { it.readBytes() }
                requests += CapturedReq(ex.requestURI.rawPath, raw)
                val (code, body) = handler(ex)
                val out = body.toByteArray(Charsets.UTF_8)
                ex.responseHeaders.add("Content-Type", "application/json; charset=utf-8")
                ex.sendResponseHeaders(code, out.size.toLong())
                ex.responseBody.use { it.write(out) }
            }
            start()
        }
        val baseUrl: String get() = "http://127.0.0.1:${server.address.port}"

        fun awaitRequests(minCount: Int, timeoutMs: Long = 4_000L): Boolean {
            val deadline = System.nanoTime() + timeoutMs * 1_000_000L
            while (requests.size < minCount && System.nanoTime() < deadline) {
                Thread.sleep(15L)
            }
            return requests.size >= minCount
        }

        fun close() {
            server.stop(0)
            executor.shutdownNow()
        }
    }

    @Before
    fun setUp() {
        tempRoot = createTempDirectory("petit-u2-test").toFile()
    }

    @After
    fun tearDown() {
        tempRoot.deleteRecursively()
    }

    private fun sampleProject(): ProjectState.Ready = ProjectState.Ready(
        definition = ProjectDefinition(
            name = "PetitMeow",
            version = "v0.3.11-beta.1",
            telemetry = TelemetryDefinition(
                dsn = fakeDsn,
                tracing = false,
                tracesSampleRate = 0.0,
                failureAttachmentsSampleRate = 0.0,
                environment = "beta",
            ),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    label = "Coastal Fishing",
                    description = null,
                    groups = listOf("periodic"),
                    optionNames = emptyList(),
                    pipelineOverride = buildJsonObject {},
                    controllers = emptyList(),
                    resources = emptyList(),
                    defaultCheck = false,
                ),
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

    private fun gunzipUtf8(bytes: ByteArray): String =
        GZIPInputStream(ByteArrayInputStream(bytes)).bufferedReader(Charsets.UTF_8).use { it.readText() }

    private fun newHttpClient(): HttpClientHelper = HttpClientHelper(
        OkHttpClient.Builder()
            .connectTimeout(2, TimeUnit.SECONDS)
            .readTimeout(2, TimeUnit.SECONDS)
            .writeTimeout(2, TimeUnit.SECONDS)
            .build(),
    )

    @Test
    fun `live metrics intercepts op timing events without polluting counters and populates live debug overlay`() {
        var now = 50_000L
        val acc = LiveRunMetricsAccumulator(clock = { now })
        acc.beginRun("run-live", startedAtMs = now)
        acc.onTaskStarted("PetitCoastalFishing", "Coastal Fishing")

        // 先写入业务计数，确认后续耗时事件绝不污染 counters
        assertTrue(acc.onAgentStdoutLine("""@@PETIT:METRIC@@ {"phase":"wait_bite","counters":{"catches":3}}"""))

        // 连续推入 12 个慢轮 + 1 个正常轮，验证慢轮环硬上限 10 且不污染 counters
        for (i in 1..13) {
            now += 100L
            val slow = i <= 12
            val line =
                """@@PETIT:METRIC@@ {"event":"round_metrics","schema_version":2,"task":"PetitCoastalFishing","domain":"fishing","round_index":$i,"round_ms":${if (slow) 2600.0 + i else 620.5},"slow_round":$slow,"ops":[{"cat":"capture","tag":"frame","n":4,"err":0,"total_ms":120.0,"excl_ms":120.0,"max_ms":38.2},{"cat":"inference","tag":"fish_det","n":3,"err":0,"total_ms":310.0,"excl_ms":310.0,"max_ms":110.0},{"cat":"ocr","tag":"ocr","n":1,"err":0,"total_ms":50.0,"excl_ms":50.0,"max_ms":50.0},{"cat":"sleep_wait","tag":"sleep","n":2,"err":0,"total_ms":40.0,"excl_ms":40.0,"max_ms":20.0}]}"""
            val parsed = parsePetitMetricLine(line)!!
            assertTrue("round_metrics must not spill numeric fields into payload.counters", parsed.counters.isEmpty())
            assertTrue(acc.onAgentStdoutLine(line))
        }

        val taskTimingLine =
            """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","domain":"fishing","rounds":13,"elapsed_ms":15200.0,"ops":[{"cat":"capture","tag":"frame","n":40,"err":0,"total_ms":420.0,"excl_ms":420.0,"avg_ms":10.5,"p50_ms":9.8,"p95_ms":18.0,"max_ms":32.0},{"cat":"inference","tag":"fish_det","n":40,"err":0,"cold":1,"ep":"XNNPACK","total_ms":620.0,"excl_ms":620.0,"avg_ms":15.5,"p50_ms":14.8,"p95_ms":21.0,"max_ms":48.2}]}"""
        val funnelLine =
            """@@PETIT:METRIC@@ {"event":"fishing_funnel_summary","schema_version":2,"task":"PetitCoastalFishing","casts":10,"catches":8,"pre_bite_escape":1,"hooked_lost":1,"empty_casts":0,"verify_rejects":0,"aim_cancels":0}"""
        assertTrue(acc.onAgentStdoutLine(taskTimingLine))
        assertTrue(acc.onAgentStdoutLine(funnelLine))

        val snap = acc.snapshot()
        assertEquals(mapOf("catches" to 3.0), snap.counters)
        assertEquals(13, snap.totalRounds)
        assertEquals(10, snap.slowRounds.size)
        assertEquals((3..12).toList(), snap.slowRounds.map { it.roundIndex })
        assertEquals(listOf("fish_det", "frame"), snap.taskOpTimings.map { it.tag })
        assertEquals(1, snap.modelTimings.size)
        assertEquals("fish_det", snap.modelTimings.single().model)
        assertEquals("XNNPACK", snap.modelTimings.single().ep)
        val funnel = snap.fishingFunnel!!
        assertEquals(10, funnel.casts)
        assertEquals(8, funnel.catches)

        // 悬浮窗 4Hz 实时面板状态：展示当前轮 #13 总耗时 + Top-3 慢操作
        val debugUi = buildLiveDebugUiState(snap, nowMs = now + 500L)
        assertEquals(13, debugUi.roundIndex)
        assertEquals(620.5, debugUi.roundMs!!, 1e-6)
        assertFalse(debugUi.slowRound)
        assertEquals(listOf("fish_det", "frame", "ocr"), debugUi.roundTopOps.map { it.tag })
        assertEquals("621ms", formatLiveDebugRoundMs(620.5))
        assertEquals("2.61s", formatLiveDebugRoundMs(2610.0))

        // 切换到下一个任务实例：清零前序任务耗时，悬浮窗自然隐藏当前轮区域
        acc.onTaskStarted("PetitAutoWoodcutting", "Woodcut")
        val afterSwitch = buildLiveDebugUiState(acc.snapshot(), nowMs = now + 1000L)
        assertNull(afterSwitch.roundIndex)
        assertTrue(afterSwitch.roundTopOps.isEmpty())
    }

    @Test
    fun `telemetry controller isolates op timing by run instance attempt and archives into diagnostics store`() =
        runTest(UnconfinedTestDispatcher()) {
            val events = MutableSharedFlow<RunnerEventEnvelope>()
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
            }
            val metrics = LiveRunMetricsAccumulator(clock = { 10_000L })
            val store = RunDiagnosticsStore(File(tempRoot, "u2-isolation"))
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { tempRoot },
                collectRunTags = { emptyMap() },
                metricsAccumulator = metrics,
                diagnosticsStoreProvider = { store },
                clock = { 10_000L },
                ioDispatcher = UnconfinedTestDispatcher(testScheduler),
            )
            controller.setup()

            val runId = "run-u2-iso"
            controller.begin(runId, mockk<RunPlan>(relaxed = true))
            suspend fun send(ev: RunnerEvent) = events.emit(RunnerEventEnvelope(runId, "Fish", ev))

            // Attempt 1：正常 round_metrics + task_timing + model_inference_summary + fishing_funnel_summary
            send(RunnerEvent.Progress("PetitCoastalFishing", 0, 2, "inst-fish", 1))
            send(
                RunnerEvent.AgentOutput(
                    listOf(
                        """@@PETIT:METRIC@@ {"event":"round_metrics","schema_version":2,"task":"PetitCoastalFishing","domain":"fishing","round_index":1,"round_ms":2800.0,"slow_round":true,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"1","metric_seq":"1","ops":[{"cat":"capture","tag":"frame","n":2,"err":0,"total_ms":100.0,"excl_ms":100.0,"max_ms":60.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","domain":"fishing","rounds":1,"elapsed_ms":2800.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"1","metric_seq":"2","ops":[{"cat":"inference","tag":"fish_det","n":5,"err":0,"cold":1,"ep":"XNNPACK","total_ms":150.0,"excl_ms":150.0,"avg_ms":30.0,"p50_ms":28.0,"p95_ms":40.0,"max_ms":45.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"fishing_funnel_summary","schema_version":2,"task":"PetitCoastalFishing","casts":4,"catches":3,"pre_bite_escape":1,"hooked_lost":0,"empty_casts":0,"verify_rejects":0,"aim_cancels":0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"1","metric_seq":"3"}""",
                    ).joinToString("\n"),
                    false,
                ),
            )
            send(RunnerEvent.TaskFinished(0, success = false, taskInstanceId = "inst-fish", taskAttempt = 1))

            // Attempt 2：注入跨 run、跨 instance、旧 attempt=1、缺/非法 metric_seq、乱序 seq 与无身份标签脏批次，必须全部拦截
            send(RunnerEvent.Progress("PetitCoastalFishing", 0, 2, "inst-fish", 2))
            send(
                RunnerEvent.AgentOutput(
                    listOf(
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"metric_run":"other-run","metric_instance":"inst-fish","metric_attempt":"2","metric_seq":"1","ops":[{"cat":"action","tag":"poison_run","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"metric_run":"$runId","metric_instance":"inst-other","metric_attempt":"2","metric_seq":"2","ops":[{"cat":"action","tag":"poison_inst","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"1","metric_seq":"3","ops":[{"cat":"action","tag":"poison_attempt","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"2","ops":[{"cat":"action","tag":"poison_missing_seq","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"2","metric_seq":"bad","ops":[{"cat":"action","tag":"poison_bad_seq","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":99,"elapsed_ms":99999.0,"ops":[{"cat":"action","tag":"poison_untagged","n":9,"total_ms":999.0,"excl_ms":999.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":6,"elapsed_ms":6000.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"2","metric_seq":"10","ops":[{"cat":"navigation","tag":"walk","n":12,"err":0,"total_ms":900.0,"excl_ms":900.0,"avg_ms":75.0,"p50_ms":70.0,"p95_ms":90.0,"max_ms":100.0}]}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":88,"elapsed_ms":88888.0,"metric_run":"$runId","metric_instance":"inst-fish","metric_attempt":"2","metric_seq":"10","ops":[{"cat":"action","tag":"poison_dup_seq","n":8,"total_ms":888.0,"excl_ms":888.0}]}""",
                    ).joinToString("\n"),
                    false,
                ),
            )
            send(RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "inst-fish", taskAttempt = 2))

            // Task 2：独立实例，验证 model_inference_summary（fishing/fish_det）与 task_timing（fishing_fish_det）真实命名融合去重
            send(RunnerEvent.Progress("PetitAutoWoodcutting", 1, 2, "inst-wood", 1))
            send(
                RunnerEvent.AgentOutput(
                    listOf(
                        """@@PETIT:METRIC@@ {"event":"model_inference_summary","task":"PetitAutoWoodcutting","action":"PetitAutoWoodcutting","model":"wood/chop_tile_seg","calls":20,"errors":0,"cold_calls":1,"total_ms":84.0,"avg_ms":4.2,"p50_ms":4.0,"p95_ms":6.1,"min_ms":3.2,"max_ms":6.8}""",
                        """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitAutoWoodcutting","action":"PetitAutoWoodcutting","rounds":4,"elapsed_ms":1200.0,"metric_run":"$runId","metric_instance":"inst-wood","metric_attempt":"1","metric_seq":"1","ops":[{"cat":"inference","tag":"wood_chop_tile_seg","n":20,"err":0,"cold":1,"ep":"nnapi","total_ms":84.0,"excl_ms":84.0,"avg_ms":4.2,"p50_ms":4.0,"p95_ms":6.1,"max_ms":6.8}]}""",
                    ).joinToString("\n"),
                    false,
                ),
            )
            send(RunnerEvent.TaskFinished(1, success = true, taskInstanceId = "inst-wood", taskAttempt = 1))
            send(RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList())))
            advanceUntilIdle()

            val report = store.loadReport(runId)
            assertNotNull(report)
            assertEquals(3, report!!.tasks.size)

            val attempt1 = report.tasks[0]
            assertEquals(1, attempt1.taskAttempt)
            assertEquals(1, attempt1.totalRounds)
            assertEquals(1, attempt1.slowRounds.size)
            assertEquals(listOf("fish_det"), attempt1.opTimings.map { it.tag })
            assertEquals(listOf("fish_det"), attempt1.modelTimings.map { it.model })
            assertEquals(4, attempt1.fishingFunnel!!.casts)
            assertTrue("op timing events must never pollute task counters", attempt1.counters.isEmpty())

            val attempt2 = report.tasks[1]
            assertEquals(2, attempt2.taskAttempt)
            assertEquals(6, attempt2.totalRounds)
            assertTrue(attempt2.slowRounds.isEmpty())
            assertEquals(listOf("walk"), attempt2.opTimings.map { it.tag })
            assertTrue(attempt2.modelTimings.isEmpty())
            assertNull(attempt2.fishingFunnel)

            val woodTask = report.tasks[2]
            assertEquals("PetitAutoWoodcutting", woodTask.taskId)
            assertEquals("Normalized model tag must fuse into single readable model bucket", 1, woodTask.modelTimings.size)
            assertEquals("wood/chop_tile_seg", woodTask.modelTimings.single().model)
            assertEquals(20L, woodTask.modelTimings.single().calls)
            assertEquals("nnapi", woodTask.modelTimings.single().ep)
        }

    @Test
    fun `diagnostics store handles legacy report json, authoritative reconcile, and redacted timing tables`() {
        val store = RunDiagnosticsStore(File(tempRoot, "u2-store"))

        // 1. 旧版 report.json（无任何 U2 新字段）必须 100% 兼容反序列化
        val legacyDir = File(tempRoot, "u2-store/legacy-run").apply { mkdirs() }
        File(legacyDir, "report.json").writeText(
            """
            {
              "run_id": "legacy-run",
              "started_at_ms": 1700000000000,
              "duration_ms": 3000,
              "outcome": "ok",
              "tasks": [
                {"task_id": "PetitCoastalFishing", "status": "ok", "duration_ms": 3000, "step_count": 5}
              ]
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )
        val legacy = store.loadReport("legacy-run")
        assertNotNull(legacy)
        assertTrue(legacy!!.tasks.single().opTimings.isEmpty())
        assertTrue(legacy.tasks.single().modelTimings.isEmpty())
        assertTrue(legacy.tasks.single().slowRounds.isEmpty())
        assertNull(legacy.tasks.single().fishingFunnel)
        assertEquals(0, legacy.tasks.single().totalRounds)

        // 2. 新版字段持久化 + 权威快照对账保留 + 纯文本剖析表导出与脱敏
        val report = RunDiagnosticReport(
            runId = "new-u2-run",
            startedAtMs = 1700000001000L,
            durationMs = 8000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            tasks = listOf(
                RunTaskDiagnostic(
                    taskId = "PetitCoastalFishing",
                    taskInstanceId = "inst-1",
                    taskAttempt = 1,
                    label = "Coastal Fishing",
                    group = "periodic",
                    status = RunTaskDiagnostic.STATUS_OK,
                    durationMs = 8000L,
                    stepCount = 12,
                    opTimings = listOf(
                        OpTimingEntry(
                            cat = "inference",
                            tag = "fish_det",
                            count = 40,
                            errors = 0,
                            coldCalls = 1,
                            ep = "XNNPACK",
                            totalMs = 620.0,
                            exclMs = 620.0,
                            avgMs = 15.5,
                            p50Ms = 14.8,
                            p95Ms = 21.0,
                            maxMs = 48.2,
                        ),
                        OpTimingEntry(
                            cat = "capture",
                            tag = "frame",
                            count = 40,
                            errors = 0,
                            totalMs = 380.0,
                            exclMs = 380.0,
                            avgMs = 9.5,
                            p50Ms = 9.0,
                            p95Ms = 14.0,
                            maxMs = 22.0,
                        ),
                    ),
                    modelTimings = listOf(
                        ModelTimingSummary(
                            task = "PetitCoastalFishing",
                            action = "PetitFishLoop",
                            model = "fish_det",
                            calls = 40,
                            errors = 0,
                            coldCalls = 1,
                            avgMs = 15.5,
                            p50Ms = 14.8,
                            p95Ms = 21.0,
                            minMs = 10.0,
                            maxMs = 48.2,
                            totalMs = 620.0,
                            ep = "XNNPACK",
                            fallbackReason = "uid=12345678",
                        ),
                    ),
                    slowRounds = listOf(
                        RoundTimingSnapshot(
                            task = "PetitCoastalFishing",
                            domain = "fishing",
                            roundIndex = 4,
                            roundMs = 3100.0,
                            slowRound = true,
                            ops = listOf(OpTimingEntry(cat = "inference", tag = "fish_det", count = 4, totalMs = 240.0, exclMs = 240.0)),
                        ),
                    ),
                    fishingFunnel = FishingFunnelSummary(task = "PetitCoastalFishing", casts = 10, catches = 8, preBiteEscape = 1, hookedLost = 1),
                    totalRounds = 12,
                ),
            ),
        )
        store.saveReport(report)
        val reloaded = store.loadReport("new-u2-run")!!
        assertEquals(2, reloaded.tasks.single().opTimings.size)
        assertEquals(1, reloaded.tasks.single().modelTimings.size)
        assertEquals(1, reloaded.tasks.single().slowRounds.size)
        assertEquals(12, reloaded.tasks.single().totalRounds)
        assertEquals(8, reloaded.tasks.single().fishingFunnel!!.catches)

        // 权威快照对账不得丢弃 5 个新字段
        val progress = RunProgressAggregator(appSessionId = "app-u2", clock = { 1700000009000L })
        progress.beginRun(
            executionId = "new-u2-run",
            attemptId = "att-u2",
            plannedTasks = listOf(PlannedTaskSpec("inst-1", "PetitCoastalFishing", "Coastal Fishing")),
        )
        progress.onTaskStarted("new-u2-run", "inst-1", taskAttempt = 1)
        progress.onTaskSettled("new-u2-run", "inst-1", 1, TaskLifecycleStatus.SUCCEEDED, eventId = "ev-ok")
        val authSnap: AuthoritativeRunSnapshot = progress.endRun("new-u2-run", SessionOutcome.COMPLETED)
        val reconciled = reloaded.reconciledWithAuthoritativeSnapshot(authSnap)
        val rTask = reconciled.tasks.single()
        assertEquals(2, rTask.opTimings.size)
        assertEquals(1, rTask.modelTimings.size)
        assertEquals(1, rTask.slowRounds.size)
        assertEquals(12, rTask.totalRounds)
        assertEquals(10, rTask.fishingFunnel!!.casts)

        // 脱敏文本导出验证：包含操作耗时剖析表（占比+count/avg/p50/p95/max）、慢轮、模型分桶表与钓鱼漏斗，且脱敏 UID
        val text = RunDiagnosticsStore.formatRedactedTextSummary(reconciled)
        assertTrue(text.contains("rounds: total=12 slow=1"))
        assertTrue(text.contains("op_timings (by excl_ms share):"))
        assertTrue(text.contains("inference/fish_det: excl=620.0ms (62.0%) count=40 err=0 avg=15.50ms p50=14.80ms p95=21.00ms max=48.20ms ep=XNNPACK"))
        assertTrue(text.contains("slow_rounds (1):"))
        assertTrue(text.contains("model_timings:"))
        assertTrue(text.contains("fish_det [PetitFishLoop]: calls=40 err=0 cold=1 total=620.0ms avg=15.50ms p50=14.80ms p95=21.00ms max=48.20ms ep=XNNPACK"))
        assertTrue(text.contains("fishing_funnel: casts=10 catches=8 pre_bite_escape=1 hooked_lost=1"))
        assertFalse("Exported diagnostics text must redact UID", text.contains("12345678"))
    }

    @Test
    fun `runs telemetry reporter stays silent when disabled and emits allowlisted timing summary when opted in`() =
        runBlocking {
            val server = LoopbackServer()
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            val anonCalls = AtomicInteger(0)
            try {
                val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
                val settings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = false
                }
                val controller = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(sampleProject()),
                    settings = settings,
                    runnerEvents = events,
                    scope = scope,
                    secrets = { listOf("super_secret_token") },
                    runtime = NoOpRuntime(),
                    logSources = { emptyList() },
                    crashDir = { tempRoot },
                    collectRunTags = { emptyMap() },
                    buildProjectVersion = "0.3.11-beta.1",
                    clientAppVersion = "0.3.11-beta.1",
                    clientBuildType = "release",
                    metricsAccumulator = LiveRunMetricsAccumulator(clock = { 100_000L }),
                    clock = { 100_000L },
                    ioDispatcher = Dispatchers.IO,
                    httpClient = newHttpClient(),
                    backendProvider = { RemoteBackend.SHIZUKU },
                    anonIdProvider = {
                        anonCalls.incrementAndGet()
                        fakeAnonId
                    },
                    ingestBaseUrlOverride = server.baseUrl,
                    runsRetryDelayMs = 10L,
                )
                controller.setup()
                Thread.sleep(60L)

                // 1. 默认关闭：即使产生完整耗时事件也绝不外发、不读 anonId
                events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.Progress("PetitCoastalFishing", 0, 1, "i-off", 1)))
                events.emit(
                    RunnerEventEnvelope(
                        "run-off",
                        "Fish",
                        RunnerEvent.AgentOutput(
                            """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":5,"elapsed_ms":4000.0,"metric_run":"run-off","metric_instance":"i-off","metric_attempt":"1","metric_seq":"1","ops":[{"cat":"capture","tag":"frame","n":10,"total_ms":100.0,"excl_ms":100.0}]}""",
                            false,
                        ),
                    ),
                )
                events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i-off", taskAttempt = 1)))
                events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
                Thread.sleep(150L)
                assertEquals(0, server.requests.size)
                assertEquals(0, anonCalls.get())

                // 2. 显式开启遥测：附带严格白名单 timing_summary（剥离非法 cat 与带 PII/路径/密钥的 tag）
                settings.telemetryEnabled.value = true
                val deadline = System.nanoTime() + 3_000_000_000L
                while (controller.currentActive() == null && System.nanoTime() < deadline) {
                    Thread.sleep(15L)
                }
                assertNotNull(controller.currentActive())

                events.emit(RunnerEventEnvelope("run-on", "Fish", RunnerEvent.Progress("PetitCoastalFishing", 0, 1, "i-on", 1)))
                events.emit(
                    RunnerEventEnvelope(
                        "run-on",
                        "Fish",
                        RunnerEvent.AgentOutput(
                            listOf(
                                """@@PETIT:METRIC@@ {"event":"round_metrics","schema_version":2,"task":"PetitCoastalFishing","round_index":1,"round_ms":3200.0,"slow_round":true,"metric_run":"run-on","metric_instance":"i-on","metric_attempt":"1","metric_seq":"1","ops":[{"cat":"capture","tag":"frame","n":2,"total_ms":80.0,"excl_ms":80.0}]}""",
                                """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","rounds":3,"elapsed_ms":5100.0,"metric_run":"run-on","metric_instance":"i-on","metric_attempt":"1","metric_seq":"2","ops":[{"cat":"inference","tag":"fish_det","n":12,"err":0,"cold":1,"ep":"XNNPACK","total_ms":240.0,"excl_ms":240.0,"avg_ms":20.0,"p95_ms":30.0,"max_ms":35.0},{"cat":"HACK_CAT","tag":"/data/local/tmp/uid_12345678","n":1,"total_ms":90.0,"excl_ms":90.0},{"cat":"ocr","tag":"super_secret_token","n":1,"total_ms":50.0,"excl_ms":50.0}]}""",
                                """@@PETIT:METRIC@@ {"event":"fishing_funnel_summary","schema_version":2,"task":"uid=12345678","casts":6,"catches":5,"pre_bite_escape":1,"hooked_lost":0,"empty_casts":0,"verify_rejects":0,"aim_cancels":0,"metric_run":"run-on","metric_instance":"i-on","metric_attempt":"1","metric_seq":"3"}""",
                            ).joinToString("\n"),
                            false,
                        ),
                    ),
                )
                events.emit(RunnerEventEnvelope("run-on", "Fish", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i-on", taskAttempt = 1)))
                events.emit(RunnerEventEnvelope("run-on", "Fish", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))

                assertTrue("Expected telemetry ingest request", server.awaitRequests(1))
                val bodyText = gunzipUtf8(server.requests.single().rawBody)
                val payload = Json.parseToJsonElement(bodyText).jsonObject
                val runObj = payload["runs"]!!.jsonArray.single().jsonObject
                val timing = runObj["timing_summary"]!!.jsonObject
                assertEquals(2, timing["schema_version"]!!.jsonPrimitive.int)
                assertEquals(3, timing["rounds"]!!.jsonPrimitive.int)
                assertEquals(1, timing["slow_rounds"]!!.jsonPrimitive.int)
                assertEquals(5100.0, timing["elapsed_ms"]!!.jsonPrimitive.double, 1e-6)

                val topOps = timing["top_ops"]!!.jsonArray
                assertEquals(3, topOps.size)
                assertEquals("inference", topOps[0].jsonObject["cat"]!!.jsonPrimitive.content)
                assertEquals("fish_det", topOps[0].jsonObject["tag"]!!.jsonPrimitive.content)
                assertEquals("other", topOps[1].jsonObject["cat"]!!.jsonPrimitive.content)
                assertEquals("other", topOps[1].jsonObject["tag"]!!.jsonPrimitive.content)
                assertEquals("ocr", topOps[2].jsonObject["cat"]!!.jsonPrimitive.content)
                assertEquals("other", topOps[2].jsonObject["tag"]!!.jsonPrimitive.content)

                val funnel = timing["fishing_funnel"]!!.jsonObject
                assertEquals(6, funnel["casts"]!!.jsonPrimitive.int)
                assertEquals(5, funnel["catches"]!!.jsonPrimitive.int)
                assertFalse("Outbound payload must not leak paths or UIDs", bodyText.contains("/data/local/tmp"))
                assertFalse("Outbound payload must not leak UID", bodyText.contains("12345678"))
                assertFalse("Outbound payload must not leak dynamic secret", bodyText.contains("super_secret_token"))

                // 3. 直接校验 RunsTelemetryReporter.sanitizeTimingSummary 守卫
                val scrubbed = RunsTelemetryReporter.sanitizeTimingSummary(
                    SafeTelemetryTimingSummary(
                        rounds = 2,
                        topOps = listOf(
                            SafeOpTimingMetric(cat = "unknown", tag = "C:\\secret\\ocr.txt", count = 1, exclMs = 10.0),
                        ),
                    ),
                )
                assertTrue(scrubbed.topOps.all { it.cat in OP_TIMING_ALLOWED_CATEGORIES })
                assertEquals("other", scrubbed.topOps.single().cat)
                assertEquals("other", scrubbed.topOps.single().tag)
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `timing ui helpers guard non-finite percentages and empty fishing funnel`() {
        assertEquals(0f, safeShareFraction(Double.NaN, 100.0), 1e-6f)
        assertEquals(0f, safeShareFraction(Double.POSITIVE_INFINITY, Double.POSITIVE_INFINITY), 1e-6f)
        assertEquals(0f, safeShareFraction(-5.0, 100.0), 1e-6f)
        assertEquals(0.25f, safeShareFraction(25.0, 100.0), 1e-6f)
        assertEquals("0%", formatSharePct(Float.NaN))
        assertEquals("0%", formatSharePct(Float.POSITIVE_INFINITY))
        assertEquals("0%", formatSharePct(Float.NEGATIVE_INFINITY))
        assertEquals("42%", formatSharePct(0.42f))
        assertFalse(FishingFunnelSummary(task = "PetitCoastalFishing").hasAnyEvent)
        assertTrue(FishingFunnelSummary(task = "PetitCoastalFishing", casts = 1).hasAnyEvent)
    }
}
