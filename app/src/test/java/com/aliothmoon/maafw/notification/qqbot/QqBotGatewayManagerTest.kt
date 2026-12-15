package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 覆盖 QQ Bot WebSocket Gateway 零静默联网红线、Identify/READY/Heartbeat/ACK/Reconnect->Resume、
 * 不可恢复关闭码（4014/4914/4915）停止重连告警、事件分发去重以及停机释放 FGS。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class QqBotGatewayManagerTest {

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    @Test
    fun zeroSilentNetworkingWhenDisabledOrMissingCredentials() = runTest {
        val settingsFlow = MutableStateFlow(NotificationSettings())
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher())
        val http = OfflineHttpHarness { 500 to "{}" }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()

        val manager = createManager(settingsManager, secretStore, http, ws, fgs, backgroundScope)
        manager.setup()
        manager.syncNow()

        // 1. 默认全关闭：零 HTTP、零 WS、零 FGS
        assertEquals(QqBotGatewayPhase.DISABLED, manager.state.value.phase)
        assertTrue(http.calls.isEmpty())
        assertTrue(ws.sessions.isEmpty())
        assertEquals(0, fgs.startCount.get())

        // 2. 仅启用 QQBot 渠道，未启用指令监听开关：仍然零联网
        settingsFlow.value = NotificationSettings(enabledProviders = "QQBot", qqBotAppId = "102001")
        secretStore.setAppSecret("sec_1")
        manager.syncNow()
        assertEquals(QqBotGatewayPhase.DISABLED, manager.state.value.phase)
        assertTrue(http.calls.isEmpty())
        assertTrue(ws.sessions.isEmpty())
        assertEquals(0, fgs.startCount.get())

        // 3. 开启指令监听但清空 Secret -> MISSING_CONFIG 且零联网
        secretStore.clearAppSecret()
        settingsFlow.value = settingsFlow.value.copy(qqBotCommandListenerEnabled = "true")
        manager.syncNow()
        assertEquals(QqBotGatewayPhase.MISSING_CONFIG, manager.state.value.phase)
        assertTrue(http.calls.isEmpty())
        assertTrue(ws.sessions.isEmpty())
        assertEquals(0, fgs.startCount.get())

        manager.shutdownRuntime()
    }

    @Test
    fun websocketHandshakeHeartbeatReconnectResumeAndEventDispatchWorkEndToEnd() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102088",
                qqBotOwnerOpenId = "ADMIN_88",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_ws_88")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_ws_88","expires_in":7200}"""

                call.url.endsWith("/gateway") ->
                    200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""

                call.url.contains("/messages") ->
                    200 to """{"id":"reply_cmd_1"}"""

                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()

        val manager = createManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            http = http,
            ws = ws,
            fgs = fgs,
            scope = backgroundScope,
            delayFn = { ms -> delay(ms.coerceAtMost(25L)) },
        )
        manager.syncNow()

        awaitUntil { ws.sessions.size == 1 }
        assertEquals(1, fgs.startCount.get())
        val firstSession = ws.sessions[0]
        firstSession.emitOpen()
        firstSession.emitServerMessage("""{"op":10,"d":{"heartbeat_interval":60}}""")

        // 验证 op=2 Identify 且 intents = 1 shl 25 (33554432)
        awaitUntil { firstSession.sentFrames.isNotEmpty() }
        val identify = qqBotJson.parseToJsonElement(firstSession.sentFrames[0]).jsonObject
        assertEquals(QqBotWsOpcode.IDENTIFY, identify["op"]!!.jsonPrimitive.int)
        assertEquals(1 shl 25, identify["d"]!!.jsonObject["intents"]!!.jsonPrimitive.int)
        assertEquals("QQBot tok_ws_88", identify["d"]!!.jsonObject["token"]!!.jsonPrimitive.content)

        // READY 后切至 CONNECTED
        firstSession.emitServerMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"sess_xyz_1"}}""")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.CONNECTED }

        // 心跳 op=1 发出后回复 op=11 ACK
        awaitUntil { firstSession.sentFrames.any { it.contains("\"op\":1") } }
        firstSession.emitServerMessage("""{"op":11}""")

        // 注入重复 C2C_MESSAGE_CREATE 事件 -> 仅回复 1 次（10 分钟去重）
        val c2cFrame = """{"op":0,"s":2,"t":"C2C_MESSAGE_CREATE","d":{"id":"evt_c2c_1","author":{"user_openid":"ADMIN_88","bot":false},"content":"/info"}}"""
        firstSession.emitServerMessage(c2cFrame)
        firstSession.emitServerMessage(c2cFrame)
        awaitUntil { http.calls.count { it.url.contains("/messages") } == 1 }
        awaitUntil { manager.state.value.receivedCommands == 1L }

        // 服务端发送 op=7 Reconnect -> 断开并建立第 2 个连接发送 op=6 Resume（携带 sess_xyz_1 与 seq=2）
        firstSession.emitServerMessage("""{"op":7}""")
        awaitUntil { ws.sessions.size == 2 }
        val secondSession = ws.sessions[1]
        secondSession.emitOpen()
        secondSession.emitServerMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        awaitUntil { secondSession.sentFrames.isNotEmpty() }
        val resume = qqBotJson.parseToJsonElement(secondSession.sentFrames[0]).jsonObject
        assertEquals(QqBotWsOpcode.RESUME, resume["op"]!!.jsonPrimitive.int)
        assertEquals("sess_xyz_1", resume["d"]!!.jsonObject["session_id"]!!.jsonPrimitive.content)
        assertEquals(2L, resume["d"]!!.jsonObject["seq"]!!.jsonPrimitive.long)

        secondSession.emitServerMessage("""{"op":0,"s":3,"t":"RESUMED","d":{}}""")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.CONNECTED }

        // 停机立即关闭 WS 并停止 FGS
        manager.shutdownRuntime()
        assertEquals(QqBotGatewayPhase.DISABLED, manager.state.value.phase)
        assertTrue(secondSession.closeEvents.any { it.first == 1000 })
        assertTrue(fgs.stopCount.get() >= 1)
    }

    @Test
    fun fatalCloseCode4014StopsAutoReconnectAndExposesError() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102099",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_4014")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_4014","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()

        val manager = createManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            http = http,
            ws = ws,
            fgs = fgs,
            scope = backgroundScope,
            delayFn = { delay(5L) },
        )
        manager.syncNow()
        awaitUntil { ws.sessions.size == 1 }

        ws.sessions[0].emitServerClose(QqBotWsCloseCode.DISALLOWED_INTENTS, "disallowed intents")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.ERROR_STOPPED }

        assertEquals(4014, manager.state.value.closeCode)
        assertEquals(
            R.string.qqbot_gateway_err_disallowed_intent,
            (manager.state.value.lastError as UiText.Resource).resId,
        )
        // 确认未再自动重连且 FGS 已停止
        withContext(Dispatchers.Default) { delay(80L) }
        assertEquals(1, ws.sessions.size)
        assertTrue(fgs.stopCount.get() >= 1)

        manager.shutdownRuntime()
    }

    @Test
    fun missedHeartbeatAcksTriggerReconnectAnd4915HaltsManager() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102100",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_hb")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_hb","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()

        val manager = createManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            http = http,
            ws = ws,
            fgs = fgs,
            scope = backgroundScope,
            delayFn = { delay(15L) },
        )
        manager.syncNow()
        awaitUntil { ws.sessions.size == 1 }

        // 下发 Hello 但永不回 op=11 ACK -> 连续漏 ACK 超过上限后自动关闭并重连建立第 2 个会话
        ws.sessions[0].emitOpen()
        ws.sessions[0].emitServerMessage("""{"op":10,"d":{"heartbeat_interval":50}}""")
        ws.sessions[0].emitServerMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"sess_hb_1"}}""")

        awaitUntil { ws.sessions.size == 2 }
        assertTrue(ws.sessions[0].closeEvents.any { it.first == 4000 })

        // 第 2 个会话收到 4915（封禁）-> 停止重连
        ws.sessions[1].emitServerClose(QqBotWsCloseCode.BOT_BANNED, "banned")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.ERROR_STOPPED }
        assertEquals(4915, manager.state.value.closeCode)
        assertEquals(
            R.string.qqbot_gateway_err_bot_banned,
            (manager.state.value.lastError as UiText.Resource).resId,
        )

        manager.shutdownRuntime()
    }

    @Test
    fun startForegroundSeesConnectingPhaseAndPreservesFgsActiveCallback() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102101",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_fgs_order")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_fgs","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge(allowStart = true)
        val manager = createManager(settingsManager, secretStore, http, ws, fgs, backgroundScope)

        val sawStayAlive = AtomicBoolean(false)
        val sawConnectingPhase = AtomicBoolean(false)
        fgs.onStartCallback = {
            // 模拟 QqBotGatewayService.onCreate() 立即校验 shouldServiceStayAlive() 并回调 fgsActive=true
            sawStayAlive.set(manager.shouldServiceStayAlive())
            sawConnectingPhase.set(manager.state.value.phase == QqBotGatewayPhase.CONNECTING)
            manager.onForegroundServiceStateChanged(active = true, degraded = false)
        }

        manager.syncNow()

        assertTrue("startForeground must observe shouldServiceStayAlive()==true", sawStayAlive.get())
        assertTrue("startForeground must observe CONNECTING phase", sawConnectingPhase.get())
        assertTrue("reconcile must not clobber fgsActive=true", manager.state.value.fgsActive)
        assertFalse(manager.state.value.fgsDegraded)

        manager.shutdownRuntime()
    }

    @Test
    fun cancellingInFlightHttpRequestPreservesDisabledStateWithoutReconnectingOverwrite() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102102",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_cancel_inflight")
        }
        val enteredGateway = CountDownLatch(1)
        val releaseGateway = CountDownLatch(1)
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_cancel","expires_in":7200}"""
                call.url.endsWith("/gateway") -> {
                    enteredGateway.countDown()
                    releaseGateway.await(3, TimeUnit.SECONDS)
                    500 to """{"code":500,"message":"simulated slow failure"}"""
                }
                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()
        val manager = createManager(settingsManager, secretStore, http, ws, fgs, backgroundScope)

        manager.syncNow()
        assertTrue(enteredGateway.await(3, TimeUnit.SECONDS))

        // 在途 HTTP 期间用户关闭开关 -> 取消连接并置 DISABLED
        settingsFlow.value = settingsFlow.value.copy(qqBotCommandListenerEnabled = "false")
        manager.syncNow()
        releaseGateway.countDown()

        withContext(Dispatchers.Default) { delay(80L) }
        assertEquals(QqBotGatewayPhase.DISABLED, manager.state.value.phase)
        assertNull(manager.state.value.lastError)
        assertTrue(ws.sessions.isEmpty())

        manager.shutdownRuntime()
    }

    @Test
    fun switchingCredentialsDoesNotCloseNewlyCreatedWebSocketAcrossGenerations() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102103",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_gen_1")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_gen","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                else -> 404 to "{}"
            }
        }
        val ws = FakeWebSocketConnector()
        val fgs = FakeForegroundBridge()
        val manager = createManager(settingsManager, secretStore, http, ws, fgs, backgroundScope)

        manager.syncNow()
        awaitUntil { ws.sessions.size == 1 }
        val oldSession = ws.sessions[0]
        oldSession.emitOpen()
        oldSession.emitServerMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        oldSession.emitServerMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"sess_old"}}""")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.CONNECTED }

        // 切换 AppID 触发新一代连接：旧协程清理绝不能误关新 Socket
        settingsFlow.value = settingsFlow.value.copy(qqBotAppId = "102104")
        manager.syncNow()
        awaitUntil { ws.sessions.size == 2 }
        val newSession = ws.sessions[1]
        newSession.emitOpen()
        newSession.emitServerMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        newSession.emitServerMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"sess_new"}}""")
        awaitUntil { manager.state.value.phase == QqBotGatewayPhase.CONNECTED }

        withContext(Dispatchers.Default) { delay(60L) }
        assertTrue("Old session should be closed on credential switch", oldSession.closeEvents.isNotEmpty())
        assertTrue("New session must never be closed by old generation finally", newSession.closeEvents.isEmpty())
        assertEquals(QqBotGatewayPhase.CONNECTED, manager.state.value.phase)

        manager.shutdownRuntime()
    }

    @Test
    fun synchronousHelloDuringConnectStillSendsIdentifyAndCancellingLeaksZeroHeartbeats() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102105",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher()).apply {
            setAppSecret("sec_sync_hello")
        }
        val http = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_sync_hello","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                else -> 404 to "{}"
            }
        }
        // 在 connect() 返回之前同步投递 onOpen + HELLO，压测 socketRef 竞态窗口
        val ws = FakeWebSocketConnector { session ->
            session.emitOpen()
            session.emitServerMessage("""{"op":10,"d":{"heartbeat_interval":50}}""")
        }
        val fgs = FakeForegroundBridge()
        val manager = createManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            http = http,
            ws = ws,
            fgs = fgs,
            scope = backgroundScope,
            delayFn = { delay(20L) },
        )

        manager.syncNow()
        awaitUntil { ws.sessions.size == 1 }
        val session = ws.sessions[0]
        awaitUntil {
            session.sentFrames.any { frame ->
                val obj = qqBotJson.parseToJsonElement(frame).jsonObject
                obj["op"]?.jsonPrimitive?.int == QqBotWsOpcode.IDENTIFY
            }
        }

        // 等至少发出 1 次心跳后关闭监听，随后等待超过 4 个心跳周期验证零心跳残留
        awaitUntil { session.sentFrames.any { it.contains("\"op\":1") } }
        settingsFlow.value = settingsFlow.value.copy(qqBotCommandListenerEnabled = "false")
        manager.syncNow()
        withContext(Dispatchers.Default) { delay(30L) }
        val heartbeatsAfterStop = session.sentFrames.count { it.contains("\"op\":1") }
        withContext(Dispatchers.Default) { delay(120L) }
        val heartbeatsLater = session.sentFrames.count { it.contains("\"op\":1") }

        assertEquals("No leaked heartbeat coroutine may send frames after stop", heartbeatsAfterStop, heartbeatsLater)
        assertEquals(QqBotGatewayPhase.DISABLED, manager.state.value.phase)

        manager.shutdownRuntime()
    }

    private fun createManager(
        settingsManager: NotificationSettingsManager,
        secretStore: QqBotSecretStore,
        http: OfflineHttpHarness,
        ws: FakeWebSocketConnector,
        fgs: FakeForegroundBridge,
        scope: kotlinx.coroutines.CoroutineScope,
        delayFn: suspend (Long) -> Unit = { delay(it) },
    ): QqBotGatewayManager {
        val tokenMgr = QqBotTokenManager(http.helper)
        val apiClient = QqBotApiClient(http.helper, tokenMgr)
        val snapshotProvider = QqBotStatusSnapshotProvider(
            progressSnapshotProvider = { AuthoritativeRunSnapshot(appSessionId = "gw-test") },
            runnerStateProvider = { RunnerState() },
            liveMetricsProvider = { LiveRunMetricsSnapshot.EMPTY },
            fishingLedgerProvider = { FishingLedgerSnapshot.EMPTY },
            backendProvider = { RemoteBackend.SHIZUKU },
            effectiveRunModeProvider = { RunMode.BACKGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Disconnected },
        )
        val commandHandler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = snapshotProvider,
            appVersion = "0.3.7-test",
        )
        return QqBotGatewayManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            tokenManager = tokenMgr,
            apiClient = apiClient,
            commandHandler = commandHandler,
            wsConnector = ws,
            foregroundBridge = fgs,
            appScope = scope,
            ioDispatcher = Dispatchers.Default,
            backoffScheduleMs = listOf(10L, 20L),
            delayFn = delayFn,
            isAppShuttingDown = { false },
        )
    }

    private suspend fun awaitUntil(timeoutMs: Long = 5_000L, predicate: () -> Boolean) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (!predicate()) {
            if (System.currentTimeMillis() > deadline) {
                throw AssertionError("Timed out waiting for condition after ${timeoutMs}ms")
            }
            withContext(Dispatchers.Default) { delay(10L) }
        }
    }
}
