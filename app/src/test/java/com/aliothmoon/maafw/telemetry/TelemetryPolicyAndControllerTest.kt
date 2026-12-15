package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.update.UpdateChannel
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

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
}
