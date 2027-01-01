package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.bot.BotCommandOutcome
import com.aliothmoon.maafw.bot.BotCommandRequest
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotControlPort
import com.aliothmoon.maafw.bot.BotControlResult
import com.aliothmoon.maafw.bot.BotFlowSnapshot
import com.aliothmoon.maafw.bot.BotMessageDeduplicator
import com.aliothmoon.maafw.bot.BotPlatformIds
import com.aliothmoon.maafw.bot.BotProfileItem
import com.aliothmoon.maafw.bot.BotStatusProvider
import com.aliothmoon.maafw.bot.InMemoryKeyValueStore
import com.aliothmoon.maafw.bot.NoOpBotControlPort
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpServer
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import java.io.File
import java.net.InetSocketAddress
import java.nio.file.Files
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.test.runTest
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class WeChatCommandChannelTest {

    private class FakeCipher : SecretCipher {
        override fun encrypt(plaintext: String): String = "ENC:$plaintext"
        override fun decrypt(ciphertext: String): String = ciphertext.removePrefix("ENC:")
    }

    private class StubControlPort : BotControlPort {
        override suspend fun listProfiles(): List<BotProfileItem> = listOf(
            BotProfileItem(1, "p1", "Daily", isSelected = true, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
        )
        override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult =
            BotControlResult.Started("Daily", oneBasedIndex ?: 1)
        override suspend fun stopCurrentRun(): BotControlResult = BotControlResult.NotRunning
        override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): BotFlowSnapshot? = null
        override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): BotControlResult =
            BotControlResult.ProfileSwitched("Daily", oneBasedProfileIndex)
        override suspend fun setTaskEnabled(oneBasedTaskIndex: Int, enabled: Boolean, oneBasedProfileIndex: Int?): BotControlResult =
            BotControlResult.TaskToggled("Daily", "Task", oneBasedTaskIndex, enabled)
        override suspend fun moveTask(fromOneBasedIndex: Int, toOneBasedIndex: Int, oneBasedProfileIndex: Int?): BotControlResult =
            BotControlResult.TaskMoved("Daily", "Task", fromOneBasedIndex, toOneBasedIndex)
        override suspend fun runSingleTask(oneBasedTaskIndex: Int, oneBasedProfileIndex: Int?): BotControlResult =
            BotControlResult.SingleTaskStarted("Daily", "Task", oneBasedTaskIndex)
    }

    private fun newStatusProvider(): BotStatusProvider = BotStatusProvider(
        progressSnapshotProvider = {
            AuthoritativeRunSnapshot(
                appSessionId = "s-wechat-test",
                executionId = null,
                sessionPhase = SessionLifecyclePhase.IDLE,
                sessionOutcome = SessionOutcome.COMPLETED,
            )
        },
        runnerStateProvider = { RunnerState(phase = RunnerPhase.Idle) },
        backendProvider = { RemoteBackend.SHIZUKU },
        effectiveRunModeProvider = { RunMode.BACKGROUND },
        privilegedStateProvider = { PrivilegedServiceState.Connected },
    )

    @Test
    fun `secret store encrypts token and exposes only fingerprint`() {
        val kv = InMemoryKeyValueStore()
        val store = WeChatSecretStore(kv, FakeCipher())
        assertFalse(store.hasToken.value)

        store.setBotToken("clawbot-secret-token-xyz")
        assertTrue(store.hasToken.value)
        assertEquals("clawbot-secret-token-xyz", store.readBotToken())
        assertTrue(store.tokenFingerprintFlow.value.length == 12)
        assertNotEquals("clawbot-secret-token-xyz", store.tokenFingerprintFlow.value)
        assertFalse(kv.getString("wechat_bot_token_sealed").orEmpty() == "clawbot-secret-token-xyz")

        store.clearBotToken()
        assertFalse(store.hasToken.value)
        assertEquals(null, store.readBotToken())
    }

    @Test
    fun `default notification settings keep wechat listener disabled`() {
        val defaults = NotificationSettings()
        assertEquals("false", defaults.wechatCommandListenerEnabled)
        assertEquals("", defaults.wechatApiBaseUrl)
        assertEquals("", defaults.wechatOwnerUserId)
    }

    @Test
    fun `inbound auth enforces slash prefix, constant-time match, and 1-based index`() {
        assertTrue(WeChatInboundAuth.isSlashCommand("/status"))
        assertTrue(WeChatInboundAuth.isSlashCommand("\uFF0Finfo"))
        assertFalse(WeChatInboundAuth.isSlashCommand("hello world"))
        assertEquals("/info", WeChatInboundAuth.normalizeCommandText("\uFF0Finfo"))

        assertTrue(WeChatInboundAuth.isConstantTimeEqual("wx_admin_1", "wx_admin_1"))
        assertFalse(WeChatInboundAuth.isConstantTimeEqual("wx_admin_1", "wx_admin_2"))
        assertFalse(WeChatInboundAuth.isConstantTimeEqual("", ""))

        assertFalse(WeChatInboundAuth.isValidOneBasedInstanceIndex(0, 3))
        assertTrue(WeChatInboundAuth.isValidOneBasedInstanceIndex(1, 3))
        assertTrue(WeChatInboundAuth.isValidOneBasedInstanceIndex(3, 3))
        assertFalse(WeChatInboundAuth.isValidOneBasedInstanceIndex(4, 3))
    }

    @Test
    fun `chunkReplyText splits long payloads at 1800 chars`() {
        val longText = "A".repeat(1790) + "\n" + "B".repeat(1900)
        val chunks = WeChatClawBotApiClient.chunkReplyText(longText, 1800)
        assertEquals(3, chunks.size)
        assertTrue(chunks.all { it.length <= 1800 })
        assertEquals(longText, chunks.joinToString(""))
    }

    @Test
    fun `local mock server verifies empty cursor guard, message_id-only sendmessage, slash filter, and REVOKED`() = runBlocking {
        val updatesResponse = AtomicReference("")
        val sendCalls = CopyOnWriteArrayList<String>()
        val getUpdatesCount = AtomicInteger(0)

        val server = HttpServer.create(InetSocketAddress("127.0.0.1", 0), 0)
        server.createContext("/getupdates") { exchange ->
            getUpdatesCount.incrementAndGet()
            val bytes = updatesResponse.get().toByteArray(Charsets.UTF_8)
            exchange.sendResponseHeaders(200, bytes.size.toLong())
            exchange.responseBody.use { it.write(bytes) }
        }
        server.createContext("/sendmessage") { exchange ->
            val reqBody = exchange.requestBody.bufferedReader(Charsets.UTF_8).readText()
            sendCalls.add(reqBody)
            // 仅返回 message_id，无 ok/errcode，验证 #681 兼容逻辑
            val resp = """{"message_id":"wx_reply_001"}""".toByteArray(Charsets.UTF_8)
            exchange.sendResponseHeaders(200, resp.size.toLong())
            exchange.responseBody.use { it.write(resp) }
        }
        server.start()

        try {
            val baseUrl = "http://127.0.0.1:${server.address.port}"
            val apiClient = WeChatClawBotApiClient(HttpClientHelper(OkHttpClient()))
            val engine = RemoteCommandEngine(
                statusSnapshotProvider = newStatusProvider(),
                remoteControlPort = StubControlPort(),
                appVersion = "0.3.10-test",
            )
            val replyAdapter = WeChatReplyAdapter(apiClient)

            // 1. 空 get_updates_buf 不覆盖已有游标
            updatesResponse.set("""{"get_updates_buf":"","messages":[]}""")
            val r1 = apiClient.fetchUpdates(baseUrl, "tok", "cursor_keep_me")
            assertTrue(r1.ok)
            assertEquals("cursor_keep_me", r1.nextCursor)

            // 2. 忽略非斜杠闲聊，处理授权管理员的 /status，且接受仅含 message_id 的 sendmessage 响应
            updatesResponse.set(
                """{
                    "get_updates_buf": "cursor_2",
                    "messages": [
                        {"message_id": "m1", "sender_id": "admin_1", "text": "just chatting"},
                        {"message_id": "m2", "sender_id": "stranger", "text": "/status"},
                        {"message_id": "m3", "sender_id": "admin_1", "text": "/status"}
                    ]
                }""",
            )
            val r2 = apiClient.fetchUpdates(baseUrl, "tok", "cursor_keep_me")
            assertTrue(r2.ok)
            assertEquals("cursor_2", r2.nextCursor)
            assertEquals(3, r2.messages.size)

            for (m in r2.messages) {
                if (!WeChatInboundAuth.isSlashCommand(m.text)) continue
                val auth = WeChatInboundAuth.verifyBinding(true, false, "admin_1", m.senderId)
                if (auth != WeChatInboundAuth.BindingDecision.ALLOWED) continue
                val reply = engine.handle(
                    com.aliothmoon.maafw.notification.remote.RemoteCommandRequest(
                        messageId = m.messageId,
                        senderId = m.senderId,
                        ownerId = "admin_1",
                        rawContent = WeChatInboundAuth.normalizeCommandText(m.text),
                    ),
                )
                assertNotNull(reply)
                val sendRes = replyAdapter.deliverReply(baseUrl, "tok", m.senderId, reply!!) { true }
                assertTrue(sendRes.ok)
                assertEquals("wx_reply_001", sendRes.messageId)
            }
            assertEquals(1, sendCalls.size)

            // 3. REVOKED 响应触发挂起标记
            updatesResponse.set("""{"status":"REVOKED"}""")
            val r3 = apiClient.fetchUpdates(baseUrl, "tok", "cursor_2")
            assertFalse(r3.ok)
            assertTrue(r3.revoked)
            assertEquals("cursor_2", r3.nextCursor)
            assertEquals(3, getUpdatesCount.get())
        } finally {
            server.stop(0)
        }
    }

    @Test
    fun `BotMessageDeduplicator persists hashed fingerprints across restarts, bounds at 1024, and supports claim release`() = runTest {
        val dir = Files.createTempDirectory("bot-seen-test").toFile()
        try {
            val file = File(dir, BotMessageDeduplicator.SEEN_FILENAME)
            var nowMs = 1_735_000_000_000L
            assertEquals(1024, BotMessageDeduplicator.DEFAULT_MAX_ENTRIES)

            val writer = BotMessageDeduplicator(clock = { nowMs }, storageFile = file)
            assertTrue(writer.claim("weixin:secret-msg-42"))
            assertFalse("In-flight claim must block concurrent duplicate", writer.claim("weixin:secret-msg-42"))
            writer.release("weixin:secret-msg-42")
            assertTrue("Released claim must allow retry", writer.claim("weixin:secret-msg-42"))
            writer.commit("weixin:secret-msg-42")

            val raw = file.readText(Charsets.UTF_8)
            assertFalse("Disk file must never contain plaintext message id", raw.contains("secret-msg-42"))

            // 重启后重新加载仍拦截重复消息，TTL 到期后放行
            val reloaded = BotMessageDeduplicator(clock = { nowMs + 10_000L }, storageFile = file)
            assertFalse(reloaded.claim("weixin:secret-msg-42"))
            val expired = BotMessageDeduplicator(clock = { nowMs + BotMessageDeduplicator.DEFAULT_TTL_MS }, storageFile = file)
            assertTrue(expired.claim("weixin:secret-msg-42"))

            // 损坏 JSON 安全回退空表
            file.writeText("{corrupt_json", Charsets.UTF_8)
            val recovered = BotMessageDeduplicator(clock = { nowMs }, storageFile = file)
            assertTrue(recovered.markIfNew("weixin:secret-msg-42"))

            // 1024 容量上限边界淘汰最旧条目
            val bounded = BotMessageDeduplicator(clock = { nowMs })
            for (i in 0 until 1024) {
                assertTrue(bounded.markIfNew("qq:$i"))
            }
            assertFalse(bounded.markIfNew("qq:0"))
            assertTrue(bounded.markIfNew("qq:1024"))
            assertTrue("Oldest entry qq:0 should be evicted once 1025th entry is committed", bounded.markIfNew("qq:0"))

            // 空消息 ID 走 30 秒时间桶回退去重
            val router = BotCommandRouter(
                statusProvider = newStatusProvider(),
                controlPort = NoOpBotControlPort,
                appVersion = "0.4.12",
                deduplicator = BotMessageDeduplicator(clock = { nowMs }),
            )
            val firstEmptyId = router.route(BotCommandRequest("", "owner_1", "owner_1", "/status", platformId = BotPlatformIds.WECHAT))
            val dupEmptyId = router.route(BotCommandRequest("   ", "owner_1", "owner_1", "/status", platformId = BotPlatformIds.WECHAT))
            val diffCmdEmptyId = router.route(BotCommandRequest("", "owner_1", "owner_1", "/menu", platformId = BotPlatformIds.WECHAT))
            assertEquals(BotCommandOutcome.REPLIED_STATUS, firstEmptyId.outcome)
            assertEquals(BotCommandOutcome.IGNORED_DUPLICATE, dupEmptyId.outcome)
            assertEquals(BotCommandOutcome.REPLIED_MENU, diffCmdEmptyId.outcome)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `WeChatCursorStore persists hashed binding cursor only after batch completion and filters stale commands`() = runTest {
        val dir = Files.createTempDirectory("wx-cursor-test").toFile()
        try {
            val cursorFile = File(dir, WeChatCursorStore.CURSOR_FILENAME)
            val store = WeChatCursorStore(cursorFile)
            val bindingKey = "https://claw.example.com|owner_1|fp123456"

            // 1. 解析 seconds 与 ms 时间戳
            val api = WeChatClawBotApiClient(mockk(relaxed = true))
            val parsed = api.parseUpdatesBody(
                """{
                    "get_updates_buf": "cur_10",
                    "msgs": [
                        {"msg_id": "m_sec", "from_user_id": "owner_1", "create_time": 1735000000, "text": "/status"},
                        {"message_id": "m_ms", "from_user_id": "owner_1", "create_time_ms": 1735000000500, "text": "/menu"}
                    ]
                }""",
                currentCursor = "",
            )
            assertEquals(2, parsed.messages.size)
            assertEquals(1_735_000_000_000L, parsed.messages[0].timestampMs)
            assertEquals(1_735_000_000_500L, parsed.messages[1].timestampMs)

            // 2. 新鲜度边界（<= 180s 放行，> 180s 丢弃，null 放行）
            val nowMs = 1_735_000_500_000L
            assertTrue(WeChatCommandListener.isFreshInboundMessage(null, nowMs))
            assertTrue(WeChatCommandListener.isFreshInboundMessage(nowMs - 180_000L, nowMs))
            assertFalse(WeChatCommandListener.isFreshInboundMessage(nowMs - 180_001L, nowMs))

            // 3. 批处理过滤陈旧消息、完成后才持久化游标且不落明文 bindingKey
            val mockApi = mockk<WeChatClawBotApiClient>()
            val mockReply = mockk<WeChatReplyAdapter>()
            val handledIds = mutableListOf<String>()
            val engine = RemoteCommandEngine(
                statusSnapshotProvider = newStatusProvider(),
                remoteControlPort = StubControlPort(),
                appVersion = "0.4.12",
            )
            coEvery { mockApi.fetchUpdates(any(), any(), any()) } returns WeChatUpdatesResult(
                ok = true,
                nextCursor = "cur_committed",
                messages = listOf(
                    WeChatInboundMessage("m_stale", "owner_1", "/status", timestampMs = nowMs - 200_000L),
                    WeChatInboundMessage("m_fresh", "owner_1", "/status", timestampMs = nowMs - 5_000L),
                ),
            )
            coEvery { mockReply.deliverReply(any(), any(), any(), any(), any()) } answers {
                handledIds += thirdArg<String>()
                WeChatSendResult(ok = true, messageId = "reply_1")
            }
            val settingsManager = mockk<NotificationSettingsManager> {
                every { settings } returns MutableStateFlow(NotificationSettings())
                coEvery { current() } returns NotificationSettings()
            }
            val listener = WeChatCommandListener(
                apiClient = mockApi,
                secretStore = WeChatSecretStore(InMemoryKeyValueStore(), FakeCipher()),
                settingsManager = settingsManager,
                engine = engine,
                appScope = backgroundScope,
                replyAdapter = mockReply,
                cursorStore = store,
                clockMs = { nowMs },
            )
            val next = listener.pollOnce(
                baseUrl = "https://claw.example.com",
                botToken = "tok",
                ownerUserId = "owner_1",
                currentCursor = "",
                isChannelEnabled = { true },
                bindingKey = bindingKey,
            )
            assertEquals("cur_committed", next)
            assertEquals(1, handledIds.size)
            assertEquals("cur_committed", store.loadForBinding(bindingKey))
            assertEquals("", store.loadForBinding("https://claw.example.com|other_owner|fp999"))
            val rawCursorJson = cursorFile.readText(Charsets.UTF_8)
            assertFalse(rawCursorJson.contains("owner_1"))
            assertFalse(rawCursorJson.contains("claw.example.com"))

            // 4. REVOKED 清空磁盘游标 + 损坏文件安全回退空游标
            coEvery { mockApi.fetchUpdates(any(), any(), any()) } returns WeChatUpdatesResult(
                ok = false,
                nextCursor = "cur_committed",
                revoked = true,
                httpCode = 401,
            )
            val afterRevoked = listener.pollOnce(
                baseUrl = "https://claw.example.com",
                botToken = "tok",
                ownerUserId = "owner_1",
                currentCursor = "cur_committed",
                isChannelEnabled = { true },
                bindingKey = bindingKey,
            )
            assertEquals("", afterRevoked)
            assertEquals("", store.loadForBinding(bindingKey))

            cursorFile.writeText("{bad json", Charsets.UTF_8)
            assertEquals("", store.loadForBinding(bindingKey))
        } finally {
            dir.deleteRecursively()
        }
    }
}
