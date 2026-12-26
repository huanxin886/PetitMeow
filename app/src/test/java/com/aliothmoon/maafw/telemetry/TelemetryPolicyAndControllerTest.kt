package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpServer
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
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
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlin.io.path.createTempDirectory

@OptIn(ExperimentalCoroutinesApi::class)
class TelemetryPolicyAndControllerTest {

    private val selfHostPmkDsn =
        "https://pmk_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1"
    private val selfHostHexDsn =
        "https://0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1"
    private val sentryDsn =
        "https://0123456789abcdef0123456789abcdef@o4512555836047360.ingest.us.sentry.io/4512555853873152"
    private val glitchTipDsn = "https://0123456789abcdef@glitchtip.example.org:8443/7"

    private class RecordingRuntime : TelemetryRuntime {
        val inits = mutableListOf<ActiveTelemetry>()
        val secondaryStates = mutableListOf<Boolean>()
        var closes = 0
        var offlinePurges = 0
        val events = mutableListOf<SentryEvent>()
        val breadcrumbs = mutableListOf<Breadcrumb>()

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

        override fun purgeOfflineCache() {
            offlinePurges++
        }

        override fun endSessionAndClose() {
            closes++
        }

        override fun startTransaction(name: String, op: String): ISpan = NoOpSpan.getInstance()
        override fun setTag(key: String, value: String) = Unit
        override fun addBreadcrumb(breadcrumb: Breadcrumb) {
            breadcrumbs += breadcrumb
        }

        override fun captureEvent(event: SentryEvent): String {
            events += event
            return event.eventId.toString()
        }

        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }

    private fun readyProject(telemetry: TelemetryDefinition?): ProjectState.Ready =
        ProjectState.Ready(
            definition = ProjectDefinition(
                name = "PetitMeow",
                version = "0.2.0",
                telemetry = telemetry,
                tasks = emptyList(),
                groups = emptyList(),
                options = emptyMap(),
                resources = emptyList(),
                controllers = emptyList(),
                templates = emptyList(),
            ),
            diagnostics = emptyList(),
        )

    private fun TestScope.newController(
        projectState: MutableStateFlow<ProjectState>,
        settings: FakeAppSettingsGateway,
        runtime: RecordingRuntime,
        trustedDomains: Set<String> = TelemetryPolicy.DEFAULT_TRUSTED_DOMAINS + "glitchtip.example.org",
    ): TelemetryController = TelemetryController(
        projectState = projectState,
        settings = settings,
        runnerEvents = MutableSharedFlow<RunnerEventEnvelope>(),
        scope = backgroundScope,
        secrets = { emptyList() },
        runtime = runtime,
        logSources = { emptyList() },
        crashDir = { File("nonexistent") },
        collectRunTags = { emptyMap() },
        buildProjectVersion = "0.2.0",
        clientAppVersion = "0.2.0",
        clientBuildType = "debug",
        trustedDomains = trustedDomains,
    )

