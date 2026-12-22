package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.domain.EventNotificationLevel
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.ExternalNotificationService
import com.aliothmoon.maafw.notification.ManualTestReceiptTracker
import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.notification.NotificationEffect
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.NotificationSettingsViewModel
import com.aliothmoon.maafw.notification.RunEventNotifier
import com.aliothmoon.maafw.notification.StarOrderReminderScheduler
import com.aliothmoon.maafw.notification.StarOrderReminderState
import com.aliothmoon.maafw.notification.live.LiveBackend
import com.aliothmoon.maafw.notification.live.LiveCapabilityProbe
import com.aliothmoon.maafw.notification.live.RunNotificationTester
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandHandler
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayState
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.qqbot.QqBotTokenManager
import com.aliothmoon.maafw.notification.remote.DiscordCommandListener
import com.aliothmoon.maafw.notification.remote.KookCommandListener
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.notification.remote.TelegramCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionController
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionSnapshot
import com.aliothmoon.maafw.notification.remote.wechat.WeChatUpdatesResult
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.IOException
import java.time.ZoneOffset
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/**
 * Phase U4 双盲审回归单测（纯 JVM JUnit，覆盖 #358 全部 P1/P2/P3 修复项）。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU4AuditRegressionTest {

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    private class PassCipher : SecretCipher {
        override fun encrypt(plaintext: String): String = "enc:$plaintext"
        override fun decrypt(sealed: String): String = sealed.removePrefix("enc:")
    }

    private fun jsonResponse(url: String, code: Int, body: String): Response = Response.Builder()
        .request(Request.Builder().url(url).build())
        .protocol(Protocol.HTTP_1_1)
        .code(code)
        .message("OK")
        .body(body.toResponseBody("application/json; charset=utf-8".toMediaType()))
        .build()

    private fun noopWsSession(onSend: (String) -> Unit = {}): BotWebSocketSession = object : BotWebSocketSession {
        override fun send(text: String): Boolean {
            onSend(text)
            return true
        }
        override fun close(code: Int, reason: String): Boolean = true
        override fun cancel() = Unit
    }

    private fun stubSettingsManager(
        flow: MutableStateFlow<NotificationSettings>,
        currentDelayMs: Long = 0L,
    ): NotificationSettingsManager = mockk {
        every { settings } returns flow
        coEvery { current() } coAnswers {
            if (currentDelayMs > 0L) delay(currentDelayMs)
            flow.value
        }
        coEvery { update(any<(NotificationSettings) -> NotificationSettings>()) } answers {
            val transform = firstArg<(NotificationSettings) -> NotificationSettings>()
            flow.value = transform(flow.value)
        }
    }

    private fun stubStatusProvider(): BotStatusProvider = BotStatusProvider(
        progressSnapshotProvider = {
            AuthoritativeRunSnapshot(
                appSessionId = "s-u4-audit",
                executionId = null,
                sessionPhase = SessionLifecyclePhase.IDLE,
                sessionOutcome = SessionOutcome.COMPLETED,
            )
        },
        runnerStateProvider = { RunnerState() },
        liveMetricsProvider = { LiveRunMetricsSnapshot.EMPTY },
        fishingLedgerProvider = { FishingLedgerSnapshot.EMPTY },
        backendProvider = { RemoteBackend.SHIZUKU },
        effectiveRunModeProvider = { RunMode.BACKGROUND },
        privilegedStateProvider = { PrivilegedServiceState.Connected },
        latestDiagnosticReportProvider = { null },
        zoneId = ZoneOffset.UTC,
    )

    @Test
    fun `stopAllListenersByUser disables listeners without breaking same-process re-enable`() = runTest {
        val testDispatcher = UnconfinedTestDispatcher(testScheduler)
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102999",
                qqBotCommandListenerEnabled = "true",
                wechatCommandListenerEnabled = "true",
                wechatApiBaseUrl = "https://claw.example.test",
                telegramCommandListenerEnabled = "true",
                telegramBotToken = "tg-tok-1",
            ),
        )
        val settingsManager = stubSettingsManager(settingsFlow)

        val qqSecretStore = QqBotSecretStore(InMemoryKeyValueStore(), PassCipher()).apply { setAppSecret("qq-secret-1") }
        val qqHttp = mockk<HttpClientHelper> {
            coEvery { post(match { it.endsWith("/app/getAppAccessToken") }, any(), any(), any()) } answers {
                jsonResponse("https://bots.qq.com/app/getAppAccessToken", 200, """{"access_token":"tok_1","expires_in":7200}""")
            }
            coEvery { get(match { it.endsWith("/gateway") }, any(), any()) } answers {
                jsonResponse("https://api.sgroup.qq.com/gateway", 200, """{"url":"wss://qq.test/ws"}""")
            }
        }
        val qqWsSessions = CopyOnWriteArrayList<BotWebSocketListener>()
        val qqWsConnector = object : BotWebSocketConnector {
            override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession {
                qqWsSessions += listener
                return noopWsSession()
            }
        }
        val fgsStopCount = AtomicInteger(0)
        val fgsBridge = object : BotForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() { fgsStopCount.incrementAndGet() }
        }
        val qqTokenMgr = QqBotTokenManager(qqHttp)
        val qqApi = QqBotApiClient(qqHttp, qqTokenMgr)
        val qqManager = QqBotGatewayManager(
            settingsManager = settingsManager,
            secretStore = qqSecretStore,
            tokenManager = qqTokenMgr,
            apiClient = qqApi,
            commandHandler = QqBotCommandHandler(qqApi, stubStatusProvider(), "0.4.0-audit"),
            wsConnector = qqWsConnector,
            foregroundBridge = fgsBridge,
            appScope = backgroundScope,
            ioDispatcher = testDispatcher,
            delayFn = { ms -> delay(ms) },
            isAppShuttingDown = { false },
        )

        val wxSecretStore = WeChatSecretStore(InMemoryKeyValueStore(), PassCipher()).apply { setBotToken("wx-tok-1") }
        val wxApi = mockk<WeChatClawBotApiClient> {
            coEvery { fetchUpdates(any(), any(), any()) } returns WeChatUpdatesResult(ok = true, nextCursor = "c1", httpCode = 200)
        }
        val engine = RemoteCommandEngine(stubStatusProvider(), NoOpBotControlPort, "0.4.0-audit")
        val wxListener = WeChatCommandListener(
            apiClient = wxApi,
            secretStore = wxSecretStore,
            settingsManager = settingsManager,
            engine = engine,
            appScope = backgroundScope,
            pollIntervalMs = 10_000L,
            jitterRatio = 0.0,
        )

        val tgPollCount = AtomicInteger(0)
        val tgHttp = mockk<HttpClientHelper> {
            coEvery { post(any(), any(), any(), any()) } answers {
                jsonResponse("https://api.telegram.org/bot/setMyCommands", 200, """{"ok":true}""")
            }
            coEvery { get(any(), any(), any()) } coAnswers {
                if (tgPollCount.incrementAndGet() % 2 == 0) delay(60_000L)
                jsonResponse("https://api.telegram.org/bot/getUpdates", 200, """{"ok":true,"result":[]}""")
            }
        }
        val tgListener = TelegramCommandListener(tgHttp, settingsManager, engine, backgroundScope)
        val coordinator = BotForegroundCoordinator(
            bridges = listOf(qqManager, wxListener, tgListener),
            settingsManager = settingsManager,
            foregroundBridge = fgsBridge,
            appScope = backgroundScope,
            ioDispatcher = testDispatcher,
            isAppShuttingDown = { false },
        )

        coordinator.start(); qqManager.start(); wxListener.start(); tgListener.start()
        runCurrent()
        assertEquals(1, qqWsSessions.size)
        qqWsSessions[0].onOpen()
        qqWsSessions[0].onMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        qqWsSessions[0].onMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"s1"}}""")
        runCurrent()
        assertEquals(BotSessionState.ONLINE, qqManager.statusFlow.value.state)
        assertEquals(BotSessionState.ONLINE, wxListener.statusFlow.value.state)
        assertEquals(BotSessionState.ONLINE, tgListener.statusFlow.value.state)

        // 点击通知栏「停止监听」：关闭开关并断开活跃连接，但不置 runtimeStopped / 不取消 watchJob
        coordinator.stopAllListenersByUser()
        runCurrent()
        assertEquals("false", settingsFlow.value.qqBotCommandListenerEnabled)
        assertEquals("false", settingsFlow.value.wechatCommandListenerEnabled)
        assertEquals("false", settingsFlow.value.telegramCommandListenerEnabled)
        assertEquals(BotSessionState.DISABLED, qqManager.statusFlow.value.state)
        assertEquals(BotSessionState.DISABLED, wxListener.statusFlow.value.state)
        assertEquals(BotSessionState.DISABLED, tgListener.statusFlow.value.state)
        assertTrue(fgsStopCount.get() >= 1)

        // 非活跃态下收到 FGS 回调恒清零，不发生状态漂移
        qqManager.onForegroundServiceStateChanged(active = true, degraded = true)
        assertFalse(qqManager.state.value.fgsActive)
        assertFalse(qqManager.state.value.fgsDegraded)

        // 同进程内重新打开开关：QQ / WeChat / Telegram 全部自动恢复上线
        settingsFlow.value = settingsFlow.value.copy(
            qqBotCommandListenerEnabled = "true",
            wechatCommandListenerEnabled = "true",
            telegramCommandListenerEnabled = "true",
        )
        runCurrent()
        assertEquals("QQ must open a new WS session after same-process re-enable", 2, qqWsSessions.size)
        qqWsSessions[1].onOpen()
        qqWsSessions[1].onMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        qqWsSessions[1].onMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"s2"}}""")
        runCurrent()
        assertEquals(BotSessionState.ONLINE, qqManager.statusFlow.value.state)
        assertEquals(BotSessionState.ONLINE, wxListener.statusFlow.value.state)
        assertEquals(BotSessionState.ONLINE, tgListener.statusFlow.value.state)

        coordinator.shutdownRuntime(); qqManager.stop(); wxListener.stop(); tgListener.stop()
    }

    @Test
    fun `KeyValueStore commit failure aborts BotTokenVault migration and setToken while keeping legacy tokens intact`() = runTest {
        val tgKv = InMemoryKeyValueStore(failWrites = true)
        val dcKv = InMemoryKeyValueStore(failWrites = false)
        val kookKv = InMemoryKeyValueStore(failWrites = true)
        val vault = BotTokenVault.createInMemory(PassCipher(), telegramKv = tgKv, discordKv = dcKv, kookKv = kookKv)

        var persisted = NotificationSettings(
            telegramBotToken = "legacy-tg-tok",
            discordBotToken = "legacy-dc-tok",
            kookBotToken = "legacy-kook-tok",
        )
        val report = vault.migrateLegacyTokensIfNeeded(persisted) { transform -> persisted = transform(persisted) }

        assertEquals(setOf(BotPlatformIds.DISCORD), report.migratedPlatforms)
        assertEquals(setOf(BotPlatformIds.DISCORD), report.clearedLegacyPlatforms)
        assertEquals(setOf(BotPlatformIds.TELEGRAM, BotPlatformIds.KOOK), report.failedPlatforms)
        assertFalse(vault.telegramStore.hasSecret.value)
        assertFalse(vault.kookStore.hasSecret.value)
        assertTrue(vault.discordStore.hasSecret.value)
        assertEquals("legacy-tg-tok", persisted.telegramBotToken)
        assertEquals("", persisted.discordBotToken)
        assertEquals("legacy-kook-tok", persisted.kookBotToken)
        assertEquals("legacy-tg-tok", vault.resolveEffectiveToken(BotPlatformIds.TELEGRAM, persisted))

        assertFalse(vault.setToken(BotPlatformIds.TELEGRAM, "new-tg-tok"))
        assertFalse(vault.telegramStore.hasSecret.value)
        assertNull(vault.readTokenOrNull(BotPlatformIds.TELEGRAM))

        tgKv.failWrites = false
        assertTrue(vault.setToken(BotPlatformIds.TELEGRAM, "new-tg-tok"))
        assertTrue(vault.telegramStore.hasSecret.value)
        assertEquals("new-tg-tok", vault.readTokenOrNull(BotPlatformIds.TELEGRAM))
    }

    @Test
    fun `Discord fatal close stops as REVOKED, heartbeat interval clamps, abnormal disconnect backs off, and token rotation recovers`() = runTest {
        val vault = BotTokenVault.createInMemory(PassCipher())
        assertTrue(vault.setToken(BotPlatformIds.DISCORD, "bad-dc-token"))
        val settingsManager = stubSettingsManager(
            MutableStateFlow(NotificationSettings(discordCommandListenerEnabled = "true", discordUserId = "owner_dc")),
        )
        val http = mockk<HttpClientHelper> {
            coEvery { get(match { it.endsWith("/gateway/bot") }, any(), any()) } answers {
                jsonResponse("https://discord.com/api/v10/gateway/bot", 200, """{"url":"wss://dc.test/gw"}""")
            }
        }
        val connectCount = AtomicInteger(0)
        val sentFrames = CopyOnWriteArrayList<String>()
        val listeners = CopyOnWriteArrayList<BotWebSocketListener>()
        val wsConnector = object : BotWebSocketConnector {
            override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession {
                listeners += listener
                val attempt = connectCount.incrementAndGet()
                val session = noopWsSession { sentFrames += it }
                if (attempt == 1) {
                    listener.onOpen()
                    listener.onClosed(4004, "Authentication failed")
                } else {
                    listener.onOpen()
                }
                return session
            }
        }
        val engine = RemoteCommandEngine(stubStatusProvider(), NoOpBotControlPort, "0.4.0-audit")
        val listener = DiscordCommandListener(http, wsConnector, settingsManager, engine, backgroundScope, vault.discordStore)

        listener.start()
        runCurrent()
        assertEquals(BotSessionState.REVOKED, listener.statusFlow.value.state)
        assertEquals(4004, listener.statusFlow.value.closeCode)
        assertEquals("ws_4004", listener.statusFlow.value.errorCode)

        // 致命关闭码停止重连
        advanceTimeBy(60_000L); runCurrent()
        assertEquals(1, connectCount.get())

        // 换新令牌脱出 REVOKED，注入 heartbeat_interval=0 验证 50ms 下限夹紧
        assertTrue(vault.setToken(BotPlatformIds.DISCORD, "good-dc-token"))
        runCurrent()
        assertEquals(2, connectCount.get())
        assertEquals(BotSessionState.ONLINE, listener.statusFlow.value.state)
        listeners[1].onMessage("""{"op":10,"d":{"heartbeat_interval":0}}""")
        advanceTimeBy(130L); runCurrent()
        val hbCount = sentFrames.count { it.contains("\"op\":1") }
        assertTrue("Expected clamped 50ms heartbeat (1..3 frames in 130ms), got $hbCount", hbCount in 1..3)

        // 异常断连触发 2s 退避而非零延迟热重连，2s 后第 3 次建连恢复 ONLINE
        listeners[1].onFailure(IOException("transient reset"), null)
        runCurrent()
        assertEquals(BotSessionState.RECONNECTING, listener.statusFlow.value.state)
        advanceTimeBy(1_500L); runCurrent()
        assertEquals(2, connectCount.get())

        advanceTimeBy(1_000L); runCurrent()
        assertEquals(3, connectCount.get())
        assertEquals(BotSessionState.ONLINE, listener.statusFlow.value.state)
        assertNull(listener.statusFlow.value.errorCode)
        assertNull(listener.statusFlow.value.closeCode)
        listener.stop()
    }

    @Test
    fun `KOOK fatal close stops as REVOKED, abnormal disconnect backs off, and token rotation recovers`() = runTest {
        val vault = BotTokenVault.createInMemory(PassCipher())
        assertTrue(vault.setToken(BotPlatformIds.KOOK, "bad-kook-tok"))
        val settingsManager = stubSettingsManager(
            MutableStateFlow(NotificationSettings(kookCommandListenerEnabled = "true", kookTargetId = "owner_kk")),
        )
        val http = mockk<HttpClientHelper> {
            coEvery { get(match { it.contains("/gateway/index") }, any(), any()) } answers {
                jsonResponse("https://www.kookapp.cn/api/v3/gateway/index", 200, """{"code":0,"data":{"url":"wss://kook.test/gw"}}""")
            }
        }
        val connectCount = AtomicInteger(0)
        val wsConnector = object : BotWebSocketConnector {
            override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession {
                when (connectCount.incrementAndGet()) {
                    1 -> listener.onClosed(4004, "invalid token")
                    2 -> listener.onFailure(IOException("socket drop"), null)
                    3 -> listener.onOpen()
                }
                return noopWsSession()
            }
        }
        val engine = RemoteCommandEngine(stubStatusProvider(), NoOpBotControlPort, "0.4.0-audit")
        val listener = KookCommandListener(http, wsConnector, settingsManager, engine, backgroundScope, vault.kookStore)

        listener.start()
        runCurrent()
        assertEquals(BotSessionState.REVOKED, listener.statusFlow.value.state)
        assertEquals(4004, listener.statusFlow.value.closeCode)

        advanceTimeBy(60_000L); runCurrent()
        assertEquals(1, connectCount.get())

        assertTrue(vault.setToken(BotPlatformIds.KOOK, "good-kook-tok"))
        runCurrent()
        assertEquals(2, connectCount.get())
        assertEquals(BotSessionState.RECONNECTING, listener.statusFlow.value.state)

        advanceTimeBy(1_500L); runCurrent()
        assertEquals(2, connectCount.get())

        advanceTimeBy(1_000L); runCurrent()
        assertEquals(3, connectCount.get())
        assertEquals(BotSessionState.ONLINE, listener.statusFlow.value.state)
        assertNull(listener.statusFlow.value.errorCode)
        assertNull(listener.statusFlow.value.closeCode)
        listener.stop()
    }

    @Test
    fun `Telegram stays non-ONLINE until ok=true, backs off on invalid JSON and ok=false, stops on 401, and recovers on new token`() = runTest {
        val vault = BotTokenVault.createInMemory(PassCipher())
        assertTrue(vault.setToken(BotPlatformIds.TELEGRAM, "tg-bad-tok"))
        val settingsManager = stubSettingsManager(
            MutableStateFlow(NotificationSettings(telegramCommandListenerEnabled = "true", telegramChatId = "10001")),
        )
        val getUpdatesCalls = AtomicInteger(0)
        val http = mockk<HttpClientHelper> {
            coEvery { post(any(), any(), any(), any()) } answers {
                jsonResponse("https://api.telegram.org/bot/setMyCommands", 200, """{"ok":true}""")
            }
            coEvery { get(any(), any(), any()) } coAnswers {
                val url = firstArg<String>()
                val n = getUpdatesCalls.incrementAndGet()
                if (url.contains("tg-good-tok")) {
                    if (n >= 5) delay(60_000L)
                    jsonResponse(url, 200, """{"ok":true,"result":[]}""")
                } else {
                    when (n) {
                        1 -> jsonResponse(url, 200, "{broken_json")
                        2 -> jsonResponse(url, 200, """{"ok":false,"error_code":409,"description":"Conflict"}""")
                        else -> jsonResponse(url, 200, """{"ok":false,"error_code":401,"description":"Unauthorized"}""")
                    }
                }
            }
        }
        val engine = RemoteCommandEngine(stubStatusProvider(), NoOpBotControlPort, "0.4.0-audit")
        val listener = TelegramCommandListener(http, settingsManager, engine, backgroundScope, vault.telegramStore)

        listener.start()
        runCurrent()
        assertEquals(1, getUpdatesCalls.get())
        assertEquals(BotSessionState.RECONNECTING, listener.statusFlow.value.state)
        assertEquals("invalid_json", listener.statusFlow.value.errorCode)

        advanceTimeBy(1_000L); runCurrent()
        assertEquals(1, getUpdatesCalls.get())

        advanceTimeBy(1_500L); runCurrent()
        assertEquals(2, getUpdatesCalls.get())
        assertEquals(BotSessionState.RECONNECTING, listener.statusFlow.value.state)
        assertEquals("api_409", listener.statusFlow.value.errorCode)
        assertEquals(409, listener.statusFlow.value.closeCode)

        advanceTimeBy(3_000L); runCurrent()
        assertEquals(2, getUpdatesCalls.get())

        advanceTimeBy(1_500L); runCurrent()
        assertEquals(3, getUpdatesCalls.get())
        assertEquals(BotSessionState.REVOKED, listener.statusFlow.value.state)
        assertEquals(401, listener.statusFlow.value.closeCode)

        advanceTimeBy(60_000L); runCurrent()
        assertEquals(3, getUpdatesCalls.get())

        assertTrue(vault.setToken(BotPlatformIds.TELEGRAM, "tg-good-tok"))
        runCurrent()
        assertEquals(BotSessionState.ONLINE, listener.statusFlow.value.state)
        assertNull(listener.statusFlow.value.errorCode)
        assertNull(listener.statusFlow.value.closeCode)
        listener.stop()
    }

    @Test
    fun `BotCommandRouter isolates dedup by platformId and deduplicator survives backward clock jump`() = runTest {
        var nowMs = 100_000L
        val dedup = BotMessageDeduplicator(clock = { nowMs })
        val router = BotCommandRouter(
            statusProvider = stubStatusProvider(),
            controlPort = NoOpBotControlPort,
            appVersion = "0.4.0-audit",
            deduplicator = dedup,
            zoneId = ZoneOffset.UTC,
        )

        val qqRes = router.route(BotCommandRequest("raw_42", "owner_1", "owner_1", "/status", platformId = BotPlatformIds.QQ))
        val wxRes = router.route(BotCommandRequest("raw_42", "owner_1", "owner_1", "/status", platformId = BotPlatformIds.WECHAT))
        val qqDup = router.route(BotCommandRequest("raw_42", "owner_1", "owner_1", "/status", platformId = BotPlatformIds.QQ))
        assertEquals(BotCommandOutcome.REPLIED_STATUS, qqRes.outcome)
        assertEquals(BotCommandOutcome.REPLIED_STATUS, wxRes.outcome)
        assertEquals(BotCommandOutcome.IGNORED_DUPLICATE, qqDup.outcome)

        assertTrue(dedup.markIfNew("clock_a"))
        nowMs = 20_000L
        assertTrue(dedup.markIfNew("clock_b"))
        assertTrue("Stale future-timestamped entry must be evicted on backward clock jump", dedup.markIfNew("clock_a"))
    }

    @Test
    fun `WeChatCommandListener with null sessionController preserves REVOKED across unrelated settings and guards stop against async cleanup`() = runTest {
        val secretStore = WeChatSecretStore(InMemoryKeyValueStore(), PassCipher()).apply { setBotToken("wx-revoked-1") }
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                wechatCommandListenerEnabled = "true",
                wechatApiBaseUrl = "https://claw.example.test",
                wechatOwnerUserId = "owner_wx",
            ),
        )
        val settingsManager = stubSettingsManager(settingsFlow, currentDelayMs = 50L)
        val fetchCount = AtomicInteger(0)
        val apiClient = mockk<WeChatClawBotApiClient> {
            coEvery { fetchUpdates(any(), any(), any()) } answers {
                fetchCount.incrementAndGet()
                if (secondArg<String>() == "wx-revoked-1") {
                    WeChatUpdatesResult(ok = false, nextCursor = "", revoked = true, httpCode = 401)
                } else {
                    WeChatUpdatesResult(ok = true, nextCursor = "cur_ok", httpCode = 200)
                }
            }
        }
        val listener = WeChatCommandListener(
            apiClient = apiClient,
            secretStore = secretStore,
            settingsManager = settingsManager,
            engine = RemoteCommandEngine(stubStatusProvider(), NoOpBotControlPort, "0.4.0-audit"),
            appScope = backgroundScope,
            pollIntervalMs = 5_000L,
            sessionController = null,
            jitterRatio = 0.0,
        )

        listener.start(); runCurrent()
        assertTrue(listener.bindingSuspended.value)
        assertEquals(BotSessionState.REVOKED, listener.statusFlow.value.state)
        assertEquals(1, fetchCount.get())

        settingsFlow.value = settingsFlow.value.copy(compactReport = "true")
        runCurrent()
        assertTrue(listener.bindingSuspended.value)
        assertEquals(BotSessionState.REVOKED, listener.statusFlow.value.state)
        assertEquals(1, fetchCount.get())

        secretStore.setBotToken("wx-fresh-2")
        runCurrent()
        assertFalse(listener.bindingSuspended.value)
        assertEquals(BotSessionState.ONLINE, listener.statusFlow.value.state)
        assertEquals(2, fetchCount.get())

        listener.stop()
        advanceTimeBy(200L); runCurrent()
        assertEquals(BotSessionState.DISABLED, listener.statusFlow.value.state)
    }

    @Test
    fun `BotStatusProvider sanitizes non-finite historical OpTimingEntry values and ViewModel isolates legacy cleanup failure`() = runTest {
        val dirtyReport = RunDiagnosticReport(
            runId = "run_dirty",
            startedAtMs = 1_765_758_600_000L,
            durationMs = 10_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            tasks = listOf(
                RunTaskDiagnostic(
                    taskId = "TaskDirty",
                    status = RunTaskDiagnostic.STATUS_OK,
                    opTimings = listOf(
                        OpTimingEntry(cat = "vision", tag = "nan_op", count = 3, totalMs = Double.NaN, exclMs = Double.POSITIVE_INFINITY, avgMs = Double.NEGATIVE_INFINITY, p95Ms = Double.NaN),
                        OpTimingEntry(cat = "inference", tag = "clean_op", count = 5, totalMs = 250.0, exclMs = 200.0, avgMs = 50.0, p95Ms = 70.0),
                    ),
                ),
            ),
        )
        val bottlenecks = BotStatusProvider.extractHistoricalBottlenecks(dirtyReport)
        assertEquals("inference/clean_op", bottlenecks.first().displayOpName)
        bottlenecks.forEach { item ->
            assertTrue(item.exclMs.isFinite() && item.exclMs >= 0.0)
            assertTrue(item.avgMs.isFinite() && item.avgMs >= 0.0)
            assertTrue(item.p95Ms.isFinite() && item.p95Ms >= 0.0)
        }

        val mainDispatcher = StandardTestDispatcher(testScheduler)
        Dispatchers.setMain(mainDispatcher)
        try {
            val tgKv = InMemoryKeyValueStore()
            val vault = BotTokenVault.createInMemory(PassCipher(), telegramKv = tgKv)
            val tracker = ManualTestReceiptTracker()
            val gen = tracker.beginManualTest(listOf(BotPlatformIds.TELEGRAM))
            assertTrue(tracker.recordManualTestResult(BotPlatformIds.TELEGRAM, gen, DeliveryEvidence.Accepted))

            val settingsManager = mockk<NotificationSettingsManager> {
                every { settings } returns MutableStateFlow(NotificationSettings(telegramBotToken = "old-mirror"))
                coEvery { update(any<(NotificationSettings) -> NotificationSettings>()) } throws IOException("datastore fail")
            }
            val appSettingsManager = mockk<AppSettingsManager> {
                every { eventNotificationLevel } returns MutableStateFlow(EventNotificationLevel.DEFAULT)
                every { liveBackend } returns MutableStateFlow<LiveBackend?>(null)
            }
            val externalService = mockk<ExternalNotificationService> {
                every { feedbackMessages } returns MutableSharedFlow()
                every { receiptTracker } returns tracker
            }
            val wxListener = mockk<WeChatCommandListener>(relaxed = true) {
                every { statusFlow } returns MutableStateFlow(BotSessionSnapshot(BotPlatformIds.WECHAT, BotSessionState.ONLINE))
            }
            val vm = NotificationSettingsViewModel(
                settingsManager = settingsManager,
                appSettingsManager = appSettingsManager,
                externalService = externalService,
                notificationCenter = mockk<NotificationCenter>(relaxed = true),
                eventNotifier = mockk<RunEventNotifier>(relaxed = true),
                liveProbe = mockk<LiveCapabilityProbe>(relaxed = true),
                liveTester = mockk<RunNotificationTester>(relaxed = true),
                qqBotSecretStore = mockk<QqBotSecretStore> { every { hasAppSecret } returns MutableStateFlow(false) },
                qqBotGatewayManager = mockk<QqBotGatewayManager>(relaxed = true) {
                    every { state } returns MutableStateFlow(QqBotGatewayState())
                    every { statusFlow } returns MutableStateFlow(BotSessionSnapshot(BotPlatformIds.QQ, BotSessionState.ONLINE))
                },
                qqBotTokenManager = mockk<QqBotTokenManager>(relaxed = true),
                telegramCommandListener = mockk<TelegramCommandListener>(relaxed = true) {
                    every { statusFlow } returns MutableStateFlow(BotSessionSnapshot(BotPlatformIds.TELEGRAM, BotSessionState.DISABLED))
                },
                discordCommandListener = mockk<DiscordCommandListener>(relaxed = true) {
                    every { statusFlow } returns MutableStateFlow(BotSessionSnapshot(BotPlatformIds.DISCORD, BotSessionState.DISABLED))
                },
                kookCommandListener = mockk<KookCommandListener>(relaxed = true) {
                    every { statusFlow } returns MutableStateFlow(BotSessionSnapshot(BotPlatformIds.KOOK, BotSessionState.DISABLED))
                },
                weChatCommandListener = wxListener,
                weChatSessionController = mockk<WeChatSessionController>(relaxed = true) {
                    every { snapshot } returns MutableStateFlow(WeChatSessionSnapshot())
                },
                botTokenVault = vault,
                starOrderReminderScheduler = mockk<StarOrderReminderScheduler> {
                    every { state } returns MutableStateFlow(StarOrderReminderState())
                },
                projectRepository = mockk<ProjectRepository> {
                    every { state } returns MutableStateFlow<ProjectState>(ProjectState.Loading)
                },
            )

            val effects = mutableListOf<NotificationEffect>()
            val collector = backgroundScope.launch { vm.effects.collect { effects += it } }
            runCurrent()

            assertEquals(BotPlatformIds.ALL_ORDERED.toSet(), vm.uiState.value.botSessions.keys)
            assertEquals(BotSessionState.ONLINE, vm.uiState.value.botSessions[BotPlatformIds.WECHAT]?.state)

            vm.onIntent(NotificationIntent.ReconnectBot(BotPlatformIds.WECHAT))
            verify(exactly = 1) { wxListener.reconnect() }

            vm.onIntent(NotificationIntent.SaveBotToken(BotPlatformIds.TELEGRAM, "saved-new-tok"))
            runCurrent()
            assertEquals("saved-new-tok", vault.readTokenOrNull(BotPlatformIds.TELEGRAM))
            assertNull(tracker.receiptFor(BotPlatformIds.TELEGRAM))
            assertTrue(effects.any { it == NotificationEffect.ShowMessage(uiTextOf(R.string.bot_token_saved_toast)) })

            val gen2 = tracker.beginManualTest(listOf(BotPlatformIds.TELEGRAM))
            assertTrue(tracker.recordManualTestResult(BotPlatformIds.TELEGRAM, gen2, DeliveryEvidence.Accepted))
            tgKv.failWrites = true
            effects.clear()
            vm.onIntent(NotificationIntent.SaveBotToken(BotPlatformIds.TELEGRAM, "should-fail-tok"))
            runCurrent()
            assertNotNull(tracker.receiptFor(BotPlatformIds.TELEGRAM))
            assertTrue(effects.any { it == NotificationEffect.ShowMessage(uiTextOf(R.string.bot_token_save_failed_toast)) })
            collector.cancel()
        } finally {
            Dispatchers.resetMain()
        }
    }
}
