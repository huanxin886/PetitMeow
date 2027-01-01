package com.aliothmoon.maafw.bot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.ai.SecretCipherException
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.ManualTestReceiptTracker
import com.aliothmoon.maafw.notification.NotificationRunPermit
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.provider.DiscordProvider
import com.aliothmoon.maafw.notification.provider.KookProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.provider.TelegramProvider
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotCommandHandler
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayManager
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayPhase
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
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionPhase
import com.aliothmoon.maafw.notification.remote.wechat.WeChatUpdatesResult
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.FpsStats
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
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
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.withContext
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import okio.Buffer
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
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
 * Phase U4 统一 Bot 桥接与指令分层回归单测（纯 JVM JUnit）。
 *
 * 覆盖：
 * 1. [BotCommandRouter] 统一解析 / 鉴权 / [constantTimeEquals] / 10 分钟去重；
 * 2. [BotStatusProvider] 接入 Phase U2 `LiveRunMetrics` 与 `RunDiagnosticsStore` Top 操作耗时瓶颈摘要；
 * 3. Bug 1：[WeChatCommandListener] 真实指数退避 + 抖动 + 成功复位 + 不吞 [CancellationException]；
 * 4. Bug 2：[QqBotGatewayManager] 全量指令终态计数（补齐 6 类流/任务管理指令）；
 * 5. Telegram / Discord / KOOK 加密 [BotTokenVault] 一次性平滑零损迁移、故障回退与目的指纹联动；
 * 6. [BotSessionSnapshot] 8 态映射、五大 [BotBridge] 能力声明与 [BotForegroundCoordinator] 多 Bot 聚合。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU4UnifiedBotTest {

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    private class MemoryCipher(
        private val failOnPlaintextPrefix: String? = null,
    ) : SecretCipher {
        override fun encrypt(plaintext: String): String {
            if (failOnPlaintextPrefix != null && plaintext.startsWith(failOnPlaintextPrefix)) {
                throw SecretCipherException("simulated keystore encrypt error")
            }
            return "sealed:${plaintext.reversed()}"
        }

        override fun decrypt(sealed: String): String {
            if (!sealed.startsWith("sealed:")) throw SecretCipherException("bad payload")
            return sealed.removePrefix("sealed:").reversed()
        }
    }

    private data class CapturedCall(
        val method: String,
        val url: String,
        val authorization: String?,
        val body: String,
    )

    private class LocalHttpHarness(
        private val responder: (CapturedCall) -> Pair<Int, String>,
    ) {
        val calls: MutableList<CapturedCall> = CopyOnWriteArrayList()

        private val client = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    val req = chain.request()
                    val bodyText = req.body?.let { rb ->
                        val buf = Buffer()
                        rb.writeTo(buf)
                        buf.readUtf8()
                    }.orEmpty()
                    val call = CapturedCall(req.method, req.url.toString(), req.header("Authorization"), bodyText)
                    calls += call
                    val (code, json) = responder(call)
                    Response.Builder()
                        .request(req)
                        .protocol(Protocol.HTTP_1_1)
                        .code(code)
                        .message("OK")
                        .body(json.toResponseBody("application/json; charset=utf-8".toMediaType()))
                        .build()
                },
            )
            .build()

        val helper: HttpClientHelper = HttpClientHelper(client)
    }

    private class StubControlPort : BotControlPort {
        val profiles = mutableListOf(
            BotProfileItem(1, "p1", "Daily Coastal", isSelected = true, isRunning = false, enabledTaskCount = 2, totalTaskCount = 2),
            BotProfileItem(2, "p2", "Cooking", isSelected = false, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
        )
        val tasks = mutableListOf(
            BotTaskItem(1, "t1", "PetitCoastalFishing", "Coastal Fishing", true),
            BotTaskItem(2, "t2", "PetitAutoCook", "Auto Cook", true),
        )
        var mutations = 0

        override suspend fun listProfiles(): List<BotProfileItem> = profiles.toList()
        override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult {
            mutations++
            val idx = oneBasedIndex ?: 1
            return BotControlResult.Started(profiles.getOrNull(idx - 1)?.name ?: "#$idx", idx)
        }
        override suspend fun stopCurrentRun(): BotControlResult {
            mutations++
            return BotControlResult.NotRunning
        }
        override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): BotFlowSnapshot {
            val idx = oneBasedProfileIndex ?: 1
            val p = profiles[idx - 1]
            return BotFlowSnapshot(idx, p.profileId, p.name, p.isSelected, p.isRunning, tasks.toList())
        }
        override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): BotControlResult {
            mutations++
            val p = profiles.getOrNull(oneBasedProfileIndex - 1) ?: return BotControlResult.InvalidIndex(oneBasedProfileIndex, profiles.size)
            return BotControlResult.ProfileSwitched(p.name, oneBasedProfileIndex)
        }
        override suspend fun setTaskEnabled(oneBasedTaskIndex: Int, enabled: Boolean, oneBasedProfileIndex: Int?): BotControlResult {
            mutations++
            val t = tasks.getOrNull(oneBasedTaskIndex - 1) ?: return BotControlResult.InvalidTaskIndex(oneBasedTaskIndex, tasks.size)
            return BotControlResult.TaskToggled("Daily Coastal", t.displayName, oneBasedTaskIndex, enabled)
        }
        override suspend fun moveTask(fromOneBasedIndex: Int, toOneBasedIndex: Int, oneBasedProfileIndex: Int?): BotControlResult {
            mutations++
            val t = tasks.getOrNull(fromOneBasedIndex - 1) ?: return BotControlResult.InvalidTaskIndex(fromOneBasedIndex, tasks.size)
            return BotControlResult.TaskMoved("Daily Coastal", t.displayName, fromOneBasedIndex, toOneBasedIndex)
        }
        override suspend fun runSingleTask(oneBasedTaskIndex: Int, oneBasedProfileIndex: Int?): BotControlResult {
            mutations++
            val t = tasks.getOrNull(oneBasedTaskIndex - 1) ?: return BotControlResult.InvalidTaskIndex(oneBasedTaskIndex, tasks.size)
            return BotControlResult.SingleTaskStarted("Daily Coastal", t.displayName, oneBasedTaskIndex)
        }
    }

    private fun stubStatusProvider(
        liveMetrics: LiveRunMetricsSnapshot = LiveRunMetricsSnapshot.EMPTY,
        latestReport: RunDiagnosticReport? = null,
        running: Boolean = false,
    ): BotStatusProvider = BotStatusProvider(
        progressSnapshotProvider = {
            AuthoritativeRunSnapshot(
                appSessionId = "s-u4",
                executionId = if (running) "exec-u4" else null,
                sessionPhase = if (running) SessionLifecyclePhase.RUNNING else SessionLifecyclePhase.IDLE,
                sessionOutcome = if (running) SessionOutcome.PENDING else SessionOutcome.COMPLETED,
            )
        },
        runnerStateProvider = { RunnerState(phase = if (running) RunnerPhase.Running else RunnerPhase.Idle) },
        liveMetricsProvider = { liveMetrics },
        fishingLedgerProvider = { FishingLedgerSnapshot.EMPTY },
        backendProvider = { RemoteBackend.SHIZUKU },
        effectiveRunModeProvider = { RunMode.BACKGROUND },
        privilegedStateProvider = { PrivilegedServiceState.Connected },
        latestDiagnosticReportProvider = { latestReport },
        zoneId = ZoneOffset.UTC,
    )

    @Test
    fun `BotCommandRouter unifies parsing, constantTimeEquals auth, deduplication, and full dispatch`() = runTest {
        // 1. constantTimeEquals 边界断言
        assertTrue(constantTimeEquals("owner_1", " owner_1 "))
        assertFalse(constantTimeEquals("owner_1", "owner_2"))
        assertFalse(constantTimeEquals("owner_1", "owner_10"))
        assertFalse(constantTimeEquals("", ""))
        assertFalse(constantTimeEquals("   ", "   "))

        // 2. 全角斜杠、全角空格与提及前缀归一化
        val parsed1 = BotCommandRouter.parseCommand("<@!999> \u3000\uFF0FSTATUS")
        assertEquals("/status", parsed1.token)
        assertEquals("", parsed1.arg)
        val parsed2 = BotCommandRouter.parseCommand("  /\u79FB\u52A8\u4EFB\u52A1\u30002\u30001 ")
        assertEquals("/\u79FB\u52A8\u4EFB\u52A1", parsed2.token)
        assertEquals("2 1", parsed2.arg)
        assertEquals(listOf(2, 1), BotCommandRouter.parseIntArgs(parsed2.arg))

        // 3. 去重表 TTL + 鉴权拒访 + 全指令路由
        var clockMs = 1_000L
        val control = StubControlPort()
        val router = BotCommandRouter(
            statusProvider = stubStatusProvider(),
            controlPort = control,
            appVersion = "0.4.0-u4",
            deduplicator = BotMessageDeduplicator(clock = { clockMs }),
            zoneId = ZoneOffset.UTC,
        )

        val unauthPriv = router.route(BotCommandRequest("m_unauth", "intruder", "owner_1", "/switch 2"))
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, unauthPriv.outcome)
        assertEquals(BotKeyboardHint.None, unauthPriv.reply!!.keyboardHint)
        assertEquals(0, control.mutations)

        val unauthChat = router.route(BotCommandRequest("m_chat", "intruder", "owner_1", "hello"))
        assertEquals(BotCommandOutcome.IGNORED_UNKNOWN_UNAUTH, unauthChat.outcome)
        assertNull(unauthChat.reply)

        val unbound = router.route(BotCommandRequest("m_unbound", "newcomer", "", "/status"))
        assertEquals(BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unbound.outcome)
        assertEquals(BotKeyboardHint.UnboundHelp, unbound.reply!!.keyboardHint)

        val firstMove = router.route(BotCommandRequest("m_move_1", "owner_1", "owner_1", "/move 2 1"))
        assertEquals(BotCommandOutcome.REPLIED_MOVE_TASK, firstMove.outcome)
        assertTrue(firstMove.outcome.countsAsHandledCommand)
        assertEquals(1, control.mutations)

        // 5 分钟内同 ID 重复投递被幂等过滤，绝不二次执行控制操作
        clockMs += 5L * 60L * 1_000L
        val dupMove = router.route(BotCommandRequest("m_move_1", "owner_1", "owner_1", "/move 2 1"))
        assertEquals(BotCommandOutcome.IGNORED_DUPLICATE, dupMove.outcome)
        assertNull(dupMove.reply)
        assertEquals(1, control.mutations)

        // 校验全部 20 个 BotCommandOutcome 的 countsAsHandledCommand 语义
        assertEquals(14, BotCommandOutcome.entries.count { it.countsAsHandledCommand })
        assertEquals(6, BotCommandOutcome.entries.count { !it.countsAsHandledCommand })
    }

    @Test
    fun `BotStatusProvider exposes live and historical top timing bottlenecks without fabricating empty metrics`() = runTest {
        // 1. 运行中：优先采集 LiveRunMetricsSnapshot Top-3 按 exclMs 降序瓶颈
        val liveMetrics = LiveRunMetricsSnapshot(
            runId = "exec-u4",
            fps = FpsStats(current = 28.4, avg = 27.9, p50 = 28.0, p95 = 29.1, sampleCount = 30),
            taskOpTimings = listOf(
                OpTimingEntry(cat = "vision", tag = "template_match", count = 42, totalMs = 420.0, exclMs = 310.5, avgMs = 10.0, p95Ms = 18.2),
                OpTimingEntry(cat = "infer", tag = "yolo_fish", count = 18, totalMs = 890.0, exclMs = 640.0, avgMs = 49.4, p95Ms = 72.5),
                OpTimingEntry(cat = "io", tag = "screencap", count = 60, totalMs = 210.0, exclMs = 180.0, avgMs = 3.5, p95Ms = 6.1),
                OpTimingEntry(cat = "input", tag = "tap", count = 12, totalMs = 40.0, exclMs = 35.0, avgMs = 3.3, p95Ms = 5.0),
            ),
        )
        val liveSnap = stubStatusProvider(liveMetrics = liveMetrics, running = true).capture()
        assertEquals(3, liveSnap.timingBottlenecks.size)
        assertEquals("infer/yolo_fish", liveSnap.timingBottlenecks[0].displayOpName)
        assertEquals("vision/template_match", liveSnap.timingBottlenecks[1].displayOpName)
        assertEquals("io/screencap", liveSnap.timingBottlenecks[2].displayOpName)
        assertFalse(liveSnap.timingBottlenecks[0].fromHistoricalRun)

        val liveRendered = BotCommandFormatter.formatStatusReply(liveSnap, zoneId = ZoneOffset.UTC)
        assertTrue(liveRendered.markdown.contains("Top Timing Bottlenecks"))
        assertTrue(liveRendered.markdown.contains("Live"))
        assertTrue(liveRendered.markdown.contains("infer/yolo\\_fish"))
        assertTrue(liveRendered.plainText.contains("infer/yolo_fish"))
        assertTrue(liveRendered.plainText.contains("640.0ms"))

        // 2. 空闲态：回落 RunDiagnosticsStore 历史报告跨任务聚合 Top 耗时瓶颈
        val report = RunDiagnosticReport(
            runId = "run_hist_1",
            startedAtMs = 1_765_758_600_000L,
            durationMs = 600_000L,
            outcome = RunDiagnosticReport.OUTCOME_OK,
            tasks = listOf(
                RunTaskDiagnostic(
                    taskId = "TaskA",
                    status = RunTaskDiagnostic.STATUS_OK,
                    opTimings = listOf(
                        OpTimingEntry(cat = "ocr", tag = "paddle_rec", count = 10, totalMs = 500.0, exclMs = 450.0, avgMs = 50.0, p95Ms = 80.0),
                    ),
                ),
                RunTaskDiagnostic(
                    taskId = "TaskB",
                    status = RunTaskDiagnostic.STATUS_OK,
                    opTimings = listOf(
                        OpTimingEntry(cat = "ocr", tag = "paddle_rec", count = 5, totalMs = 300.0, exclMs = 250.0, avgMs = 60.0, p95Ms = 95.0),
                        OpTimingEntry(cat = "io", tag = "capture", count = 20, totalMs = 120.0, exclMs = 110.0, avgMs = 6.0, p95Ms = 9.0),
                    ),
                ),
            ),
        )
        val idleSnap = stubStatusProvider(liveMetrics = LiveRunMetricsSnapshot.EMPTY, latestReport = report, running = false).capture()
        assertEquals(2, idleSnap.timingBottlenecks.size)
        assertEquals("ocr/paddle_rec", idleSnap.timingBottlenecks[0].displayOpName)
        assertEquals(15L, idleSnap.timingBottlenecks[0].count)
        assertEquals(700.0, idleSnap.timingBottlenecks[0].exclMs, 0.01)
        assertTrue(idleSnap.timingBottlenecks[0].fromHistoricalRun)
        assertEquals(2, idleSnap.lastRunSummary!!.topBottlenecks.size)

        val idleRendered = BotCommandFormatter.formatStatusReply(idleSnap, zoneId = ZoneOffset.UTC)
        assertTrue(idleRendered.plainText.contains("Top Timing Bottlenecks (Last Run)"))
        assertTrue(idleRendered.plainText.contains("ocr/paddle_rec"))

        // 3. 零样本时不伪造瓶颈段
        val emptySnap = stubStatusProvider(liveMetrics = LiveRunMetricsSnapshot.EMPTY, latestReport = null, running = false).capture()
        assertTrue(emptySnap.timingBottlenecks.isEmpty())
        val emptyRendered = BotCommandFormatter.formatStatusReply(emptySnap, zoneId = ZoneOffset.UTC)
        assertFalse(emptyRendered.plainText.contains("Top Timing Bottlenecks"))
    }

    @Test
    fun `WeChatCommandListener uses real exponential backoff with jitter, resets on success, and rethrows CancellationException`() = runTest {
        val secretStore = WeChatSecretStore(InMemoryKeyValueStore(), MemoryCipher()).apply {
            setBotToken("wx-backoff-token")
        }
        val controller = WeChatSessionController(secretStore)
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                wechatCommandListenerEnabled = "true",
                wechatApiBaseUrl = "https://claw.example.test",
                wechatOwnerUserId = "wx_owner",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val recordedDelays = mutableListOf<Long>()
        val callCount = AtomicInteger(0)
        val apiClient = mockk<WeChatClawBotApiClient>()
        coEvery { apiClient.fetchUpdates(any(), any(), any()) } answers {
            when (callCount.getAndIncrement()) {
                0 -> WeChatUpdatesResult(ok = false, nextCursor = "", httpCode = 502)
                1 -> throw IOException("simulated transient socket timeout")
                2 -> WeChatUpdatesResult(ok = false, nextCursor = "", httpCode = 503)
                3 -> WeChatUpdatesResult(ok = false, nextCursor = "", httpCode = 500)
                4 -> WeChatUpdatesResult(ok = true, nextCursor = "cur_ok", httpCode = 200)
                else -> {
                    // 观察完成功复位后的下一拍延迟后主动触发 CancellationException 校验绝不吞取消
                    throw CancellationException("stop test loop")
                }
            }
        }

        val listener = WeChatCommandListener(
            apiClient = apiClient,
            secretStore = secretStore,
            settingsManager = settingsManager,
            engine = mockk<RemoteCommandEngine>(relaxed = true),
            appScope = backgroundScope,
            pollIntervalMs = 100L,
            sessionController = controller,
            maxBackoffMs = 500L,
            jitterRatio = 0.2,
            jitterRandom = { 0.5 }, // 固定 +10% 抖动便于精确断言
            delayFn = { ms -> recordedDelays += ms },
        )

        listener.startWatching()
        runCurrent()
        listener.stop()

        // 4 次连续失败：100*(1+0.1)=110, 200*1.1=220, 400*1.1=440, min(800,500)*1.1=550；
        // 第 5 次成功：退避复位为 pollIntervalMs=100；
        // 第 6 次抛 CancellationException：立即退出，绝不再增加退避延迟！
        assertEquals(listOf(110L, 220L, 440L, 550L, 100L), recordedDelays)
        assertEquals(6, callCount.get())
        assertEquals(BotPlatformIds.WECHAT, listener.platformId)
        assertEquals(BotTransportMode.LONG_POLLING, listener.capabilities.transportMode)
        assertFalse(listener.running.value)
    }

    @Test
    fun `QqBotGatewayManager counts all 14 handled command outcomes including previously missed 6 flow commands`() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                enabledProviders = "QQBot",
                qqBotAppId = "102999",
                qqBotOwnerOpenId = "OWNER_QQ",
                qqBotCommandListenerEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns settingsFlow
            coEvery { current() } answers { settingsFlow.value }
        }
        val secretStore = QqBotSecretStore(InMemoryKeyValueStore(), MemoryCipher()).apply {
            setAppSecret("qq-secret-u4")
        }
        val http = LocalHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> 200 to """{"access_token":"tok_u4","expires_in":7200}"""
                call.url.endsWith("/gateway") -> 200 to """{"url":"wss://api.bot.qq.com/websocket/"}"""
                call.url.contains("/messages") -> 200 to """{"id":"ok_reply"}"""
                else -> 404 to "{}"
            }
        }

        val sessions = CopyOnWriteArrayList<Pair<String, BotWebSocketListener>>()
        val wsConnector = object : BotWebSocketConnector {
            override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession {
                sessions += (url to listener)
                return object : BotWebSocketSession {
                    override fun send(text: String): Boolean = true
                    override fun close(code: Int, reason: String): Boolean = true
                    override fun cancel() = Unit
                }
            }
        }
        val fgs = object : BotForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() = Unit
        }
        val tokenMgr = QqBotTokenManager(http.helper)
        val apiClient = QqBotApiClient(http.helper, tokenMgr)
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = stubStatusProvider(),
            appVersion = "0.4.0-u4",
            remoteControlPort = StubControlPort(),
        )
        val manager = QqBotGatewayManager(
            settingsManager = settingsManager,
            secretStore = secretStore,
            tokenManager = tokenMgr,
            apiClient = apiClient,
            commandHandler = handler,
            wsConnector = wsConnector,
            foregroundBridge = fgs,
            appScope = backgroundScope,
            ioDispatcher = Dispatchers.Default,
            delayFn = { ms -> delay(ms) },
            isAppShuttingDown = { false },
        )

        manager.syncNow()
        awaitUntil(label = { "sessions=${sessions.size}, state=${manager.state.value}, calls=${http.calls.map { it.url }}" }) { sessions.isNotEmpty() }
        val wsListener = sessions[0].second
        wsListener.onOpen()
        wsListener.onMessage("""{"op":10,"d":{"heartbeat_interval":60000}}""")
        wsListener.onMessage("""{"op":0,"s":1,"t":"READY","d":{"session_id":"sess_u4"}}""")
        awaitUntil(label = { "ready, state=${manager.state.value}" }) { manager.state.value.phase == QqBotGatewayPhase.CONNECTED }
        assertEquals(BotSessionState.ONLINE, manager.statusFlow.value.state)

        // 发送曾漏计的 6 类流/任务管理指令 + 陌生人未鉴权指令（不计入）+ 重复 ID（不计入）+ 末尾 /status
        val commands = listOf(
            "evt_1" to ("OWNER_QQ" to "/profiles"),
            "evt_2" to ("OWNER_QQ" to "/flow"),
            "evt_3" to ("OWNER_QQ" to "/switch 2"),
            "evt_4" to ("OWNER_QQ" to "/enable 1"),
            "evt_5" to ("OWNER_QQ" to "/move 1 2"),
            "evt_6" to ("OWNER_QQ" to "/run 1"),
            "evt_unauth" to ("STRANGER" to "/status"),
            "evt_6" to ("OWNER_QQ" to "/run 1"),
            "evt_7" to ("OWNER_QQ" to "/status"),
        )
        commands.forEachIndexed { idx, (id, pair) ->
            val (sender, content) = pair
            wsListener.onMessage(
                """{"op":0,"s":${idx + 2},"t":"C2C_MESSAGE_CREATE","d":{"id":"$id","author":{"user_openid":"$sender","bot":false},"content":"$content"}}""",
            )
        }

        awaitUntil(label = { "receivedCommands=${manager.state.value.receivedCommands}, phase=${manager.state.value.phase}, calls=${http.calls.map { it.url }}" }) { manager.state.value.receivedCommands == 7L }
        assertEquals(7L, manager.state.value.receivedCommands)
        assertEquals(7L, manager.statusFlow.value.receivedCommands)
        manager.shutdownRuntime()
        assertEquals(BotSessionState.DISABLED, manager.statusFlow.value.state)
    }

    @Test
    fun `BotTokenVault migrates legacy TG DC KOOK tokens losslessly, preserves fallback on failure, and drives providers and fingerprints`() = runTest {
        // 1. 正常一次性平滑迁移：旧 DataStore 令牌迁入 Keystore 并清空旧镜像
        val vault = BotTokenVault.createInMemory(MemoryCipher())
        var persisted = NotificationSettings(
            telegramBotToken = "tg-legacy-secret",
            telegramChatId = "10001",
            discordBotToken = "dc-legacy-secret",
            discordUserId = "20002",
            kookBotToken = "kk-legacy-secret",
            kookTargetId = "30003",
        )
        val report = vault.migrateLegacyTokensIfNeeded(persisted) { transform ->
            persisted = transform(persisted)
        }
        assertEquals(setOf(BotPlatformIds.TELEGRAM, BotPlatformIds.DISCORD, BotPlatformIds.KOOK), report.migratedPlatforms)
        assertEquals("", persisted.telegramBotToken)
        assertEquals("", persisted.discordBotToken)
        assertEquals("", persisted.kookBotToken)
        assertEquals("tg-legacy-secret", vault.readTokenOrNull(BotPlatformIds.TELEGRAM))
        assertEquals("dc-legacy-secret", vault.readTokenOrNull(BotPlatformIds.DISCORD))
        assertEquals("kk-legacy-secret", vault.readTokenOrNull(BotPlatformIds.KOOK))
        assertEquals(16, vault.fingerprint(BotPlatformIds.TELEGRAM).length)
        assertNotEquals("tg-legacy-secret", vault.fingerprint(BotPlatformIds.TELEGRAM))

        // 2. 新库已有令牌时不覆写，仅清旧残留镜像
        vault.setToken(BotPlatformIds.TELEGRAM, "tg-new-secret")
        var stale = NotificationSettings(telegramBotToken = "tg-very-old")
        val report2 = vault.migrateLegacyTokensIfNeeded(stale) { transform -> stale = transform(stale) }
        assertTrue(report2.migratedPlatforms.isEmpty())
        assertEquals(setOf(BotPlatformIds.TELEGRAM), report2.clearedLegacyPlatforms)
        assertEquals("", stale.telegramBotToken)
        assertEquals("tg-new-secret", vault.readTokenOrNull(BotPlatformIds.TELEGRAM))

        // 3. 写入加密故障时绝不清空旧 DataStore，确保老用户零损回退读取
        val failingVault = BotTokenVault.createInMemory(MemoryCipher(failOnPlaintextPrefix = "fail-"))
        var fallbackSettings = NotificationSettings(
            telegramBotToken = "fail-tg-token",
            discordBotToken = "ok-dc-token",
        )
        val report3 = failingVault.migrateLegacyTokensIfNeeded(fallbackSettings) { transform ->
            fallbackSettings = transform(fallbackSettings)
        }
        assertEquals(setOf(BotPlatformIds.TELEGRAM), report3.failedPlatforms)
        assertEquals(setOf(BotPlatformIds.DISCORD), report3.migratedPlatforms)
        assertEquals("fail-tg-token", fallbackSettings.telegramBotToken)
        assertEquals("", fallbackSettings.discordBotToken)
        assertEquals("fail-tg-token", failingVault.resolveEffectiveToken(BotPlatformIds.TELEGRAM, fallbackSettings))
        assertEquals("ok-dc-token", failingVault.resolveEffectiveToken(BotPlatformIds.DISCORD, fallbackSettings))

        // 4. TG / DC / KOOK Provider 即使 DataStore 令牌为空也能从 NotificationSecretStore 正常发信
        val http = LocalHttpHarness { call ->
            when {
                call.url.contains("api.telegram.org") -> 200 to """{"ok":true}"""
                call.url.endsWith("/users/@me/channels") -> 200 to """{"id":"dm_ch_9"}"""
                call.url.contains("discord.com/api") -> 200 to """{"id":"dc_msg_1"}"""
                call.url.contains("kookapp.cn/api") -> 200 to """{"code":0,"message":"ok"}"""
                else -> 404 to "{}"
            }
        }
        val migratedSettings = NotificationSettings(
            telegramChatId = "10001",
            discordUserId = "20002",
            kookTargetId = "30003",
        )
        val settingsManager = mockk<NotificationSettingsManager> {
            coEvery { current() } returns migratedSettings
        }
        assertTrue(TelegramProvider(http.helper, settingsManager, vault.telegramStore).send("T", "B") is NotificationSendResult.Success)
        assertTrue(DiscordProvider(http.helper, settingsManager, vault.discordStore).send("T", "B") is NotificationSendResult.Success)
        assertTrue(KookProvider(http.helper, settingsManager, vault.kookStore).send("T", "B") is NotificationSendResult.Success)
        assertTrue(http.calls.any { it.url.contains("/bottg-new-secret/sendMessage") })
        assertTrue(http.calls.any { it.authorization == "Bot dc-legacy-secret" })
        assertTrue(http.calls.any { it.authorization == "Bot kk-legacy-secret" })

        // 5. NotificationRunPermit 目的指纹与 ManualTestReceiptTracker 随加密存储变更立即联动
        val fp1 = NotificationRunPermit.destinationFingerprint(BotPlatformIds.TELEGRAM, migratedSettings) { vault.fingerprint(it) }
        val tracker = ManualTestReceiptTracker()
        val gen = tracker.beginManualTest(listOf(BotPlatformIds.TELEGRAM))
        assertTrue(tracker.recordManualTestResult(BotPlatformIds.TELEGRAM, gen, DeliveryEvidence.Accepted))
        vault.setToken(BotPlatformIds.TELEGRAM, "tg-rotated-token")
        val fp2 = NotificationRunPermit.destinationFingerprint(BotPlatformIds.TELEGRAM, migratedSettings) { vault.fingerprint(it) }
        assertNotEquals(fp1, fp2)
        tracker.revoke(BotPlatformIds.TELEGRAM)
        assertNull(tracker.receiptFor(BotPlatformIds.TELEGRAM))
    }

    @Test
    fun `BotSessionSnapshot 8 states, five BotBridges, and BotForegroundCoordinator multi-bot aggregation work together`() = runTest {
        // 1. 校验 8 态模型与活跃语义
        assertEquals(8, BotSessionState.entries.size)
        assertTrue(BotSessionState.ONLINE.isOnline)
        assertTrue(BotSessionState.CONNECTING.isActiveOrConnecting)
        assertTrue(BotSessionState.ONLINE.isActiveOrConnecting)
        assertTrue(BotSessionState.RECONNECTING.isActiveOrConnecting)
        assertFalse(BotSessionState.DISABLED.isActiveOrConnecting)
        assertFalse(BotSessionState.MISSING_CONFIG.isActiveOrConnecting)
        assertFalse(BotSessionState.PAUSED.isActiveOrConnecting)
        assertFalse(BotSessionState.REVOKED.isActiveOrConnecting)
        assertFalse(BotSessionState.ERROR.isActiveOrConnecting)

        // 2. 五大平台 BotBridge 契约与多 Bot 前台保活聚合
        class FakeBridge(
            override val platformId: String,
            override val capabilities: BotCapabilities,
        ) : BotBridge {
            val flow = MutableStateFlow(BotSessionSnapshot(platformId = platformId))
            override val statusFlow: StateFlow<BotSessionSnapshot> = flow.asStateFlow()
            var stopCalls = 0
            override fun start() = Unit
            override fun stop() {
                stopCalls++
                flow.value = flow.value.copy(state = BotSessionState.DISABLED)
            }
            override fun reconnect() = Unit
        }

        val qq = FakeBridge(BotPlatformIds.QQ, BotCapabilities(BotTransportMode.WEBSOCKET, supportsButtons = true))
        val wx = FakeBridge(BotPlatformIds.WECHAT, BotCapabilities(BotTransportMode.LONG_POLLING, supportsButtons = false))
        val tg = FakeBridge(BotPlatformIds.TELEGRAM, BotCapabilities(BotTransportMode.LONG_POLLING, supportsButtons = true))
        val dc = FakeBridge(BotPlatformIds.DISCORD, BotCapabilities(BotTransportMode.WEBSOCKET, supportsButtons = true))
        val kk = FakeBridge(BotPlatformIds.KOOK, BotCapabilities(BotTransportMode.WEBSOCKET, supportsButtons = true))

        val startCount = AtomicInteger(0)
        val stopCount = AtomicInteger(0)
        val fgsBridge = object : BotForegroundBridge {
            override fun startForeground(): Boolean {
                startCount.incrementAndGet()
                return true
            }
            override fun stopForeground() {
                stopCount.incrementAndGet()
            }
        }
        val coordinator = BotForegroundCoordinator(
            bridges = listOf(qq, wx, tg, dc, kk),
            foregroundBridge = fgsBridge,
            appScope = backgroundScope,
            ioDispatcher = Dispatchers.Unconfined,
            isAppShuttingDown = { false },
        )
        coordinator.start()
        runCurrent()
        assertEquals(0, startCount.get())
        assertFalse(coordinator.shouldServiceStayAlive())

        // 同时开启 QQ(ONLINE) + Telegram(ONLINE) + WeChat(RECONNECTING)
        qq.flow.value = BotSessionSnapshot(BotPlatformIds.QQ, BotSessionState.ONLINE)
        tg.flow.value = BotSessionSnapshot(BotPlatformIds.TELEGRAM, BotSessionState.ONLINE)
        wx.flow.value = BotSessionSnapshot(BotPlatformIds.WECHAT, BotSessionState.RECONNECTING)
        runCurrent()

        assertEquals(1, startCount.get())
        assertTrue(coordinator.shouldServiceStayAlive())
        assertEquals(listOf(BotPlatformIds.QQ, BotPlatformIds.TELEGRAM), coordinator.state.value.onlinePlatformIds)
        assertEquals(listOf(BotPlatformIds.WECHAT), coordinator.state.value.reconnectingPlatformIds)
        val mixedText = BotForegroundCoordinator.formatNotificationBody(coordinator.state.value)
        assertTrue(mixedText.contains("QQ Bot"))
        assertTrue(mixedText.contains("Telegram"))
        assertTrue(mixedText.contains("WeChat"))

        // 关闭 QQ 后 Telegram 与 WeChat 仍活跃：requestStopIfIdle 绝不误停 FGS
        qq.flow.value = BotSessionSnapshot(BotPlatformIds.QQ, BotSessionState.DISABLED)
        runCurrent()
        coordinator.requestStopIfIdle()
        assertEquals(0, stopCount.get())
        assertTrue(coordinator.shouldServiceStayAlive())

        // 剩余 Bot 全部停机 -> 自动撤除 FGS
        tg.flow.value = BotSessionSnapshot(BotPlatformIds.TELEGRAM, BotSessionState.PAUSED)
        wx.flow.value = BotSessionSnapshot(BotPlatformIds.WECHAT, BotSessionState.REVOKED)
        runCurrent()
        assertFalse(coordinator.shouldServiceStayAlive())
        assertEquals(1, stopCount.get())

        // 核实生产 Telegram / Discord / KOOK 监听器类同样实现 BotBridge 契约
        val settingsManager = mockk<NotificationSettingsManager> {
            every { settings } returns MutableStateFlow(NotificationSettings())
        }
        val engine = RemoteCommandEngine(stubStatusProvider(), StubControlPort(), "0.4.0")
        val http = LocalHttpHarness { 200 to "{}" }
        val dummyWs = object : BotWebSocketConnector {
            override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession = mockk(relaxed = true)
        }
        val tgBridge: BotBridge = TelegramCommandListener(http.helper, settingsManager, engine, backgroundScope)
        val dcBridge: BotBridge = DiscordCommandListener(http.helper, dummyWs, settingsManager, engine, backgroundScope)
        val kkBridge: BotBridge = KookCommandListener(http.helper, dummyWs, settingsManager, engine, backgroundScope)
        assertEquals(BotPlatformIds.TELEGRAM, tgBridge.platformId)
        assertEquals(BotPlatformIds.DISCORD, dcBridge.platformId)
        assertEquals(BotPlatformIds.KOOK, kkBridge.platformId)
        assertEquals(BotTransportMode.LONG_POLLING, tgBridge.capabilities.transportMode)
        assertEquals(BotTransportMode.WEBSOCKET, dcBridge.capabilities.transportMode)
        assertEquals(BotTransportMode.WEBSOCKET, kkBridge.capabilities.transportMode)
        coordinator.shutdownRuntime()
    }

    @Test
    fun `PR 1761 numbers menu stop buttons per profile and rechecks control auth before stop`() = runTest {
        var authAllowed = true
        val stopCalls = mutableListOf<Int?>()
        val control = object : BotControlPort {
            override suspend fun listProfiles(): List<BotProfileItem> = listOf(
                BotProfileItem(1, "p1", "Flow 1", isSelected = true, isRunning = true, enabledTaskCount = 2, totalTaskCount = 2),
                BotProfileItem(2, "p2", "Flow 2", isSelected = false, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
            )
            override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult = BotControlResult.NoProfiles
            override suspend fun stopCurrentRun(): BotControlResult = BotControlResult.Stopped("Flow 1", "running")
            override suspend fun stopRun(
                oneBasedIndex: Int?,
                recheckAuth: (suspend () -> Boolean)?,
            ): BotControlResult {
                if (oneBasedIndex != null && oneBasedIndex != 1) {
                    return BotControlResult.Rejected("Flow #$oneBasedIndex is not running")
                }
                if (recheckAuth != null && !recheckAuth()) {
                    return BotControlResult.Rejected("Authorization revoked")
                }
                stopCalls += oneBasedIndex
                return BotControlResult.Stopped("Flow 1", "running")
            }
        }
        val router = BotCommandRouter(
            statusProvider = stubStatusProvider(running = true),
            controlPort = control,
            appVersion = "0.4.12",
            authorizeControl = { authAllowed },
            zoneId = ZoneOffset.UTC,
        )

        // 1. /menu emits numbered start and stop buttons for each profile, with no bare /stop button
        val menuRes = router.route(BotCommandRequest("m_menu", "owner_1", "owner_1", "/menu"))
        assertEquals(BotCommandOutcome.REPLIED_MENU, menuRes.outcome)
        val cmds = menuRes.reply!!.actionRows.flatten().map { it.command }
        assertTrue("/start 1" in cmds)
        assertTrue("/start 2" in cmds)
        assertTrue("/stop 1" in cmds)
        assertTrue("/stop 2" in cmds)
        assertFalse("/stop" in cmds)

        // 2. /stop 2 rejects mismatched flow without stopping Flow 1
        val wrongStop = router.route(BotCommandRequest("m_stop_wrong", "owner_1", "owner_1", "/stop 2"))
        assertEquals(BotCommandOutcome.REPLIED_STOP, wrongStop.outcome)
        assertEquals(BotReplySeverity.ERROR, wrongStop.reply!!.severity)
        assertTrue(stopCalls.isEmpty())

        // 3. Revoking control auth blocks /stop 1 before stopping
        authAllowed = false
        val revokedStop = router.route(BotCommandRequest("m_stop_revoked", "owner_1", "owner_1", "/stop 1"))
        assertEquals(BotCommandOutcome.REPLIED_STOP, revokedStop.outcome)
        assertEquals(BotReplySeverity.ERROR, revokedStop.reply!!.severity)
        assertTrue(stopCalls.isEmpty())

        // 4. Valid auth + matching index stops Flow 1
        authAllowed = true
        val okStop = router.route(BotCommandRequest("m_stop_ok", "owner_1", "owner_1", "/stop 1"))
        assertEquals(BotCommandOutcome.REPLIED_STOP, okStop.outcome)
        assertEquals(BotReplySeverity.SUCCESS, okStop.reply!!.severity)
        assertEquals(listOf<Int?>(1), stopCalls)
    }

    private suspend fun awaitUntil(timeoutMs: Long = 5_000L, label: () -> String = { "" }, predicate: () -> Boolean) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (!predicate()) {
            if (System.currentTimeMillis() > deadline) {
                throw AssertionError("Timed out waiting for condition after ${timeoutMs}ms (${label()})")
            }
            withContext(Dispatchers.Default) { delay(10L) }
        }
    }
}