    @Test
    fun `dsn validator accepts self-host pmk and 16-64 hex HTTPS DSNs and rejects invalid ones`() {
        assertTrue(TelemetryPolicy.isValidDsn(selfHostPmkDsn))
        assertTrue(TelemetryPolicy.isValidDsn(selfHostHexDsn))
        assertTrue(TelemetryPolicy.isValidDsn(sentryDsn))
        assertTrue(TelemetryPolicy.isValidDsn(glitchTipDsn))
        assertTrue(TelemetryPolicy.isValidDsn("https://ABCDEF0123456789@errors.selfhost.local/12"))

        val parsed = TelemetryPolicy.parseEndpoint(selfHostPmkDsn)
        assertNotNull(parsed)
        assertEquals("pmk_0123456789abcdef0123456789abcdef", parsed!!.ingestKey)
        assertEquals("https://telemetry.petitmeow.cn", parsed.baseUrl)
        assertEquals("telemetry.petitmeow.cn", parsed.host)
        assertEquals("1", parsed.projectId)

        val parsedWithPort = TelemetryPolicy.parseEndpoint(glitchTipDsn)
        assertNotNull(parsedWithPort)
        assertEquals("0123456789abcdef", parsedWithPort!!.ingestKey)
        assertEquals("https://glitchtip.example.org:8443", parsedWithPort.baseUrl)
        assertEquals("7", parsedWithPort.projectId)

        assertFalse(TelemetryPolicy.isValidDsn(null))
        assertFalse(TelemetryPolicy.isValidDsn(""))
        assertFalse(TelemetryPolicy.isValidDsn("   "))
        assertFalse(TelemetryPolicy.isValidDsn("http://pmk_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1"))
        assertFalse(TelemetryPolicy.isValidDsn("http://0123456789abcdef@glitchtip.example.org/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://ABCDEF01@errors.selfhost.local/12"))
        assertFalse(TelemetryPolicy.isValidDsn("https://PMK_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef@telemetry.petitmeow.cn/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://evil_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://not-hex!@o1.ingest.sentry.io/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://0123456789abcdef@o1.ingest.sentry.io/abc"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1?a=1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1#frag"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@10.0.0.1/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@192.168.1.1/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@172.16.0.1/1"))
        assertFalse(TelemetryPolicy.isValidDsn("https://github.com/huanxin886/PetitMeow"))
    }

    @Test
    fun `never initializes by default when telemetryEnabled is false even with valid DSN`() =
        runTest(UnconfinedTestDispatcher()) {
            val settings = FakeAppSettingsGateway()
            assertFalse("Default fake telemetryEnabled must be false", settings.telemetryEnabled.value)

            val project = MutableStateFlow<ProjectState>(
                readyProject(
                    TelemetryDefinition(
                        dsn = sentryDsn,
                        tracing = false,
                        tracesSampleRate = 0.0,
                        failureAttachmentsSampleRate = 0.0,
                        environment = "production",
                    ),
                ),
            )
            val runtime = RecordingRuntime()
            val controller = newController(project, settings, runtime)
            controller.setup()
            advanceUntilIdle()

            assertTrue(runtime.inits.isEmpty())
            assertEquals(0, runtime.closes)
            assertTrue("NET-02: cold start while disabled should purge any stale offline cache", runtime.offlinePurges >= 1)
            assertNull(controller.currentActive())
        }

    @Test
    fun `waits for settings loaded and closes immediately when toggled off`() =
        runTest(UnconfinedTestDispatcher()) {
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = false
                telemetryEnabled.value = true
            }
            val project = MutableStateFlow<ProjectState>(
                readyProject(
                    TelemetryDefinition(
                        dsn = sentryDsn,
                        tracing = false,
                        tracesSampleRate = 0.0,
                        // 即使 PI 声明 1.0，本地策略也强制零截图附件
                        failureAttachmentsSampleRate = 1.0,
                        environment = "production",
                    ),
                ),
            )
            val runtime = RecordingRuntime()
            val controller = newController(project, settings, runtime)
            controller.setup()
            advanceUntilIdle()

            // 设置尚未读盘前绝不初始化
            assertTrue(runtime.inits.isEmpty())

            // 读盘完成后才按 opt-in 状态初始化
            settings.loaded.value = true
            advanceUntilIdle()

            assertEquals(1, runtime.inits.size)
            val active = controller.currentActive()
            assertNotNull(active)
            assertEquals(sentryDsn, active!!.dsn)
            assertEquals(0.0, active.tracesSampleRate, 0.0)
            assertFalse(active.tracing)
            assertFalse(active.failureAttachmentsEnabled)
            assertFalse(active.sendDefaultPii)
            assertFalse(active.attachScreenshot)
            assertFalse(active.attachViewHierarchy)

            // 用户关闭开关 -> 立即 endSession + close
            settings.setTelemetryEnabled(false)
            advanceUntilIdle()

            assertEquals(1, runtime.closes)
            assertNull(controller.currentActive())

            // 切换到 GlitchTip DSN 并重新开启 -> 再次初始化
            project.value = readyProject(
                TelemetryDefinition(
                    dsn = glitchTipDsn,
                    tracing = false,
                    tracesSampleRate = 0.0,
                    failureAttachmentsSampleRate = 0.0,
                    environment = null,
                ),
            )
            settings.setUpdateChannel(UpdateChannel.BETA)
            settings.setTelemetryEnabled(true)
            advanceUntilIdle()

            assertEquals(2, runtime.inits.size)
            assertEquals(glitchTipDsn, runtime.inits.last().dsn)
            assertEquals("beta", runtime.inits.last().environment)
        }

    @Test
    fun `never initializes when dsn is missing or invalid even if enabled`() =
        runTest(UnconfinedTestDispatcher()) {
            val settings = FakeAppSettingsGateway().apply { telemetryEnabled.value = true }
            val project = MutableStateFlow<ProjectState>(readyProject(null))
            val runtime = RecordingRuntime()
            val controller = newController(project, settings, runtime)
            controller.setup()
            advanceUntilIdle()

            assertTrue(runtime.inits.isEmpty())

            project.value = readyProject(
                TelemetryDefinition(dsn = "http://01234567@insecure.example/1"),
            )
            advanceUntilIdle()

            assertTrue(runtime.inits.isEmpty())
            assertNull(controller.currentActive())
        }

    @Test
    fun `M-01 toggling secondary optimization switch never closes or restarts main Sentry SDK`() =
        runTest(UnconfinedTestDispatcher()) {
            val settings = FakeAppSettingsGateway().apply {
                loaded.value = true
                telemetryEnabled.value = true
            }
            val project = MutableStateFlow<ProjectState>(
                readyProject(
                    TelemetryDefinition(
                        dsn = sentryDsn,
                        tracing = false,
                        tracesSampleRate = 0.0,
                        failureAttachmentsSampleRate = 0.0,
                        environment = "production",
                    ),
                ),
            )
            val runtime = RecordingRuntime()
            val controller = newController(project, settings, runtime)
            controller.setup()
            advanceUntilIdle()

            assertEquals(1, runtime.inits.size)
            assertEquals(0, runtime.closes)
            assertFalse(controller.currentActive()!!.attachMaskedScreenshot)

            // Repeatedly toggling secondary switch MUST NOT close or re-init main Sentry SDK
            settings.setTelemetryAttachScreenshots(true)
            advanceUntilIdle()
            assertEquals(1, runtime.inits.size)
            assertEquals(0, runtime.closes)
            assertEquals(listOf(true), runtime.secondaryStates)
            assertTrue(controller.currentActive()!!.attachMaskedScreenshot)

            settings.setTelemetryAttachScreenshots(false)
            advanceUntilIdle()
            assertEquals(1, runtime.inits.size)
            assertEquals(0, runtime.closes)
            assertEquals(listOf(true, false), runtime.secondaryStates)
            assertFalse(controller.currentActive()!!.attachMaskedScreenshot)

            settings.setTelemetryAttachScreenshots(true)
            advanceUntilIdle()
            assertEquals(1, runtime.inits.size)
            assertEquals(0, runtime.closes)
            assertEquals(listOf(true, false, true), runtime.secondaryStates)

            // Turning OFF main switch closes Sentry once and atomically revokes secondary toggle
            settings.setTelemetryEnabled(false)
            advanceUntilIdle()
            assertEquals(1, runtime.closes)
            assertNull(controller.currentActive())
            assertFalse(settings.telemetryAttachScreenshots.value)
        }

    @Test
    fun `M-01 cacheDir manager reuses single fixed directory and cleans up without UUID leaks`() {
        val fakeCacheRoot = kotlin.io.path.createTempDirectory("telemetry-cache-test").toFile()
        try {
            // Simulate legacy random UUID directory left over from old builds
            val legacy = File(fakeCacheRoot, "petit_text_only_1234-5678").apply { mkdirs() }
            File(legacy, "stale.tmp").writeText("old")

            val d1 = TelemetryCacheDir.prepare(fakeCacheRoot)
            val d2 = TelemetryCacheDir.prepare(fakeCacheRoot)
            assertEquals(d1.absolutePath, d2.absolutePath)
            assertEquals(TelemetryCacheDir.SUBDIR_NAME, d1.name)
            assertFalse("Legacy UUID dir must be swept", legacy.exists())

            // NET-02: 模拟离线信封缓存文件；purgeOfflineEnvelopes 清空信封且保留目录本身
            val staleEnv = File(d1, "envelope.bin").apply { writeBytes(byteArrayOf(1, 2, 3)) }
            val outboxDir = File(d1, "outbox").apply { mkdirs() }
            File(outboxDir, "cached_img.envelope").writeBytes(byteArrayOf(4, 5, 6))
            assertTrue(staleEnv.isFile)
            val purged = TelemetryCacheDir.purgeOfflineEnvelopes(fakeCacheRoot)
            assertTrue("Expected purged offline envelope entries >= 2, got $purged", purged >= 2)
            assertTrue("Fixed cache dir stays usable while Sentry remains open", d1.isDirectory)
            assertTrue("No offline envelope files may remain after purge", d1.listFiles().orEmpty().isEmpty())

            // NET-02: 再次 prepare（模拟异常崩溃重启）也会先清掉任何遗留离线信封，禁止重放旧含图信封
            File(d1, "stale_from_crash.envelope").writeBytes(byteArrayOf(7, 8))
            TelemetryCacheDir.prepare(fakeCacheRoot)
            assertTrue("prepare() must purge stale envelopes before Sentry init", d1.listFiles().orEmpty().isEmpty())

            File(d1, "envelope.bin").writeBytes(byteArrayOf(1, 2, 3))
            val childrenBeforeClose = fakeCacheRoot.listFiles()?.map { it.name }.orEmpty()
            assertEquals(listOf(TelemetryCacheDir.SUBDIR_NAME), childrenBeforeClose)

            TelemetryCacheDir.cleanup(fakeCacheRoot)
            assertFalse("Fixed cache dir must be cleaned on close", d1.exists())
            assertTrue("Zero leaked directories may remain in cacheDir", fakeCacheRoot.listFiles().orEmpty().isEmpty())
        } finally {
            fakeCacheRoot.deleteRecursively()
        }
    }

    @Test
    fun `M-05 trusted domain allowlist accepts petitmeow, Sentry and GlitchTip while rejecting untrusted or loopback DSNs`() {
        val defaultDomains = TelemetryPolicy.DEFAULT_TRUSTED_DOMAINS
        assertTrue(TelemetryPolicy.isTrustedDsn(selfHostPmkDsn, defaultDomains))
        assertTrue(TelemetryPolicy.isTrustedDsn(selfHostHexDsn, defaultDomains))
        assertTrue(TelemetryPolicy.isTrustedDsn(sentryDsn, defaultDomains))
        assertTrue(TelemetryPolicy.isTrustedDsn("https://0123456789abcdef@app.glitchtip.com/42", defaultDomains))
        assertFalse(
            "Untrusted arbitrary third-party host must be rejected",
            TelemetryPolicy.isTrustedDsn("https://pmk_0123456789abcdef0123456789abcdef@evil.untrusted.invalid/1", defaultDomains),
        )
        assertFalse(
            "Suffix spoofed host must be rejected",
            TelemetryPolicy.isTrustedDsn("https://pmk_0123456789abcdef0123456789abcdef@fakepetitmeow.cn/1", defaultDomains),
        )
        assertFalse(
            "Loopback DSN must be rejected",
            TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@127.0.0.1/1"),
        )
        assertFalse(
            "Localhost DSN must be rejected",
            TelemetryPolicy.isValidDsn("https://pmk_0123456789abcdef0123456789abcdef@localhost/1"),
        )

        // Configurable allowlist enables switching to self-hosted GlitchTip without hardcoded single DSN
        val customAllowlist = defaultDomains + TelemetryPolicy.parseTrustedDomains("glitchtip.example.org, errors.myteam.io")
        assertTrue(TelemetryPolicy.isTrustedDsn(glitchTipDsn, customAllowlist))
        assertTrue(TelemetryPolicy.isTrustedDsn("https://0123456789abcdef@sub.errors.myteam.io/9", customAllowlist))
        assertFalse(TelemetryPolicy.isTrustedDsn("https://0123456789abcdef@fakeglitchtip.example.org/9", customAllowlist))
    }

    @Test
    fun `telemetry controller samples device metrics at run boundaries and computes appLogDropped delta`() =
        runTest(UnconfinedTestDispatcher()) {
            val tempRoot = createTempDirectory("telemetry-controller-metrics").toFile()
            try {
                val store = RunDiagnosticsStore(File(tempRoot, "runs"))
                val events = MutableSharedFlow<RunnerEventEnvelope>()
                val settings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = false
                }
                val aggregator = RunProgressAggregator(appSessionId = "app-wire-1")
                val samplerCalls = AtomicInteger(0)
                val startSnap = DeviceRuntimeMetricsSnapshot(
                    batteryPct = 90,
                    charging = true,
                    batteryTempC = 34.0f,
                    thermalStatus = "NONE",
                    availMemMb = 3072L,
                    lowMemory = false,
                )
                val endSnap = DeviceRuntimeMetricsSnapshot(
                    batteryPct = 84,
                    charging = false,
                    batteryTempC = 40.5f,
                    thermalStatus = "LIGHT",
                    availMemMb = 2400L,
                    lowMemory = false,
                )
                val totalAppLogDropped = AtomicLong(10L)

                val controller = TelemetryController(
                    projectState = MutableStateFlow<ProjectState>(readyProject(null)),
                    settings = settings,
                    runnerEvents = events,
                    scope = backgroundScope,
                    secrets = { emptyList() },
                    runtime = RecordingRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File(tempRoot, "crash") },
                    collectRunTags = { emptyMap() },
                    diagnosticsStoreProvider = { store },
                    authoritativeSnapshotFlow = aggregator.snapshot,
                    ioDispatcher = UnconfinedTestDispatcher(testScheduler),
                    deviceMetricsSampler = {
                        when (samplerCalls.incrementAndGet()) {
                            1 -> startSnap
                            2 -> endSnap
                            else -> endSnap.copy(batteryPct = 70)
                        }
                    },
                    appLogDroppedProvider = { totalAppLogDropped.get() },
                )
                controller.setup()
                advanceUntilIdle()

                // 1) 多任务运行：起止边界各采样 1 次（总计 2 次，零轮询），写入结束态 6 字段 + 增量 appLogDropped(17-10=7)
                val run1 = "run-metrics-1"
                aggregator.beginRun(
                    executionId = run1,
                    attemptId = "att-1",
                    plannedTasks = listOf(
                        PlannedTaskSpec("t1", "TaskA", "Task A"),
                        PlannedTaskSpec("t2", "TaskB", "Task B"),
                    ),
                )
                controller.begin(run1, mockk<RunPlan>(relaxed = true))
                events.emit(RunnerEventEnvelope(run1, "Task A", RunnerEvent.Progress("TaskA", 0, 2, "t1", 1)))
                events.emit(RunnerEventEnvelope(run1, "Task A", RunnerEvent.TaskFinished(0, success = true, taskInstanceId = "t1", taskAttempt = 1)))
                events.emit(RunnerEventEnvelope(run1, "Task B", RunnerEvent.Progress("TaskB", 1, 2, "t2", 1)))
                totalAppLogDropped.set(17L)
                events.emit(RunnerEventEnvelope(run1, "Task B", RunnerEvent.TaskFinished(1, success = true, taskInstanceId = "t2", taskAttempt = 1)))
                events.emit(RunnerEventEnvelope(run1, "Task B", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
                advanceUntilIdle()

                assertEquals("Device metrics sampler must be called strictly at start and end boundaries", 2, samplerCalls.get())
                val persistedBeforeAuth = store.loadReport(run1)!!
                assertEquals(84, persistedBeforeAuth.batteryPct)
                assertEquals(false, persistedBeforeAuth.charging)
                assertEquals(40.5f, persistedBeforeAuth.batteryTempC!!, 1e-4f)
                assertEquals("LIGHT", persistedBeforeAuth.thermalStatus)
                assertEquals(2400L, persistedBeforeAuth.availMemMb)
                assertEquals(false, persistedBeforeAuth.lowMemory)
                assertEquals(7L, persistedBeforeAuth.appLogDropped)

                // 随后权威快照落终态并携带 droppedNonCriticalCount = 6L -> 对账后 8 字段全部齐全
                aggregator.onTaskStarted(run1, "t1", 1)
                aggregator.onTaskSettled(run1, "t1", 1, TaskLifecycleStatus.SUCCEEDED, "e1", "done")
                aggregator.onTaskStarted(run1, "t2", 1)
                aggregator.onTaskSettled(run1, "t2", 1, TaskLifecycleStatus.SUCCEEDED, "e2", "done")
                aggregator.updateDiagnosticsHealth(DiagnosticsHealth(degraded = true, droppedNonCriticalCount = 6L))
                aggregator.endRun(run1, SessionOutcome.COMPLETED)
                advanceUntilIdle()

                val reconciledReport = store.loadReport(run1)!!
                assertEquals(84, reconciledReport.batteryPct)
                assertEquals(false, reconciledReport.charging)
                assertEquals(40.5f, reconciledReport.batteryTempC!!, 1e-4f)
                assertEquals("LIGHT", reconciledReport.thermalStatus)
                assertEquals(2400L, reconciledReport.availMemMb)
                assertEquals(false, reconciledReport.lowMemory)
                assertEquals(7L, reconciledReport.appLogDropped)
                assertEquals(6L, reconciledReport.droppedNonCriticalLogs)

                // 2) 第二轮未发生新增丢弃（甚至计数回落）-> appLogDropped 为 null（严禁负值或写入 0 噪音）
                val run2 = "run-metrics-2"
                controller.begin(run2, mockk<RunPlan>(relaxed = true))
                totalAppLogDropped.set(3L)
                events.emit(RunnerEventEnvelope(run2, "Task A", RunnerEvent.ExecutionFinished(ExecutionResult.Completed(emptyList()))))
                advanceUntilIdle()

                assertEquals(4, samplerCalls.get())
                val report2 = store.loadReport(run2)!!
                assertEquals(70, report2.batteryPct)
                assertNull(report2.appLogDropped)
            } finally {
                tempRoot.deleteRecursively()
            }
        }

    @Test
    fun `telemetry controller wires uploadGate into optimize image uploader pausing and resuming cleanly`() =
        runBlocking {
            val requestPaths = CopyOnWriteArrayList<String>()
            val executor = Executors.newCachedThreadPool()
            val server = HttpServer.create(InetSocketAddress(InetAddress.getLoopbackAddress(), 0), 0).apply {
                this.executor = executor
                createContext("/") { exchange ->
                    exchange.requestBody.use { it.readBytes() }
                    requestPaths += exchange.requestURI.rawPath
                    val resp = """{"ok":true}""".toByteArray(Charsets.UTF_8)
                    exchange.sendResponseHeaders(202, resp.size.toLong())
                    exchange.responseBody.use { it.write(resp) }
                }
                start()
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val baseUrl = "http://127.0.0.1:${server.address.port}"
                val settings = FakeAppSettingsGateway().apply {
                    loaded.value = true
                    telemetryEnabled.value = true
                    telemetryAttachScreenshots.value = true
                }
                val project = MutableStateFlow<ProjectState>(
                    readyProject(
                        TelemetryDefinition(
                            dsn = selfHostPmkDsn,
                            tracing = false,
                            tracesSampleRate = 0.0,
                            failureAttachmentsSampleRate = 0.0,
                            environment = "production",
                        ),
                    ),
                )
                val gateCalls = AtomicInteger(0)
                val gateDecision = AtomicReference(UploadGateDecision.pause(UploadGatePauseReason.CELLULAR_OR_METERED))
                val httpClient = HttpClientHelper(
                    OkHttpClient.Builder()
                        .connectTimeout(2, TimeUnit.SECONDS)
                        .readTimeout(2, TimeUnit.SECONDS)
                        .writeTimeout(2, TimeUnit.SECONDS)
                        .build(),
                )
                val controller = TelemetryController(
                    projectState = project,
                    settings = settings,
                    runnerEvents = MutableSharedFlow(),
                    scope = scope,
                    secrets = { emptyList() },
                    runtime = RecordingRuntime(),
                    logSources = { emptyList() },
                    crashDir = { File("nonexistent") },
                    collectRunTags = { emptyMap() },
                    trustedDomains = TelemetryPolicy.DEFAULT_TRUSTED_DOMAINS,
                    ioDispatcher = Dispatchers.IO,
                    httpClient = httpClient,
                    anonIdProvider = { "a".repeat(64) },
                    ingestBaseUrlOverride = baseUrl,
                    optimizeMinSendIntervalMs = 0L,
                    optimizeRetryDelayMs = 10L,
                    uploadGate = OptimizeUploadGate {
                        gateCalls.incrementAndGet()
                        gateDecision.get()
                    },
                )
                controller.setup()

                fun awaitCondition(timeoutMs: Long = 3_000L, predicate: () -> Boolean): Boolean {
                    val deadline = System.nanoTime() + timeoutMs * 1_000_000L
                    while (!predicate() && System.nanoTime() < deadline) {
                        Thread.sleep(15L)
                    }
                    return predicate()
                }

                assertTrue(awaitCondition { controller.currentActive()?.attachMaskedScreenshot == true })

                // 门禁暂停态：入队成功、仅评估 1 次（零空转死循环）、不发请求、帧保留在队列
                assertTrue(
                    controller.enqueueOptimizeImage(
                        OptimizeImageItem(
                            runId = "run-gate-wire",
                            category = "fishing",
                            imageBytes = byteArrayOf(0x01, 0x02, 0x03, 0x04),
                        ),
                    ),
                )
                assertTrue(awaitCondition { gateCalls.get() >= 1 && !controller.hasActiveOptimizeImageUpload() })
                Thread.sleep(60L)
                assertEquals("Paused gate must not spin-loop", 1, gateCalls.get())
                assertEquals(1, controller.pendingOptimizeImagesCount())
                assertTrue(requestPaths.isEmpty())

                // 门禁放行后追加第 2 帧 -> 两帧按序通过通道 3 完成直传
                gateDecision.set(UploadGateDecision.ALLOW)
                assertTrue(
                    controller.enqueueOptimizeImage(
                        OptimizeImageItem(
                            runId = "run-gate-wire",
                            category = "fishing",
                            imageBytes = byteArrayOf(0x05, 0x06, 0x07, 0x08),
                        ),
                    ),
                )
                assertTrue(awaitCondition { requestPaths.size == 2 && controller.pendingOptimizeImagesCount() == 0 })
                assertEquals(
                    listOf(OptimizeImageUploader.OPTIMIZE_IMAGE_PATH, OptimizeImageUploader.OPTIMIZE_IMAGE_PATH),
                    requestPaths.toList(),
                )
            } finally {
                scope.cancel()
                server.stop(0)
                executor.shutdownNow()
            }
        }
}
