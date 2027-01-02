package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.DisplayFrameHealthInfo
import com.aliothmoon.maafw.runner.DisplayRequestedSpec
import com.aliothmoon.maafw.runner.DisplayResolution
import com.aliothmoon.maafw.runner.DisplaySizeInfo
import com.aliothmoon.maafw.runner.DisplayTouchMappingInfo
import com.aliothmoon.maafw.runner.DisplayWindowInfo
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.InputRecoveryDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsStore
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpExchange
import com.sun.net.httpserver.HttpServer
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.double
import kotlinx.serialization.json.float
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.File
import java.net.InetAddress
import java.net.InetSocketAddress
import java.time.ZoneId
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.zip.GZIPInputStream
import kotlin.io.path.createTempDirectory

class RunsTelemetryReporterTest {

    private val fakePmkKey = "pmk_0123456789abcdef0123456789abcdef"
    private val fakeDsn = "https://$fakePmkKey@telemetry.petitmeow.cn/1"
    private val fakeAnonId = "a".repeat(64)

    private data class CapturedRequest(
        val method: String,
        val path: String,
        val headers: Map<String, String>,
        val rawBody: ByteArray,
    )

    private class LoopbackServer(
        private val handler: (HttpExchange, CapturedRequest) -> Pair<Int, String>,
    ) {
        val requests = CopyOnWriteArrayList<CapturedRequest>()
        private val executor = Executors.newCachedThreadPool()
        private val server: HttpServer = HttpServer.create(
            InetSocketAddress(InetAddress.getLoopbackAddress(), 0),
            0,
        ).apply {
            this.executor = this@LoopbackServer.executor
            createContext("/") { exchange ->
                val rawBody = exchange.requestBody.use { it.readBytes() }
                val headers = exchange.requestHeaders.entries.associate { (k, v) ->
                    k.lowercase() to v.joinToString(",")
                }
                val captured = CapturedRequest(
                    method = exchange.requestMethod,
                    path = exchange.requestURI.rawPath,
                    headers = headers,
                    rawBody = rawBody,
                )
                requests += captured
                val (status, respBody) = handler(exchange, captured)
                val outBytes = respBody.toByteArray(Charsets.UTF_8)
                exchange.responseHeaders.add("Content-Type", "application/json; charset=utf-8")
                exchange.sendResponseHeaders(status, outBytes.size.toLong())
                exchange.responseBody.use { it.write(outBytes) }
            }
            start()
        }

        val baseUrl: String get() = "http://127.0.0.1:${server.address.port}"

        fun awaitRequests(minCount: Int, timeoutMs: Long = 5_000L): Boolean {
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
        override fun captureEvent(event: SentryEvent): String = "ev-1"
        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }

    private fun newHttpClient(): HttpClientHelper = HttpClientHelper(
        OkHttpClient.Builder()
            .connectTimeout(2, TimeUnit.SECONDS)
            .readTimeout(2, TimeUnit.SECONDS)
            .writeTimeout(2, TimeUnit.SECONDS)
            .build(),
    )

    private fun gunzipUtf8(bytes: ByteArray): String =
        GZIPInputStream(ByteArrayInputStream(bytes)).bufferedReader(Charsets.UTF_8).use { it.readText() }

    private fun sampleProject(dsn: String = fakeDsn): ProjectState.Ready =
        ProjectState.Ready(
            definition = ProjectDefinition(
                name = "PetitMeow",
                version = "v0.3.7-beta.3",
                telemetry = TelemetryDefinition(
                    dsn = dsn,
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

    private fun awaitCondition(timeoutMs: Long = 3_000L, predicate: () -> Boolean): Boolean {
        val deadline = System.nanoTime() + timeoutMs * 1_000_000L
        while (!predicate() && System.nanoTime() < deadline) {
            Thread.sleep(15L)
        }
        return predicate()
    }

    @Test
    fun `disabled telemetry sends zero requests and never invokes TelemetryUserId`() = runBlocking {
        val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val anonCalls = AtomicInteger(0)
        try {
            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = false
                telemetryAttachScreenshots.value = false
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = scope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { File("nonexistent") },
                collectRunTags = { emptyMap() },
                buildProjectVersion = "0.3.7-beta.3",
                clientAppVersion = "0.3.7-beta.3",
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
            Thread.sleep(80L)

            events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.Progress("PetitCoastalFishing", 0, 1)))
            events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.TaskFinished(0, success = true)))
            events.emit(RunnerEventEnvelope("run-off", "Fish", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
            val imgOk = controller.enqueueOptimizeImage(
                OptimizeImageItem(
                    runId = "run-off",
                    category = "fishing",
                    stage = "bite",
                    tag = "bite_1",
                    imageBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0x01),
                ),
            )
            Thread.sleep(150L)

            assertFalse(imgOk)
            assertEquals("Zero network requests when telemetry is off", 0, server.requests.size)
            assertEquals("Zero TelemetryUserId reads when telemetry is off", 0, anonCalls.get())
            assertEquals(0, controller.pendingRunsCount())
            assertEquals(0, controller.pendingOptimizeImagesCount())
        } finally {
            scope.cancel()
            server.close()
        }
    }

    @Test
    fun `enabled telemetry posts gzipped schema v1 runs with fishing rollover merge and all four outcomes`() = runBlocking {
        val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val tempDir = createTempDirectory("runs-telemetry-fish").toFile()
        var nowMs = 1_797_292_800_000L
        try {
            // 构造跨 06:00 切片的 FishingStatsStore（测试 queryRunSessions 合并能力）
            val fishStore = FishingStatsStore(
                storageDir = tempDir,
                clock = { nowMs },
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            val slice1Start = nowMs
            fishStore.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_START,
                    extras = mapOf("session_id" to "fish-sess-1", "mode" to "coastal"),
                ),
            )
            fishStore.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_CATCH,
                    counters = mapOf(
                        "casts" to 10.0,
                        "catches" to 8.0,
                        "eats" to 1.0,
                        "escaped" to 1.0,
                        "timeouts" to 1.0,
                        "red_events" to 1.0,
                        "duration_s" to 120.0,
                    ),
                    extras = mapOf(
                        "session_id" to "fish-sess-1",
                        "mode" to "coastal",
                        "fish_name" to "GoldSnapper",
                        "toast_rarity" to "gold",
                        "is_radiant" to "true",
                        "is_gold_shadow" to "true",
                        "is_new" to "true",
                    ),
                ),
            )
            nowMs += 60_000L
            fishStore.onMetric(
                ParsedMetricPayload(
                    phase = FishingStatsStore.PHASE_SESSION_END,
                    counters = mapOf(
                        "casts" to 20.0,
                        "catches" to 16.0,
                        "eats" to 2.0,
                        "escaped" to 3.0,
                        "timeouts" to 1.0,
                        "red_events" to 1.0,
                        "duration_s" to 180.0,
                    ),
                    extras = mapOf(
                        "session_id" to "fish-sess-1",
                        "mode" to "coastal",
                        "status" to "completed",
                    ),
                ),
            )
            // 验证跨 06:00 切片按 parentSessionId 合并逻辑
            val merged = com.aliothmoon.maafw.stats.FishingStatsAggregator.sessionsInWindow(
                sessions = listOf(
                    FishingSessionRecord(
                        sessionId = "raw-x#s0",
                        parentSessionId = "raw-x",
                        dayKey = "2026-12-14",
                        mode = "coastal",
                        startedAtMs = 1_000L,
                        updatedAtMs = 2_000L,
                        endedAtMs = 2_000L,
                        durationSecs = 100L,
                        casts = 10,
                        catches = 8,
                        goldRarityCatches = 2,
                        purpleRarityCatches = 3,
                        normalRarityCatches = 3,
                        rolloverSplit = true,
                    ),
                    FishingSessionRecord(
                        sessionId = "raw-x#s1",
                        parentSessionId = "raw-x",
                        dayKey = "2026-12-15",
                        mode = "coastal",
                        startedAtMs = 2_001L,
                        updatedAtMs = 3_000L,
                        endedAtMs = 3_000L,
                        durationSecs = 50L,
                        casts = 5,
                        catches = 4,
                        goldRarityCatches = 1,
                        purpleRarityCatches = 1,
                        normalRarityCatches = 2,
                        rolloverSplit = false,
                    ),
                ),
                windowStartMs = 1_000L,
                windowEndMs = 3_000L,
            )
            assertEquals(1, merged.size)
            assertEquals(150L, merged.single().durationSecs)
            assertEquals(12, merged.single().catches)
            assertEquals(3, merged.single().goldRarityCatches)

            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 64)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
                runMode.value = RunMode.BACKGROUND
                updateChannel.value = UpdateChannel.BETA
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = scope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { tempDir },
                collectRunTags = { mapOf("resolution" to "1280x720") },
                buildProjectVersion = "0.3.7-beta.3",
                clientAppVersion = "0.3.7-beta.3",
                clientBuildType = "release",
                metricsAccumulator = LiveRunMetricsAccumulator(clock = { nowMs }),
                clock = { nowMs },
                ioDispatcher = Dispatchers.IO,
                httpClient = newHttpClient(),
                backendProvider = { RemoteBackend.SHIZUKU },
                anonIdProvider = { fakeAnonId },
                hardwareMetaProvider = {
                    TelemetryHardware.HardwareMeta(
                        soc = "SM8650",
                        cpuCores = 8,
                        memoryTotalMb = 16384L,
                        osApi = 35,
                        osVersion = "15",
                        abi = "arm64-v8a",
                        supportedAbis = "arm64-v8a",
                        deviceModel = "TestDevice",
                    )
                },
                fishingSessionsProvider = { start, end -> fishStore.queryRunSessions(start, end) },
                ingestBaseUrlOverride = server.baseUrl,
                runsRetryDelayMs = 10L,
            )
            controller.setup()
            assertTrue(awaitCondition { controller.currentActive() != null })

            // 1) completed（钓鱼任务，验证 fishing 字段 + display_mode = virtual）
            nowMs = slice1Start
            events.emit(RunnerEventEnvelope("exec-1", "Coastal", RunnerEvent.Progress("PetitCoastalFishing", 0, 2, "i0", 1)))
            events.emit(
                RunnerEventEnvelope(
                    "exec-1",
                    "Coastal",
                    RunnerEvent.AgentOutput(
                        """@@PETIT:METRIC@@ {"task":"PetitCoastalFishing","metric_run":"exec-1","metric_instance":"i0","metric_attempt":"1","metric_seq":"1","fps":14.0}""",
                        false,
                    ),
                ),
            )
            events.emit(
                RunnerEventEnvelope(
                    "exec-1",
                    "Coastal",
                    RunnerEvent.Callback(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"task_id":1,"node_id":1,"name":"Cast"}"""),
                ),
            )
            nowMs = slice1Start + 60_000L
            events.emit(RunnerEventEnvelope("exec-1", "Coastal", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i0", taskAttempt = 1)))

            // 2) failed（任务 1 attempt=2，验证独立 step_count 与 run_id = exec-1#1#a2）
            events.emit(RunnerEventEnvelope("exec-1", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 1, 2, "i1", 2)))
            events.emit(
                RunnerEventEnvelope(
                    "exec-1",
                    "Wood",
                    RunnerEvent.Callback(MaaMsg.NODE_PIPELINE_NODE_FAILED, """{"task_id":2,"node_id":2,"name":"FindTree"}"""),
                ),
            )
            events.emit(RunnerEventEnvelope("exec-1", "Wood", RunnerEvent.TaskFinished(1, success = false, taskInstanceId = "i1", taskAttempt = 2)))
            events.emit(RunnerEventEnvelope("exec-1", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.CompletedWithFailures(emptyList()))))

            // 3) stopped（用户主动取消）
            events.emit(RunnerEventEnvelope("exec-2", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1, "i2", 1)))
            events.emit(RunnerEventEnvelope("exec-2", "Wood", RunnerEvent.TaskFinished(0, success = false, cancelled = true, taskInstanceId = "i2", taskAttempt = 1)))
            events.emit(RunnerEventEnvelope("exec-2", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.Cancelled(emptyList()))))

            // 4) interrupted（残留任务因 WATCHDOG 异常中断）
            events.emit(RunnerEventEnvelope("exec-3", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1, "i3", 1)))
            events.emit(
                RunnerEventEnvelope(
                    "exec-3",
                    "Wood",
                    RunnerEvent.ExecutionFinished(
                        ExecutionResult.Cancelled(
                            taskResults = emptyList(),
                            errorCode = "WATCHDOG",
                            stopOrigin = StopOrigin.WATCHDOG,
                        ),
                    ),
                ),
            )

            assertTrue(
                "Expected all 4 run items delivered",
                awaitCondition(timeoutMs = 5_000L) {
                    val count = server.requests.sumOf { req ->
                        val body = Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject
                        body["runs"]!!.jsonArray.size
                    }
                    count >= 4
                },
            )

            val allRuns = mutableListOf<JsonObject>()
            for (req in server.requests) {
                assertEquals("POST", req.method)
                assertEquals("/ingest/v1/runs", req.path)
                assertEquals(fakePmkKey, req.headers["x-ingest-key"])
                assertEquals("gzip", req.headers["content-encoding"])
                assertTrue(req.headers["content-type"].orEmpty().startsWith("application/json"))

                val payload = Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject
                assertEquals(1, payload["schema_version"]!!.jsonPrimitive.int)
                val client = payload["client"]!!.jsonObject
                assertEquals(fakeAnonId, client["anon_id"]!!.jsonPrimitive.content)
                assertEquals("v0.3.7-beta.3", client["app_version"]!!.jsonPrimitive.content)
                assertEquals("release", client["build_type"]!!.jsonPrimitive.content)
                assertEquals("beta", client["channel"]!!.jsonPrimitive.content)
                assertEquals(35, client["os_api"]!!.jsonPrimitive.int)
                assertEquals("15", client["os_version"]!!.jsonPrimitive.content)
                assertEquals("arm64-v8a", client["abi"]!!.jsonPrimitive.content)
                assertEquals("TestDevice", client["device_model"]!!.jsonPrimitive.content)
                assertEquals("SM8650", client["soc"]!!.jsonPrimitive.content)
                assertEquals(8, client["cpu_cores"]!!.jsonPrimitive.int)
                assertEquals(16384L, client["memory_total_mb"]!!.jsonPrimitive.long)

                payload["runs"]!!.jsonArray.forEach { allRuns += it.jsonObject }
            }

            val byId = allRuns.associateBy { it["run_id"]!!.jsonPrimitive.content }
            val rCompleted = byId["exec-1#0"]!!
            assertEquals("PetitCoastalFishing", rCompleted["task"]!!.jsonPrimitive.content)
            assertEquals("periodic", rCompleted["task_group"]!!.jsonPrimitive.content)
            assertEquals("", rCompleted["preset"]!!.jsonPrimitive.content)
            assertEquals("completed", rCompleted["outcome"]!!.jsonPrimitive.content)
            assertEquals("normal", rCompleted["stop_reason"]!!.jsonPrimitive.content)
            assertEquals(1, rCompleted["step_count"]!!.jsonPrimitive.int)
            assertEquals("shizuku", rCompleted["backend"]!!.jsonPrimitive.content)
            assertEquals("virtual", rCompleted["display_mode"]!!.jsonPrimitive.content)
            assertEquals(14.0, rCompleted["fps_avg"]!!.jsonPrimitive.double, 1e-6)
            assertEquals(1, rCompleted["fps_samples"]!!.jsonPrimitive.int)
            val fishing = rCompleted["fishing"]!!.jsonObject
            assertEquals("coastal", fishing["mode"]!!.jsonPrimitive.content)
            assertEquals(180L, fishing["duration_secs"]!!.jsonPrimitive.long)
            assertEquals(20, fishing["casts"]!!.jsonPrimitive.int)
            assertEquals(16, fishing["catches"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["gold_catches"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["radiant_catches"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["gold_shadow_catches"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["new_catches"]!!.jsonPrimitive.int)
            assertEquals(2, fishing["eats"]!!.jsonPrimitive.int)
            assertEquals(3, fishing["escaped"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["timeouts"]!!.jsonPrimitive.int)
            assertEquals(1, fishing["red_events"]!!.jsonPrimitive.int)
            assertFalse("fishing payload must never include fishCounts", fishing.containsKey("fishCounts"))
            assertFalse("fishing payload must never include fish_counts", fishing.containsKey("fish_counts"))

            val rFailed = byId["exec-1#1#a2"]!!
            assertEquals("failed", rFailed["outcome"]!!.jsonPrimitive.content)
            assertEquals("mapping", rFailed["task_group"]!!.jsonPrimitive.content)
            assertEquals("FindTree", rFailed["failed_node"]!!.jsonPrimitive.content)
            assertEquals("recognition", rFailed["failure_stage"]!!.jsonPrimitive.content)
            assertEquals("NODE_RECO_TIMEOUT", rFailed["error_code"]!!.jsonPrimitive.content)
            assertEquals(0, rFailed["step_count"]!!.jsonPrimitive.int)
            assertEquals("null", rFailed["fishing"].toString())

            val rStopped = byId["exec-2#0"]!!
            assertEquals("stopped", rStopped["outcome"]!!.jsonPrimitive.content)
            assertEquals("user_cancel", rStopped["stop_reason"]!!.jsonPrimitive.content)

            val rInterrupted = byId["exec-3#0"]!!
            assertEquals("interrupted", rInterrupted["outcome"]!!.jsonPrimitive.content)
            assertEquals("watchdog", rInterrupted["stop_reason"]!!.jsonPrimitive.content)
        } finally {
            scope.cancel()
            server.close()
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun `channel 3 single-image optimize-images stream requires dual opt-in and sends exact headers`() = runBlocking {
        val statusToReturn = AtomicInteger(202)
        val server = LoopbackServer { _, _ -> statusToReturn.get() to """{"ok":true,"sample_id":1,"sha256":"abc","duplicate":false,"category":"fishing"}""" }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val tempDir = createTempDirectory("opt-img-stream-test").toFile()
        val anonCalls = AtomicInteger(0)
        try {
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
                telemetryAttachScreenshots.value = false
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = MutableSharedFlow(),
                scope = scope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { tempDir },
                collectRunTags = { emptyMap() },
                ioDispatcher = Dispatchers.IO,
                httpClient = newHttpClient(),
                anonIdProvider = {
                    anonCalls.incrementAndGet()
                    fakeAnonId
                },
                ingestBaseUrlOverride = server.baseUrl,
                optimizeMinSendIntervalMs = 0L,
                optimizeRetryDelayMs = 10L,
            )
            controller.setup()
            assertTrue(awaitCondition { controller.currentActive() != null })

            val sampleImage = OptimizeImageItem(
                runId = "stream-run-1",
                category = "fishing",
                stage = "hooked",
                tag = "bite_1",
                contentType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                imageBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0x01, 0x02, 0x03),
            )

            // 仅主开关开启、二级优化开关关闭 -> 拒绝入队直传，不读 anonId
            assertFalse(controller.enqueueOptimizeImage(sampleImage))
            assertEquals(0, server.requests.size)
            assertEquals(0, anonCalls.get())

            // 双开关均开启 -> 逐帧直传 POST /ingest/v1/optimize-images
            settings.setTelemetryAttachScreenshots(true)
            assertTrue(awaitCondition { controller.currentActive()?.attachMaskedScreenshot == true })

            assertTrue(controller.enqueueOptimizeImage(sampleImage))
            assertTrue(server.awaitRequests(1))
            val req = server.requests.single()
            assertEquals("POST", req.method)
            assertEquals("/ingest/v1/optimize-images", req.path)
            assertEquals(fakePmkKey, req.headers["x-ingest-key"])
            assertEquals("true", req.headers["x-uid-masked"])
            assertEquals("fishing", req.headers["x-sample-category"])
            assertEquals("image/jpeg", req.headers["content-type"])
            assertEquals("stream-run-1", req.headers["x-run-id"])
            assertEquals("hooked", req.headers["x-sample-stage"])
            assertEquals("bite_1", req.headers["x-sample-tag"])
            assertEquals(fakeAnonId, req.headers["x-client-anon-id"])
            assertTrue(req.headers["x-app-version"].orEmpty().isNotBlank())
            assertTrue(sampleImage.imageBytes.contentEquals(req.rawBody))

            // 服务端拒收 401 -> 静默丢弃不重试，不抛异常
            server.requests.clear()
            statusToReturn.set(401)
            val secondImage = sampleImage.copy(
                tag = "bite_2",
                imageBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0x04, 0x05, 0x06),
                sha256 = "",
            )
            assertTrue(controller.enqueueOptimizeImage(secondImage))
            assertTrue(server.awaitRequests(1))
            Thread.sleep(80L)
            assertEquals("401 must not retry", 1, server.requests.size)

            // 关闭二级开关后立即拒绝入队并清空状态
            settings.setTelemetryAttachScreenshots(false)
            assertTrue(awaitCondition { controller.currentActive()?.attachMaskedScreenshot == false })
            assertEquals(0, controller.pendingOptimizeImagesCount())
            assertFalse(controller.enqueueOptimizeImage(secondImage.copy(imageBytes = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0x07), sha256 = "")))
        } finally {
            scope.cancel()
            server.close()
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun `toggling telemetry off cancels in-flight flush and clears in-memory queue`() = runBlocking {
        val requestEntered = CountDownLatch(1)
        val releaseServer = CountDownLatch(1)
        val server = LoopbackServer { _, _ ->
            requestEntered.countDown()
            releaseServer.await(3, TimeUnit.SECONDS)
            202 to """{"ok":true,"accepted":1,"duplicates":0}"""
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        try {
            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = scope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { File("nonexistent") },
                collectRunTags = { emptyMap() },
                ioDispatcher = Dispatchers.IO,
                httpClient = newHttpClient(),
                anonIdProvider = { fakeAnonId },
                ingestBaseUrlOverride = server.baseUrl,
                runsRetryDelayMs = 10L,
            )
            controller.setup()
            assertTrue(awaitCondition { controller.currentActive() != null })

            // 第 1 条进入在途阻塞请求（发完 ExecutionFinished 释放单会话占用锁）
            events.emit(RunnerEventEnvelope("run-cancel-1", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            events.emit(RunnerEventEnvelope("run-cancel-1", "Wood", RunnerEvent.TaskFinished(0, success = true)))
            events.emit(RunnerEventEnvelope("run-cancel-1", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
            assertTrue("First request should reach loopback server", requestEntered.await(3, TimeUnit.SECONDS))

            // 在途阻塞期间再入队第 2 条，留在内存队列等待
            events.emit(RunnerEventEnvelope("run-cancel-2", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1)))
            events.emit(RunnerEventEnvelope("run-cancel-2", "Wood", RunnerEvent.TaskFinished(0, success = true)))
            assertTrue(awaitCondition { controller.pendingRunsCount() >= 1 })

            // 立刻关闭主开关：取消在途请求并清空队列
            settings.setTelemetryEnabled(false)
            assertTrue(awaitCondition { controller.currentActive() == null })
            assertEquals("In-memory queue must be cleared immediately on toggle off", 0, controller.pendingRunsCount())
            assertFalse("In-flight flush coroutine must be cancelled on toggle off", controller.hasActiveRunsFlush())

            releaseServer.countDown()
            Thread.sleep(120L)
            assertEquals("Queued second batch must never be sent after toggle off", 1, server.requests.size)
        } finally {
            releaseServer.countDown()
            scope.cancel()
            server.close()
        }
    }

    @Test
    fun `scrubs sensitive tokens, UIDs and pmk keys before emitting channel 1 payload`() = runBlocking {
        val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        try {
            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(sampleProject()),
                settings = settings,
                runnerEvents = events,
                scope = scope,
                secrets = { listOf("UltraSecretWord99") },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { File("nonexistent") },
                collectRunTags = { emptyMap() },
                ioDispatcher = Dispatchers.IO,
                httpClient = newHttpClient(),
                anonIdProvider = { fakeAnonId },
                hardwareMetaProvider = {
                    TelemetryHardware.HardwareMeta(
                        soc = "SM8650 token=tok_secret_12345",
                        cpuCores = 8,
                        memoryTotalMb = 8192L,
                        osApi = 35,
                        osVersion = "15",
                        abi = "arm64-v8a",
                        supportedAbis = "arm64-v8a",
                        deviceModel = "Model UID: 99887766",
                    )
                },
                fishingSessionsProvider = { _, _ ->
                    listOf(
                        FishingSessionRecord(
                            sessionId = "s-scrub",
                            dayKey = "2026-12-15",
                            mode = "coastal",
                            startedAtMs = 1_000L,
                            updatedAtMs = 2_000L,
                            endedAtMs = 2_000L,
                            durationSecs = 30L,
                            casts = 2,
                            catches = 1,
                            interruptReason = "err $fakePmkKey UID:12345678",
                        ),
                    )
                },
                clock = { 1_500L },
                ingestBaseUrlOverride = server.baseUrl,
                runsRetryDelayMs = 10L,
            )
            controller.setup()
            assertTrue(awaitCondition { controller.currentActive() != null })
            Thread.sleep(60L)

            events.emit(RunnerEventEnvelope("run-scrub", "Fish", RunnerEvent.Progress("PetitCoastalFishing", 0, 1)))
            events.emit(
                RunnerEventEnvelope(
                    "run-scrub",
                    "Fish",
                    RunnerEvent.Callback(
                        MaaMsg.NODE_PIPELINE_NODE_FAILED,
                        """{"task_id":1,"node_id":9,"name":"Node UID: 44556677 token=abc123456789"}""",
                    ),
                ),
            )
            events.emit(
                RunnerEventEnvelope(
                    "run-scrub",
                    "Fish",
                    RunnerEvent.TaskFinished(
                        index = 0,
                        success = false,
                        errorCode = "ERR_${fakePmkKey}_UltraSecretWord99",
                    ),
                ),
            )

            assertTrue(server.awaitRequests(1))
            val jsonText = gunzipUtf8(server.requests.single().rawBody)
            listOf(
                fakePmkKey,
                "99887766",
                "12345678",
                "44556677",
                "tok_secret_12345",
                "abc123456789",
                "UltraSecretWord99",
            ).forEach { secret ->
                assertFalse("Sensitive value leaked in runs payload: $secret -> $jsonText", jsonText.contains(secret))
            }
            assertTrue(jsonText.contains(TelemetryScrubber.REDACTED_CRED))
            assertTrue(jsonText.contains(TelemetryScrubber.REDACTED_UID))
        } finally {
            scope.cancel()
            server.close()
        }
    }

    @Test
    fun `degrades silently on 401, retries once on 429 and 500, and evicts oldest beyond 20-item memory cap`() = runBlocking {
        val statusCode = AtomicInteger(401)
        val receivedIds = CopyOnWriteArrayList<String>()
        val server = LoopbackServer { _, req ->
            val code = statusCode.get()
            if (code == 202) {
                val payload = Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject
                payload["runs"]!!.jsonArray.forEach { el ->
                    receivedIds += el.jsonObject["run_id"]!!.jsonPrimitive.content
                }
            }
            code to """{"ok":${code == 202}}"""
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        try {
            val active = ActiveTelemetry(
                dsn = fakeDsn,
                tracing = false,
                tracesSampleRate = 0.0,
                appName = "PetitMeow",
                appVersion = "v0.3.7",
                environment = "production",
            )
            val reporter = RunsTelemetryReporter(
                scope = scope,
                ioDispatcher = Dispatchers.IO,
                transport = RunsTelemetryReporter.defaultHttpTransport(newHttpClient()),
                clientMetaProvider = {
                    RunsTelemetryReporter.buildClientMeta(
                        anonId = fakeAnonId,
                        appVersion = "v0.3.7",
                        buildType = "release",
                        channel = "stable",
                        hardware = TelemetryHardware.collectMeta(null),
                    )
                },
                baseUrlOverride = server.baseUrl,
                retryDelayMs = 15L,
                maxQueueSize = 20,
            )
            reporter.activate(active)

            fun item(id: String) = RunItemDto(
                runId = id,
                task = "PetitAutoWoodcutting",
                taskGroup = "mapping",
                preset = "",
                outcome = "completed",
                startedAtMs = 1_797_292_800_000L,
                durationMs = 1_000L,
                stepCount = 3,
                stopReason = "normal",
                backend = "shizuku",
                displayMode = "virtual",
                resolution = "1280x720",
            )

            // 1) 401：绝不重试，仅发 1 次静默丢弃
            statusCode.set(401)
            reporter.enqueue(item("err-401#0"))
            assertTrue(server.awaitRequests(1))
            Thread.sleep(100L)
            assertEquals("401 must not retry", 1, server.requests.size)

            // 2) 429：静默退避并最多重试 1 次（总计 +2 次请求）
            server.requests.clear()
            statusCode.set(429)
            reporter.enqueue(item("err-429#0"))
            assertTrue(server.awaitRequests(2))
            Thread.sleep(100L)
            assertEquals("429 must retry at most once", 2, server.requests.size)

            // 3) 500：静默退避并最多重试 1 次（总计 +2 次请求）
            server.requests.clear()
            statusCode.set(500)
            reporter.enqueue(item("err-500#0"))
            assertTrue(server.awaitRequests(2))
            Thread.sleep(100L)
            assertEquals("500 must retry at most once", 2, server.requests.size)

            // 4) 连接异常（不可达端口）：静默退避重试 1 次后放弃，不抛出未捕获异常
            val unreachableReporter = RunsTelemetryReporter(
                scope = scope,
                ioDispatcher = Dispatchers.IO,
                transport = RunsTelemetryReporter.defaultHttpTransport(newHttpClient()),
                clientMetaProvider = {
                    RunsTelemetryReporter.buildClientMeta(
                        anonId = fakeAnonId,
                        appVersion = "v0.3.7",
                        buildType = "release",
                        channel = "stable",
                        hardware = TelemetryHardware.collectMeta(null),
                    )
                },
                baseUrlOverride = "http://127.0.0.1:1",
                retryDelayMs = 10L,
            )
            unreachableReporter.activate(active)
            unreachableReporter.enqueue(item("err-conn#0"))
            assertTrue(awaitCondition { !unreachableReporter.hasActiveFlush() && unreachableReporter.pendingCount() == 0 })

            // 5) 内存队列硬上限 20 条：连续塞入 25 条（不立即 flush），应淘汰最旧 5 条，只发出 #5..#24
            server.requests.clear()
            receivedIds.clear()
            statusCode.set(202)
            repeat(25) { idx ->
                reporter.enqueue(item("cap#$idx"), triggerFlush = false)
            }
            assertEquals(20, reporter.pendingCount())
            reporter.flushAsync()
            assertTrue(server.awaitRequests(1))
            assertTrue(awaitCondition { receivedIds.size == 20 })
            assertEquals((5 until 25).map { "cap#$it" }, receivedIds.toList())
            assertEquals(0, reporter.pendingCount())
        } finally {
            scope.cancel()
            server.close()
        }
    }

    @Test
    fun `rapid off-on-off toggle preserves new flushJob identity and cancels it cleanly`() = runBlocking {
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val callIndex = AtomicInteger(0)
        val job1Started = CountDownLatch(1)
        val job1Cancelled = CountDownLatch(1)
        val releaseJob1Exit = CountDownLatch(1)
        val job1Exited = CountDownLatch(1)
        val job2Started = CountDownLatch(1)
        val job2Cancelled = CountDownLatch(1)
        val inFlightNow = AtomicInteger(0)
        val maxConcurrentAfterJob1 = AtomicInteger(0)
        try {
            val active = ActiveTelemetry(
                dsn = fakeDsn,
                tracing = false,
                tracesSampleRate = 0.0,
                appName = "PetitMeow",
                appVersion = "v0.3.7",
                environment = "production",
            )
            val reporter = RunsTelemetryReporter(
                scope = scope,
                ioDispatcher = Dispatchers.IO,
                transport = { _, _, _ ->
                    val idx = callIndex.incrementAndGet()
                    if (idx == 1) {
                        job1Started.countDown()
                        try {
                            delay(60_000L)
                            TelemetryHttpResponse(202)
                        } catch (e: CancellationException) {
                            job1Cancelled.countDown()
                            withContext(NonCancellable) {
                                releaseJob1Exit.await(3, TimeUnit.SECONDS)
                                job1Exited.countDown()
                            }
                            throw e
                        }
                    } else {
                        val activeCalls = inFlightNow.incrementAndGet()
                        maxConcurrentAfterJob1.updateAndGet { prev -> maxOf(prev, activeCalls) }
                        job2Started.countDown()
                        try {
                            delay(60_000L)
                            TelemetryHttpResponse(202)
                        } catch (e: CancellationException) {
                            job2Cancelled.countDown()
                            throw e
                        } finally {
                            inFlightNow.decrementAndGet()
                        }
                    }
                },
                clientMetaProvider = {
                    RunsTelemetryReporter.buildClientMeta(
                        anonId = fakeAnonId,
                        appVersion = "v0.3.7",
                        buildType = "release",
                        channel = "stable",
                        hardware = TelemetryHardware.collectMeta(null),
                    )
                },
                retryDelayMs = 10L,
            )

            fun sampleItem(id: String) = RunItemDto(
                runId = id,
                task = "PetitAutoWoodcutting",
                taskGroup = "mapping",
                preset = "",
                outcome = "completed",
                startedAtMs = 1_797_292_800_000L,
                durationMs = 1_000L,
                stepCount = 1,
                stopReason = "normal",
                backend = "shizuku",
                displayMode = "virtual",
                resolution = "1280x720",
            )

            // 1) 开启并拉起 job1
            reporter.activate(active)
            reporter.enqueue(sampleItem("toggle#1"))
            assertTrue("job1 should enter transport", job1Started.await(3, TimeUnit.SECONDS))

            // 2) 关闭：触发 job1 取消，但 job1 尚未走出 finally
            reporter.deactivateAndClear()
            assertTrue("job1 should observe cancellation", job1Cancelled.await(3, TimeUnit.SECONDS))

            // 3) 在 job1 跑完 finally 前立刻重新开启并拉起 job2
            reporter.activate(active)
            reporter.enqueue(sampleItem("toggle#2"))
            assertTrue("job2 should enter transport", job2Started.await(3, TimeUnit.SECONDS))

            // 4) 放行 job1 跑完 finally：必须不能把 job2 的 flushJob 指针清掉
            releaseJob1Exit.countDown()
            assertTrue("job1 should finish teardown", job1Exited.await(3, TimeUnit.SECONDS))
            Thread.sleep(60L)
            assertTrue("job1 finally must not clobber job2 flushJob", reporter.hasActiveFlush())

            // 5) 在开启态再入队一条，不得拉起并发 job3
            reporter.enqueue(sampleItem("toggle#3"))
            Thread.sleep(60L)
            assertEquals("Single-flight drain must not launch concurrent job3", 1, maxConcurrentAfterJob1.get())
            assertEquals(1, reporter.pendingCount())

            // 6) 再次关闭：必须立刻取消在途 job2 并清空队列
            reporter.deactivateAndClear()
            assertTrue("job2 must be cancelled immediately on second deactivate", job2Cancelled.await(3, TimeUnit.SECONDS))
            assertFalse(reporter.hasActiveFlush())
            assertEquals(0, reporter.pendingCount())
        } finally {
            releaseJob1Exit.countDown()
            scope.cancel()
        }
    }

    @Test
    fun `isFishingTask excludes sell daily task and accepts real fishing tasks`() {
        val nonFishing = listOf(
            "PetitGlenSellDailyFish",
            "petitglenselldailyfish",
            "PetitSellFish",
            "PetitAutoWoodcutting",
            "PetitClaimMail",
            "",
            "   ",
        )
        nonFishing.forEach { task ->
            assertFalse("Expected non-fishing task: $task", RunsTelemetryReporter.isFishingTask(task))
        }

        val fishingTasks = listOf(
            "PetitFixedFishing",
            "PetitCoastalFishing",
            "PetitRiverFishing",
            "PetitInlandLakeFishing",
            "PetitBazaarBridgeFishing",
            "PetitPondFishing",
            "PetitSpotFishing",
            "PetitFishingAssist",
            "PetitAutoReel",
            "PetitExplorationAssist",
            "fixed_fishing",
            "coastal_fishing",
            "river_fishing",
            "inland_lake_fishing",
            "bazaar_bridge_fishing",
            "pond_fishing",
            "spot_fishing",
            "fishing_assist",
            "auto_reel",
        )
        fishingTasks.forEach { task ->
            assertTrue("Expected fishing task: $task", RunsTelemetryReporter.isFishingTask(task))
        }
    }

    @Test
    fun `fishing mode allowlist matches all 8 backend modes and maps inland_lake to pond`() {
        val allModes = listOf(
            "coastal",
            "river",
            "inland_lake",
            "bazaar_bridge",
            "pond",
            "spot",
            "fixed",
            "assist",
        )
        for (mode in allModes) {
            val dto = RunsTelemetryReporter.buildFishingStats(
                listOf(
                    FishingSessionRecord(
                        sessionId = "s-$mode",
                        dayKey = "2026-12-23",
                        mode = mode,
                        startedAtMs = 1_000L,
                        updatedAtMs = 2_000L,
                        endedAtMs = 2_000L,
                        durationSecs = 10L,
                        casts = 2,
                        catches = 1,
                    ),
                ),
            )
            assertNotNull("Expected mode '$mode' to be accepted", dto)
            assertEquals(mode, dto!!.mode)
        }
        assertNull(
            RunsTelemetryReporter.buildFishingStats(
                listOf(
                    FishingSessionRecord(
                        sessionId = "s-bad",
                        dayKey = "2026-12-23",
                        mode = "invalid_mode",
                        startedAtMs = 1_000L,
                        updatedAtMs = 2_000L,
                    ),
                ),
            ),
        )
        assertEquals(FishingMode.POND, FishingMode.fromWire("inland_lake"))
        assertEquals(FishingMode.POND, FishingMode.fromWire("PetitInlandLakeFishing"))
        assertEquals(FishingMode.SPOT, FishingMode.fromWire("fixed"))
        assertEquals(FishingMode.SPOT, FishingMode.fromWire("fixed_fishing"))
    }

    @Test
    fun `normalizeInferenceEp and sanitizePresetName enforce strict allowlists`() {
        assertEquals("auto", RunsTelemetryReporter.normalizeInferenceEp("AUTO"))
        assertEquals("nnapi", RunsTelemetryReporter.normalizeInferenceEp("nnapi"))
        assertEquals("xnnpack", RunsTelemetryReporter.normalizeInferenceEp("xnnpack"))
        assertEquals("cpu", RunsTelemetryReporter.normalizeInferenceEp("CPU"))
        assertEquals("ncnn", RunsTelemetryReporter.normalizeInferenceEp("ncnn"))
        assertNull(RunsTelemetryReporter.normalizeInferenceEp("vulkan"))
        assertNull(RunsTelemetryReporter.normalizeInferenceEp(""))
        assertNull(RunsTelemetryReporter.normalizeInferenceEp(null))

        val known = setOf("DailyClaims", "CoastalFishing", "InlandLakeFishing")
        assertEquals("CoastalFishing", RunsTelemetryReporter.sanitizePresetName("CoastalFishing", known))
        assertEquals("", RunsTelemetryReporter.sanitizePresetName("CoastalFishing", emptySet()))
        assertEquals("", RunsTelemetryReporter.sanitizePresetName("我的私密方案", known))
        assertEquals("", RunsTelemetryReporter.sanitizePresetName("UnknownPreset", known))
        assertEquals("", RunsTelemetryReporter.sanitizePresetName("Coastal Fishing", known))
        assertEquals("", RunsTelemetryReporter.sanitizePresetName("   ", known))
    }

    @Test
    fun `end to end telemetry serializes client_version, resource_version, inference_ep and preset`() = runBlocking {
        val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val tempDir = createTempDirectory("runs-telemetry-align").toFile()
        try {
            val baseProject = sampleProject()
            val projectWithTemplates = baseProject.copy(
                definition = baseProject.definition.copy(
                    version = "0.4.0",
                    templates = listOf(
                        ConfigurationTemplate(
                            name = "CoastalFishing",
                            label = "海岸巡逻海钓",
                            description = null,
                            tasks = emptyList(),
                        ),
                    ),
                ),
            )
            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
                runMode.value = RunMode.BACKGROUND
                updateChannel.value = UpdateChannel.STABLE
            }
            val controller = TelemetryController(
                projectState = MutableStateFlow<ProjectState>(projectWithTemplates),
                settings = settings,
                runnerEvents = events,
                scope = scope,
                secrets = { emptyList() },
                runtime = NoOpRuntime(),
                logSources = { emptyList() },
                crashDir = { tempDir },
                collectRunTags = { mapOf("resolution" to "720p") },
                buildProjectVersion = "0.3.7-beta.3",
                clientAppVersion = "0.3.9-client",
                clientBuildType = "release",
                metricsAccumulator = LiveRunMetricsAccumulator(clock = { 10_000L }),
                clock = { 10_000L },
                ioDispatcher = Dispatchers.IO,
                httpClient = newHttpClient(),
                backendProvider = { RemoteBackend.SHIZUKU },
                anonIdProvider = { fakeAnonId },
                hardwareMetaProvider = {
                    TelemetryHardware.HardwareMeta(
                        soc = "Tensor",
                        cpuCores = 8,
                        memoryTotalMb = 12288L,
                        osApi = 35,
                        osVersion = "15",
                        abi = "arm64-v8a",
                        supportedAbis = "arm64-v8a",
                        deviceModel = "Pixel",
                    )
                },
                ingestBaseUrlOverride = server.baseUrl,
                runsRetryDelayMs = 10L,
            )
            controller.setup()
            assertTrue(awaitCondition { controller.currentActive() != null })

            val stubController = ControllerDefinition(
                name = "petit_android",
                type = "Adb",
                label = "Android",
            )
            val stubResource = ResourceDefinition(
                name = "default",
                paths = emptyList(),
                label = "Default",
            )
            controller.begin(
                "align-1",
                RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.4.0",
                    controller = stubController,
                    resource = stubResource,
                    runConfigurationId = RunConfigurationId("cfg-1"),
                    tasks = emptyList(),
                    piEnv = mapOf(PetitAgentEnv.KEY_INFERENCE_EP to "xnnpack"),
                    presetName = "CoastalFishing",
                ),
            )
            events.emit(RunnerEventEnvelope("align-1", "Coastal", RunnerEvent.Progress("PetitCoastalFishing", 0, 1, "i0", 1)))
            events.emit(RunnerEventEnvelope("align-1", "Coastal", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i0", taskAttempt = 1)))
            events.emit(RunnerEventEnvelope("align-1", "Coastal", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))

            controller.begin(
                "align-2",
                RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.4.0",
                    controller = stubController,
                    resource = stubResource,
                    runConfigurationId = RunConfigurationId("cfg-2"),
                    tasks = emptyList(),
                    piEnv = mapOf(PetitAgentEnv.KEY_INFERENCE_EP to "invalid_ep"),
                    presetName = "张三自定义方案",
                ),
            )
            events.emit(RunnerEventEnvelope("align-2", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1, "i1", 1)))
            events.emit(RunnerEventEnvelope("align-2", "Wood", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i1", taskAttempt = 1)))
            events.emit(RunnerEventEnvelope("align-2", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))

            assertTrue(
                awaitCondition(timeoutMs = 5_000L) {
                    val count = server.requests.sumOf { req ->
                        Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject["runs"]!!.jsonArray.size
                    }
                    count >= 2
                },
            )

            val allRuns = mutableMapOf<String, JsonObject>()
            for (req in server.requests) {
                val payload = Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject
                val client = payload["client"]!!.jsonObject
                assertEquals("0.3.7-beta.3", client["app_version"]!!.jsonPrimitive.content)
                assertEquals("0.3.9-client", client["client_version"]!!.jsonPrimitive.content)
                assertEquals("0.4.0", client["resource_version"]!!.jsonPrimitive.content)
                payload["runs"]!!.jsonArray.forEach { el ->
                    val obj = el.jsonObject
                    allRuns[obj["run_id"]!!.jsonPrimitive.content] = obj
                }
            }
            val r1 = allRuns["align-1#0"]!!
            assertEquals("CoastalFishing", r1["preset"]!!.jsonPrimitive.content)
            assertEquals("xnnpack", r1["inference_ep"]!!.jsonPrimitive.content)

            val r2 = allRuns["align-2#0"]!!
            assertEquals("", r2["preset"]!!.jsonPrimitive.content)
            assertEquals("null", r2["inference_ep"].toString())
        } finally {
            scope.cancel()
            tempDir.deleteRecursively()
            server.close()
        }
    }

    @Test
    fun `sentry run_metrics includes valid inference_ep and TelemetryRunTags limits resolution to background`() {
        val validFailure = TaskFailure(
            runId = "run-ep-1",
            task = "PetitCoastalFishing",
            taskId = 1L,
            startedAtMs = 1_000L,
            durationMs = 500L,
            failedNodes = 1,
            root = null,
            terminal = null,
            options = emptyMap(),
            tags = emptyMap(),
            span = NoOpSpan.getInstance(),
            metrics = RunTelemetryMetrics(inferenceEp = "CPU"),
        )
        @Suppress("UNCHECKED_CAST")
        val validCtx = validFailure.toSentryEvent("PetitMeow").contexts["run_metrics"] as Map<String, Any>
        assertEquals("cpu", validCtx["inference_ep"])

        val invalidFailure = validFailure.copy(metrics = RunTelemetryMetrics(inferenceEp = "bad_ep"))
        @Suppress("UNCHECKED_CAST")
        val invalidCtx = invalidFailure.toSentryEvent("PetitMeow").contexts["run_metrics"] as Map<String, Any>
        assertFalse(invalidCtx.containsKey("inference_ep"))

        val preset = ResolutionPreset("720p", DisplayResolution(1280, 720), 240)
        assertEquals("1280x720@240", TelemetryRunTags.resolveResolutionTag(RunMode.BACKGROUND, preset))
        assertNull(TelemetryRunTags.resolveResolutionTag(RunMode.FOREGROUND, preset))
    }

    @Test
    fun `channel 1 honors clamped Retry-After on 429 and 503 while falling back on invalid headers and 500`() =
        runBlocking {
            val attemptCounter = AtomicInteger(0)
            val scenario = AtomicReference("429_1s")
            val server = LoopbackServer { exchange, _ ->
                val attempt = attemptCounter.incrementAndGet()
                if (attempt == 1) {
                    when (scenario.get()) {
                        "429_1s" -> {
                            exchange.responseHeaders.add("Retry-After", "1")
                            429 to """{"ok":false}"""
                        }
                        "503_negative" -> {
                            exchange.responseHeaders.add("Retry-After", "-5")
                            503 to """{"ok":false}"""
                        }
                        "500_ignored" -> {
                            exchange.responseHeaders.add("Retry-After", "10")
                            500 to """{"ok":false}"""
                        }
                        else -> 202 to """{"ok":true}"""
                    }
                } else {
                    202 to """{"ok":true,"accepted":1,"duplicates":0}"""
                }
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val active = ActiveTelemetry(
                    dsn = fakeDsn,
                    tracing = false,
                    tracesSampleRate = 0.0,
                    appName = "PetitMeow",
                    appVersion = "v0.3.7",
                    environment = "production",
                )
                val reporter = RunsTelemetryReporter(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = RunsTelemetryReporter.defaultHttpTransport(newHttpClient()),
                    clientMetaProvider = {
                        RunsTelemetryReporter.buildClientMeta(
                            anonId = fakeAnonId,
                            appVersion = "v0.3.7",
                            buildType = "release",
                            channel = "stable",
                            hardware = TelemetryHardware.collectMeta(null),
                        )
                    },
                    baseUrlOverride = server.baseUrl,
                    retryDelayMs = 15L,
                )
                reporter.activate(active)

                fun item(id: String) = RunItemDto(
                    runId = id,
                    task = "PetitAutoWoodcutting",
                    taskGroup = "mapping",
                    preset = "",
                    outcome = "interrupted",
                    startedAtMs = 1_797_292_800_000L,
                    durationMs = 1_000L,
                    stepCount = 1,
                    stopReason = "thermal_guard",
                    backend = "shizuku",
                    displayMode = "virtual",
                    resolution = "1280x720",
                )

                // 1) 429 + Retry-After: 1 -> 遵守 1s 退避并重试成功
                val t0 = System.currentTimeMillis()
                reporter.enqueue(item("ra-429#0"))
                assertTrue(server.awaitRequests(2, timeoutMs = 4_000L))
                val elapsed429 = System.currentTimeMillis() - t0
                assertTrue("Expected 429 Retry-After: 1 >= 850ms, got ${elapsed429}ms", elapsed429 >= 850L)

                // 2) 503 + 负数 Retry-After -> 回退 fallback (15ms) 快速重试
                server.requests.clear()
                attemptCounter.set(0)
                scenario.set("503_negative")
                val t1 = System.currentTimeMillis()
                reporter.enqueue(item("ra-503#0"))
                assertTrue(server.awaitRequests(2, timeoutMs = 3_000L))
                val elapsed503 = System.currentTimeMillis() - t1
                assertTrue("Expected negative Retry-After fallback < 700ms, got ${elapsed503}ms", elapsed503 < 700L)

                // 3) 500 + Retry-After: 10 -> 忽略 Retry-After 并回退 fallback (15ms)
                server.requests.clear()
                attemptCounter.set(0)
                scenario.set("500_ignored")
                val t2 = System.currentTimeMillis()
                reporter.enqueue(item("ra-500#0"))
                assertTrue(server.awaitRequests(2, timeoutMs = 3_000L))
                val elapsed500 = System.currentTimeMillis() - t2
                assertTrue("Expected 500 to ignore Retry-After (< 700ms), got ${elapsed500}ms", elapsed500 < 700L)

                reporter.deactivateAndClear()
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `fishing telemetry supports six_pond, 9 extended fields, clamping, EncodeDefault NEVER omission, and zero privacy leaks`() {
        assertTrue(RunsTelemetryReporter.isFishingTask("PetitSixPondFishing"))
        assertTrue(RunsTelemetryReporter.isFishingTask("six_pond_fishing"))
        assertFalse(RunsTelemetryReporter.isFishingTask("PetitGlenSellDailyFish"))

        val sessions = listOf(
            FishingSessionRecord(
                sessionId = "raw-secret-session-1",
                parentSessionId = "raw-parent-session-0",
                dayKey = "2027-01-01",
                mode = "  SIX_POND  ",
                startedAtMs = 1_000L,
                updatedAtMs = 2_000L,
                durationSecs = 300L,
                casts = 25,
                catches = 22,
                goldRarityCatches = 3,
                purpleRarityCatches = 7,
                normalRarityCatches = 10,
                unknownRarityCatches = 1,
                unidentifiedCatches = 2,
                biteTimeouts = 4,
                reelTimeouts = 1,
                timeouts = 5,
                rolloverSplit = true,
                targetQuality = "  Gold_Priority  ",
                patrolStrategy = " SIX_PONDS ",
                castStrategy = "Six_Pond_V040_Turbo",
                lineModel = "V4_Fallback_V7",
                fishCounts = mapOf("SecretGoldFish" to 3),
                radiantFishCounts = mapOf("SecretGoldFish" to 1),
                fishRarityHints = mapOf("SecretGoldFish" to "gold"),
            ),
            FishingSessionRecord(
                sessionId = "raw-secret-session-2",
                dayKey = "2027-01-02",
                mode = "six_pond",
                startedAtMs = 2_001L,
                updatedAtMs = 3_000L,
                durationSecs = 100L,
                casts = 10,
                catches = 8,
                unknownRarityCatches = 1_500_000,
                unidentifiedCatches = 3,
                biteTimeouts = 2,
                reelTimeouts = 1_200_000,
                rolloverSplit = false,
                targetQuality = "   ",
                patrolStrategy = null,
                castStrategy = null,
                lineModel = null,
            ),
        )
        val dto = RunsTelemetryReporter.buildFishingStats(sessions, dynamicSecrets = listOf("MySecret"))
        assertNotNull(dto)
        val jsonObj = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(dto!!)).jsonObject
        assertEquals("six_pond", jsonObj["mode"]!!.jsonPrimitive.content)
        assertEquals(6, jsonObj["bite_timeouts"]!!.jsonPrimitive.int)
        assertEquals(1_000_000, jsonObj["reel_timeouts"]!!.jsonPrimitive.int)
        assertEquals(1_000_000, jsonObj["unknown_rarity_catches"]!!.jsonPrimitive.int)
        assertEquals(5, jsonObj["unidentified_catches"]!!.jsonPrimitive.int)
        assertEquals(true, jsonObj["rollover_split"]!!.jsonPrimitive.boolean)
        assertEquals("gold_priority", jsonObj["target_quality"]!!.jsonPrimitive.content)
        assertEquals("six_ponds", jsonObj["patrol_strategy"]!!.jsonPrimitive.content)
        assertEquals("six_pond_v040_turbo", jsonObj["cast_strategy"]!!.jsonPrimitive.content)
        assertEquals("v4_fallback_v7", jsonObj["line_model"]!!.jsonPrimitive.content)

        val serialized = jsonObj.toString()
        listOf(
            "fishCounts", "fish_counts", "radiantFishCounts", "radiant_fish_counts",
            "fishRarityHints", "fish_rarity_hints", "parentSessionId", "parent_session_id",
            "sessionId", "session_id", "raw-secret-session-1", "raw-parent-session-0", "SecretGoldFish",
        ).forEach { forbidden ->
            assertFalse("Fishing DTO must not leak $forbidden: $serialized", serialized.contains(forbidden))
        }

        // 策略字段为空或非法/含密文本时必须置 null 并经 @EncodeDefault(NEVER) 整键省略
        val minimal = RunsTelemetryReporter.buildFishingStats(
            listOf(
                FishingSessionRecord(
                    sessionId = "s-min",
                    dayKey = "2027-01-02",
                    mode = "six_pond",
                    startedAtMs = 100L,
                    updatedAtMs = 200L,
                    targetQuality = "UID:12345678 MySecret",
                    patrolStrategy = "   ",
                    castStrategy = "unknown_future_secret",
                    lineModel = null,
                ),
            ),
            dynamicSecrets = listOf("MySecret"),
        )!!
        val minJson = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(minimal)).jsonObject
        assertFalse(minJson.containsKey("target_quality"))
        assertFalse(minJson.containsKey("patrol_strategy"))
        assertFalse(minJson.containsKey("cast_strategy"))
        assertFalse(minJson.containsKey("line_model"))
        assertFalse(minJson.toString().contains("12345678"))
        assertFalse(minJson.toString().contains("MySecret"))
    }

    @Test
    fun `display_health 15 fields and device_health 5 fields scrub secrets, clamp bounds, and omit null keys`() {
        // 无快照时返回 null，且 RunItemDto 整键省略 display_health / device_health
        assertNull(RunsTelemetryReporter.buildDisplayHealth(null))
        assertNull(RunsTelemetryReporter.buildDisplayHealth(DisplayHealthRawSnapshot(null, null)))
        assertNull(RunsTelemetryReporter.buildDeviceHealth(null))
        assertNull(RunsTelemetryReporter.buildDeviceHealth(DeviceRuntimeMetricsSnapshot(availMemMb = 4096L)))

        val bareItem = RunItemDto(
            runId = "bare#0",
            task = "PetitAutoWoodcutting",
            taskGroup = "mapping",
            outcome = "completed",
            startedAtMs = 1_000L,
            durationMs = 500L,
            stepCount = 1,
            stopReason = "normal",
            backend = "shizuku",
            displayMode = "virtual",
            resolution = "1280x720",
        )
        val bareJson = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(bareItem)).jsonObject
        assertFalse("Null display_health must be omitted", bareJson.containsKey("display_health"))
        assertFalse("Null device_health must be omitted", bareJson.containsKey("device_health"))

        // 完整 DisplayDiagnosticsSnapshot + AIDL #132（含全部禁止泄露字段与越界值）
        val displaySnap = DisplayDiagnosticsSnapshot(
            executionId = "secret-exec-id-999",
            displayGeneration = 77L,
            mode = "background",
            requested = DisplayRequestedSpec(width = 1280, height = 720, dpi = 240, source = "preset"),
            window = DisplayWindowInfo(displayId = 2, targetVisible = true),
            touchMapping = DisplayTouchMappingInfo(inputSpace = "display", scaledBy = "direct", verified = true),
            frameHealth = DisplayFrameHealthInfo(status = "healthy"),
            readyForBusinessInput = true,
            blockingReasons = listOf("private_blocking_reason"),
            creationPath = "  Surface_Control  ",
            displayGroupId = 9,
            touchBackend = " Input_Manager ",
            touchSecurityExceptionCount = 25_000L,
            touchShellFallbackCount = 999L,
            touchShellFallbackSuccessCount = 888L,
            runTouchShellFallbackCount = 4L,
            runTouchShellFallbackSuccessCount = 7L,
            remoteUid = 2000,
            actualDisplaySize = DisplaySizeInfo(2400, 1080),
            telemetryUnknownReasons = mapOf("secret_key" to "secret_val"),
            l1ToL3LastResult = "recovered\r\n中文 UID:99887766 TopSecret88",
            l1ToL3CircuitBroken = true,
            l4TriggerCount = 2_500L,
            l4LastReason = "stale_frame token=tok_secret_12345",
            l4RecreatedVd = true,
            l4PrevDisplayGeneration = 10L,
            l4NewDisplayGeneration = 14L,
            lastAppStartFirstFrameMs = 2_450L,
            lastAppStartOutcome = "ok TopSecret88",
        )
        val recoverySnap = InputRecoveryDiagnosticsSnapshot(
            l1ToL3LastResult = "none",
            l1ToL3CircuitBroken = true,
            l1ToL3RecoveryCount = 15_000L,
            l4TriggerCount = 2L,
            l4PrevDisplayGeneration = 10L,
            l4NewDisplayGeneration = 14L,
            lastAppStartFirstFrameMs = 2_450L,
            lastAppStartOutcome = "ok",
        )
        val dhDto = RunsTelemetryReporter.buildDisplayHealth(
            DisplayHealthRawSnapshot(displaySnap, recoverySnap),
            dynamicSecrets = listOf("TopSecret88"),
        )!!
        val dhJson = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(dhDto)).jsonObject
        assertEquals(15, dhJson.size)
        assertEquals("surface_control", dhJson["creation_path"]!!.jsonPrimitive.content)
        assertEquals("input_manager", dhJson["touch_backend"]!!.jsonPrimitive.content)
        assertTrue(dhJson["l1_to_l3_last_result"]!!.jsonPrimitive.content.all { it in ' '..'~' })
        assertEquals(true, dhJson["l1_to_l3_circuit_broken"]!!.jsonPrimitive.boolean)
        assertEquals(10_000, dhJson["l1_to_l3_recovery_count"]!!.jsonPrimitive.int)
        assertEquals(1_000, dhJson["l4_trigger_count"]!!.jsonPrimitive.int)
        assertTrue(dhJson["l4_last_reason"]!!.jsonPrimitive.content.all { it in ' '..'~' })
        assertEquals(true, dhJson["l4_recreated_vd"]!!.jsonPrimitive.boolean)
        assertEquals(4, dhJson["vd_generation_delta"]!!.jsonPrimitive.int)
        assertEquals(2_450, dhJson["app_start_first_frame_ms"]!!.jsonPrimitive.int)
        assertEquals(4, dhJson["run_touch_shell_fallback_count"]!!.jsonPrimitive.int)
        assertEquals(4, dhJson["run_touch_shell_fallback_success_count"]!!.jsonPrimitive.int)
        assertEquals(10_000, dhJson["touch_security_exception_count"]!!.jsonPrimitive.int)
        assertEquals(true, dhJson["ready_for_business_input"]!!.jsonPrimitive.boolean)

        val dhStr = dhJson.toString()
        listOf(
            "99887766", "TopSecret88", "tok_secret_12345", "secret-exec-id-999",
            "remoteUid", "remote_uid", "displayGroupId", "display_group_id",
            "executionId", "execution_id", "displayGeneration", "display_generation",
            "l4PrevDisplayGeneration", "l4NewDisplayGeneration", "actualDisplaySize", "actual_display_size",
            "2400", "1080", "999", "888", "private_blocking_reason", "blockingReasons",
            "telemetryUnknownReasons", "secret_val",
        ).forEach { forbidden ->
            assertFalse("display_health must not leak $forbidden: $dhStr", dhStr.contains(forbidden))
        }

        // prevGeneration == 0 时绝不泄露绝对代次，app_start_first_frame_ms <= 0 置 null
        val zeroPrevDh = RunsTelemetryReporter.buildDisplayHealth(
            DisplayHealthRawSnapshot(
                display = null,
                inputRecovery = InputRecoveryDiagnosticsSnapshot(
                    l4PrevDisplayGeneration = 0L,
                    l4NewDisplayGeneration = 55L,
                    lastAppStartFirstFrameMs = 0L,
                ),
            ),
        )!!
        assertEquals(0, zeroPrevDh.vdGenerationDelta)
        assertNull(zeroPrevDh.appStartFirstFrameMs)
        assertNull(zeroPrevDh.readyForBusinessInput)

        // DeviceHealthDto 5 字段 + 钳位 + 未知枚举降级 + 排除 availMemMb
        val devDto = RunsTelemetryReporter.buildDeviceHealth(
            DeviceRuntimeMetricsSnapshot(
                thermalStatus = "MODERATE",
                batteryTempC = 37.2f,
                batteryPct = 78,
                charging = false,
                availMemMb = 3072L,
                lowMemory = false,
            ),
        )!!
        val devJson = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(devDto)).jsonObject
        assertEquals("moderate", devJson["thermal_status"]!!.jsonPrimitive.content)
        assertEquals(37.2f, devJson["battery_temp_c"]!!.jsonPrimitive.float, 1e-4f)
        assertEquals(78, devJson["battery_pct"]!!.jsonPrimitive.int)
        assertEquals(false, devJson["charging"]!!.jsonPrimitive.boolean)
        assertEquals(false, devJson["low_memory"]!!.jsonPrimitive.boolean)
        assertFalse(devJson.containsKey("avail_mem_mb"))
        assertFalse(devJson.containsKey("availMemMb"))

        val edgeDev = RunsTelemetryReporter.buildDeviceHealth(
            DeviceRuntimeMetricsSnapshot(
                thermalStatus = "VENDOR_CUSTOM_HOT",
                batteryTempC = Float.NaN,
                batteryPct = 150,
            ),
        )!!
        val edgeDevJson = Json.parseToJsonElement(RunsTelemetryReporter.WIRE_JSON.encodeToString(edgeDev)).jsonObject
        assertEquals("unknown", edgeDevJson["thermal_status"]!!.jsonPrimitive.content)
        assertFalse(edgeDevJson.containsKey("battery_temp_c"))
        assertEquals(100, edgeDevJson["battery_pct"]!!.jsonPrimitive.int)
        assertFalse(edgeDevJson.containsKey("charging"))
        assertFalse(edgeDevJson.containsKey("low_memory"))

        assertNull(TelemetryController.parseNonEmptyInputRecoveryJson(""))
        assertNull(TelemetryController.parseNonEmptyInputRecoveryJson("{}"))
        assertNotNull(TelemetryController.parseNonEmptyInputRecoveryJson("""{"l1ToL3RecoveryCount":3}"""))
    }

    @Test
    fun `controller emits six_pond fishing, display_health, and device_health only when telemetry is enabled`() =
        runBlocking {
            val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            val displayCalls = AtomicInteger(0)
            try {
                // 1) 主开关关闭时绝不调用 displayHealthProvider
                val offEvents = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
                val offSettings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = false
                }
                val offController = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(sampleProject()),
                    settings = offSettings,
                    runnerEvents = offEvents,
                    scope = scope,
                    secrets = { emptyList() },
                    runtime = NoOpRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File("nonexistent") },
                    collectRunTags = { emptyMap() },
                    ioDispatcher = Dispatchers.IO,
                    httpClient = newHttpClient(),
                    anonIdProvider = { fakeAnonId },
                    ingestBaseUrlOverride = server.baseUrl,
                    runsRetryDelayMs = 10L,
                    displayHealthProvider = {
                        displayCalls.incrementAndGet()
                        null
                    },
                )
                offController.setup()
                Thread.sleep(60L)
                offEvents.emit(RunnerEventEnvelope("run-dh-off", "SixPond", RunnerEvent.Progress("PetitSixPondFishing", 0, 1, "i0", 1)))
                offEvents.emit(RunnerEventEnvelope("run-dh-off", "SixPond", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i0", taskAttempt = 1)))
                offEvents.emit(RunnerEventEnvelope("run-dh-off", "SixPond", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
                Thread.sleep(100L)
                assertEquals("displayHealthProvider must never run when telemetry is off", 0, displayCalls.get())
                assertEquals(0, server.requests.size)

                // 2) 主开关开启时，端到端上报 six_pond + display_health + device_health
                val onEvents = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
                val onSettings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = true
                    runMode.value = RunMode.BACKGROUND
                }
                val onController = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(sampleProject()),
                    settings = onSettings,
                    runnerEvents = onEvents,
                    scope = scope,
                    secrets = { emptyList() },
                    runtime = NoOpRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File("nonexistent") },
                    collectRunTags = { mapOf("resolution" to "1280x720") },
                    clock = { 1_797_292_800_000L },
                    ioDispatcher = Dispatchers.IO,
                    httpClient = newHttpClient(),
                    anonIdProvider = { fakeAnonId },
                    fishingSessionsProvider = { _, _ ->
                        listOf(
                            FishingSessionRecord(
                                sessionId = "sp-1",
                                dayKey = "2027-01-02",
                                mode = "six_pond",
                                startedAtMs = 1_797_292_800_000L,
                                updatedAtMs = 1_797_292_800_000L,
                                durationSecs = 600L,
                                casts = 45,
                                catches = 42,
                                biteTimeouts = 2,
                                reelTimeouts = 1,
                                targetQuality = "all",
                                patrolStrategy = "six_ponds",
                                castStrategy = "six_pond_v040_turbo",
                                lineModel = "v7",
                            ),
                        )
                    },
                    deviceMetricsSampler = {
                        DeviceRuntimeMetricsSnapshot(
                            thermalStatus = "LIGHT",
                            batteryTempC = 36.4f,
                            batteryPct = 82,
                            charging = true,
                            availMemMb = 5120L,
                            lowMemory = false,
                        )
                    },
                    displayHealthProvider = {
                        displayCalls.incrementAndGet()
                        DisplayHealthRawSnapshot(
                            display = DisplayDiagnosticsSnapshot(
                                mode = "background",
                                requested = DisplayRequestedSpec(width = 1280, height = 720, dpi = 240, source = "preset"),
                                window = DisplayWindowInfo(displayId = 2, targetVisible = true),
                                touchMapping = DisplayTouchMappingInfo(inputSpace = "display", scaledBy = "direct", verified = true),
                                frameHealth = DisplayFrameHealthInfo(status = "healthy"),
                                readyForBusinessInput = true,
                                creationPath = "surface_control",
                                touchBackend = "input_manager",
                                runTouchShellFallbackCount = 1L,
                                runTouchShellFallbackSuccessCount = 1L,
                                touchSecurityExceptionCount = 0L,
                                l1ToL3LastResult = "none",
                                l1ToL3CircuitBroken = false,
                                l4TriggerCount = 0L,
                                lastAppStartFirstFrameMs = 1800L,
                                lastAppStartOutcome = "ok",
                            ),
                            inputRecovery = InputRecoveryDiagnosticsSnapshot(
                                l1ToL3LastResult = "none",
                                l1ToL3RecoveryCount = 2L,
                            ),
                        )
                    },
                    ingestBaseUrlOverride = server.baseUrl,
                    runsRetryDelayMs = 10L,
                )
                onController.setup()
                assertTrue(awaitCondition { onController.currentActive() != null })

                onEvents.emit(RunnerEventEnvelope("run-dh-on", "SixPond", RunnerEvent.Progress("PetitSixPondFishing", 0, 1, "i1", 1)))
                onEvents.emit(RunnerEventEnvelope("run-dh-on", "SixPond", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "i1", taskAttempt = 1)))
                onEvents.emit(RunnerEventEnvelope("run-dh-on", "SixPond", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))

                assertTrue(server.awaitRequests(1, timeoutMs = 4_000L))
                val payload = Json.parseToJsonElement(gunzipUtf8(server.requests.single().rawBody)).jsonObject
                val runObj = payload["runs"]!!.jsonArray.single().jsonObject
                assertEquals("PetitSixPondFishing", runObj["task"]!!.jsonPrimitive.content)

                val fishing = runObj["fishing"]!!.jsonObject
                assertEquals("six_pond", fishing["mode"]!!.jsonPrimitive.content)
                assertEquals(2, fishing["bite_timeouts"]!!.jsonPrimitive.int)
                assertEquals(1, fishing["reel_timeouts"]!!.jsonPrimitive.int)
                assertEquals("six_pond_v040_turbo", fishing["cast_strategy"]!!.jsonPrimitive.content)

                val dh = runObj["display_health"]!!.jsonObject
                assertEquals("surface_control", dh["creation_path"]!!.jsonPrimitive.content)
                assertEquals("input_manager", dh["touch_backend"]!!.jsonPrimitive.content)
                assertEquals(2, dh["l1_to_l3_recovery_count"]!!.jsonPrimitive.int)
                assertEquals(1800, dh["app_start_first_frame_ms"]!!.jsonPrimitive.int)
                assertEquals(1, dh["run_touch_shell_fallback_count"]!!.jsonPrimitive.int)
                assertEquals(true, dh["ready_for_business_input"]!!.jsonPrimitive.boolean)

                val dev = runObj["device_health"]!!.jsonObject
                assertEquals("light", dev["thermal_status"]!!.jsonPrimitive.content)
                assertEquals(36.4f, dev["battery_temp_c"]!!.jsonPrimitive.float, 1e-4f)
                assertEquals(82, dev["battery_pct"]!!.jsonPrimitive.int)
                assertEquals(true, dev["charging"]!!.jsonPrimitive.boolean)
                assertEquals(false, dev["low_memory"]!!.jsonPrimitive.boolean)
                assertFalse(dev.containsKey("avail_mem_mb"))
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `display_health gating blocks when settings unloaded, prevents stale begin overwrite, honors real blocking timeout, and handles dangling execution finish`() =
        runBlocking {
            val server = LoopbackServer { _, _ -> 202 to """{"ok":true,"accepted":1,"duplicates":0}""" }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                // 1) settings.loaded == false && telemetryEnabled == true -> 绝不调用 displayHealthProvider
                val unloadedCalls = AtomicInteger(0)
                val unloadedEvents = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 16)
                val unloadedSettings = FakeAppSettingsGateway().apply {
                    loaded.value = false
                    telemetryEnabled.value = true
                }
                val unloadedController = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(sampleProject()),
                    settings = unloadedSettings,
                    runnerEvents = unloadedEvents,
                    scope = scope,
                    secrets = { emptyList() },
                    runtime = NoOpRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File("nonexistent") },
                    collectRunTags = { emptyMap() },
                    ioDispatcher = Dispatchers.IO,
                    httpClient = newHttpClient(),
                    anonIdProvider = { fakeAnonId },
                    ingestBaseUrlOverride = server.baseUrl,
                    displayHealthProvider = {
                        unloadedCalls.incrementAndGet()
                        null
                    },
                )
                unloadedController.setup()
                Thread.sleep(50L)
                unloadedEvents.emit(RunnerEventEnvelope("run-unloaded", "Wood", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 1, "u0", 1)))
                unloadedEvents.emit(RunnerEventEnvelope("run-unloaded", "Wood", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "u0", taskAttempt = 1)))
                unloadedEvents.emit(RunnerEventEnvelope("run-unloaded", "Wood", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
                Thread.sleep(80L)
                assertEquals("Must not sample displayHealth while settings.loaded == false", 0, unloadedCalls.get())

                // 2) buildDisplayHealthProvider 直测：serviceOrNull == null / 空串 / "{}" / 未知键对象 -> 返回 null；有效快照 -> 解析成功
                val nullPort = FakePrivilegedServicePort(service = null)
                assertNull(TelemetryController.buildDisplayHealthProvider(nullPort).invoke("e1"))

                val emptyService = FakePrivilegedService().apply {
                    displayDiagnosticsJson = ""
                    inputRecoveryDiagnosticsJsonResult = "{}"
                }
                assertNull(TelemetryController.buildDisplayHealthProvider(FakePrivilegedServicePort(emptyService)).invoke("e1"))
                emptyService.inputRecoveryDiagnosticsJsonResult = """{"v":1}"""
                assertNull(TelemetryController.buildDisplayHealthProvider(FakePrivilegedServicePort(emptyService)).invoke("e1"))

                val validService = FakePrivilegedService().apply {
                    displayDiagnosticsJson = DisplayDiagnosticsBuilder.encodeToJson(
                        DisplayDiagnosticsSnapshot(
                            mode = "background",
                            requested = DisplayRequestedSpec(1280, 720, 240, "preset"),
                            window = DisplayWindowInfo(displayId = 2, targetVisible = true),
                            touchMapping = DisplayTouchMappingInfo("display", "direct", true),
                            frameHealth = DisplayFrameHealthInfo("healthy"),
                            readyForBusinessInput = true,
                            creationPath = "surface_control",
                        ),
                    )
                    inputRecoveryDiagnosticsJsonResult = """{"l1ToL3RecoveryCount":5,"l1ToL3LastResult":"ok"}"""
                }
                val parsedBundle = TelemetryController.buildDisplayHealthProvider(FakePrivilegedServicePort(validService)).invoke("e2")
                assertNotNull(parsedBundle)
                assertEquals("surface_control", parsedBundle!!.display?.creationPath)
                assertEquals(5L, parsedBundle.inputRecovery?.l1ToL3RecoveryCount)

                // 3) sampleDisplayHealthSafe 真实阻塞型同步 IPC 超时 + 异常降级 + CancellationException 透传
                val blockingRelease = CountDownLatch(1)
                val finalizerBlocking = TelemetryReportFinalizer(
                    lock = Any(),
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    settings = FakeAppSettingsGateway(),
                    runtime = NoOpRuntime(),
                    metricsAccumulator = LiveRunMetricsAccumulator(),
                    diagnosticsStoreProvider = { null },
                    maskedScreenshotProvider = { null },
                    secrets = { emptyList() },
                    cachedSecretsProvider = { emptyList() },
                    clock = { 1_000L },
                    authoritativeSnapshotFlow = null,
                    backendProvider = { RemoteBackend.SHIZUKU },
                    fishingSessionsProvider = { _, _ -> emptyList() },
                    resolveTaskGroup = { "other" },
                    runsReporter = null,
                    consentSnapshotLocked = {
                        TelemetryConsentSnapshot(null, 0L, 0L, 0L, SupervisorJob())
                    },
                    displayHealthProvider = {
                        blockingRelease.await(3, TimeUnit.SECONDS)
                        null
                    },
                )
                val t0 = System.currentTimeMillis()
                val timedOut = finalizerBlocking.sampleDisplayHealthSafe("hang-run", timeoutMs = 80L)
                val elapsed = System.currentTimeMillis() - t0
                assertNull("Blocking IPC must time out cleanly to null", timedOut)
                assertTrue("Timeout must return promptly without waiting for blocking IPC (got ${elapsed}ms)", elapsed < 600L)
                // 单飞保护：前一个卡死探测仍在途时，二次调用直接短路返回 null
                assertNull(finalizerBlocking.sampleDisplayHealthSafe("hang-run-2", timeoutMs = 80L))
                blockingRelease.countDown()

                val finalizerErr = TelemetryReportFinalizer(
                    lock = Any(),
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    settings = FakeAppSettingsGateway(),
                    runtime = NoOpRuntime(),
                    metricsAccumulator = LiveRunMetricsAccumulator(),
                    diagnosticsStoreProvider = { null },
                    maskedScreenshotProvider = { null },
                    secrets = { emptyList() },
                    cachedSecretsProvider = { emptyList() },
                    clock = { 1_000L },
                    authoritativeSnapshotFlow = null,
                    backendProvider = { RemoteBackend.SHIZUKU },
                    fishingSessionsProvider = { _, _ -> emptyList() },
                    resolveTaskGroup = { "other" },
                    runsReporter = null,
                    consentSnapshotLocked = {
                        TelemetryConsentSnapshot(null, 0L, 0L, 0L, SupervisorJob())
                    },
                    displayHealthProvider = { throw IllegalStateException("binder dead") },
                )
                assertNull(finalizerErr.sampleDisplayHealthSafe("err-run"))

                val finalizerCancel = TelemetryReportFinalizer(
                    lock = Any(),
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    settings = FakeAppSettingsGateway(),
                    runtime = NoOpRuntime(),
                    metricsAccumulator = LiveRunMetricsAccumulator(),
                    diagnosticsStoreProvider = { null },
                    maskedScreenshotProvider = { null },
                    secrets = { emptyList() },
                    cachedSecretsProvider = { emptyList() },
                    clock = { 1_000L },
                    authoritativeSnapshotFlow = null,
                    backendProvider = { RemoteBackend.SHIZUKU },
                    fishingSessionsProvider = { _, _ -> emptyList() },
                    resolveTaskGroup = { "other" },
                    runsReporter = null,
                    consentSnapshotLocked = {
                        TelemetryConsentSnapshot(null, 0L, 0L, 0L, SupervisorJob())
                    },
                    displayHealthProvider = { throw CancellationException("cancelled") },
                )
                var cancelRethrown = false
                try {
                    finalizerCancel.sampleDisplayHealthSafe("cancel-run")
                } catch (_: CancellationException) {
                    cancelRethrown = true
                }
                assertTrue("CancellationException must be rethrown", cancelRethrown)

                // 4) begin() 晚到初始快照绝不覆写 TaskFinished 新快照；且 ExecutionFinished 悬挂任务也能正确装配 display_health & device_health
                val allowBeginTagsToFinish = CountDownLatch(1)
                val beginTagsEntered = CountDownLatch(1)
                val callSeq = AtomicInteger(0)
                val raceEvents = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
                val raceSettings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = true
                    runMode.value = RunMode.BACKGROUND
                }
                val raceController = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(sampleProject()),
                    settings = raceSettings,
                    runnerEvents = raceEvents,
                    scope = scope,
                    secrets = { emptyList() },
                    runtime = NoOpRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File("nonexistent") },
                    collectRunTags = {
                        beginTagsEntered.countDown()
                        allowBeginTagsToFinish.await(3, TimeUnit.SECONDS)
                        mapOf("resolution" to "1280x720")
                    },
                    ioDispatcher = Dispatchers.IO,
                    httpClient = newHttpClient(),
                    anonIdProvider = { fakeAnonId },
                    deviceMetricsSampler = {
                        DeviceRuntimeMetricsSnapshot(
                            thermalStatus = "SEVERE",
                            batteryTempC = 43.0f,
                            batteryPct = 51,
                            charging = false,
                            lowMemory = true,
                        )
                    },
                    displayHealthProvider = {
                        val n = callSeq.incrementAndGet()
                        when (n) {
                            1 -> DisplayHealthRawSnapshot(
                                inputRecovery = InputRecoveryDiagnosticsSnapshot(
                                    l1ToL3LastResult = "newer_task0",
                                    l1ToL3RecoveryCount = 7L,
                                ),
                            )
                            2 -> DisplayHealthRawSnapshot(
                                inputRecovery = InputRecoveryDiagnosticsSnapshot(
                                    l1ToL3LastResult = "stale_begin_s1",
                                    l1ToL3RecoveryCount = 1L,
                                ),
                            )
                            else -> null // 悬挂任务 1 自身采样超时/为空，应继承任务 0 的新快照而非被 begin 的旧快照覆写
                        }
                    },
                    ingestBaseUrlOverride = server.baseUrl,
                    runsRetryDelayMs = 10L,
                )
                raceController.setup()
                assertTrue(awaitCondition { raceController.currentActive() != null })

                val dummyPlan = RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.4.13",
                    controller = ControllerDefinition(
                        name = "petit_android",
                        type = "Adb",
                        label = "Android",
                    ),
                    resource = ResourceDefinition(
                        name = "default",
                        paths = emptyList(),
                        label = "Default",
                    ),
                    runConfigurationId = RunConfigurationId("cfg-race"),
                    tasks = emptyList(),
                )
                raceController.begin("run-race", dummyPlan)
                assertTrue(beginTagsEntered.await(2, TimeUnit.SECONDS))

                // 任务 0 正常结束（拿到第 1 次探测 newer_task0, count=7）
                raceEvents.emit(RunnerEventEnvelope("run-race", "T0", RunnerEvent.Progress("PetitAutoWoodcutting", 0, 2, "r0", 1)))
                raceEvents.emit(RunnerEventEnvelope("run-race", "T0", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "r0", taskAttempt = 1)))
                assertTrue(awaitCondition { callSeq.get() >= 1 })

                // 放行晚到的 begin() 协程（拿到第 2 次探测 stale_begin_s1, count=1），不应覆写已更新的 newer_task0
                allowBeginTagsToFinish.countDown()
                assertTrue(awaitCondition { callSeq.get() >= 2 })
                Thread.sleep(60L)

                // 任务 1 启动后被 WATCHDOG 悬挂中断（第 3 次探测返回 null -> 应继承 newer_task0 且携带 device_health）
                raceEvents.emit(RunnerEventEnvelope("run-race", "T1", RunnerEvent.Progress("PetitAutoWoodcutting", 1, 2, "r1", 1)))
                raceEvents.emit(
                    RunnerEventEnvelope(
                        "run-race",
                        "T1",
                        RunnerEvent.ExecutionFinished(
                            ExecutionResult.Cancelled(
                                taskResults = emptyList(),
                                errorCode = "WATCHDOG",
                                stopOrigin = StopOrigin.WATCHDOG,
                            ),
                        ),
                    ),
                )

                assertTrue(
                    "Expected both task 0 and dangling task 1 to be reported",
                    awaitCondition(timeoutMs = 5_000L) {
                        server.requests.sumOf { req ->
                            Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject["runs"]!!.jsonArray.size
                        } >= 2
                    },
                )
                val allRaceRuns = server.requests.flatMap { req ->
                    Json.parseToJsonElement(gunzipUtf8(req.rawBody)).jsonObject["runs"]!!.jsonArray.map { it.jsonObject }
                }.associateBy { it["run_id"]!!.jsonPrimitive.content }

                val danglingRun = allRaceRuns["run-race#1"]!!
                assertEquals("interrupted", danglingRun["outcome"]!!.jsonPrimitive.content)
                val danglingDh = danglingRun["display_health"]!!.jsonObject
                assertEquals("newer_task0", danglingDh["l1_to_l3_last_result"]!!.jsonPrimitive.content)
                assertEquals(7, danglingDh["l1_to_l3_recovery_count"]!!.jsonPrimitive.int)
                val danglingDev = danglingRun["device_health"]!!.jsonObject
                assertEquals("severe", danglingDev["thermal_status"]!!.jsonPrimitive.content)
                assertEquals(true, danglingDev["low_memory"]!!.jsonPrimitive.boolean)
            } finally {
                scope.cancel()
                server.close()
            }
        }
}
