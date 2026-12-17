package com.aliothmoon.maafw.notification.remote.wechat

import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.qqbot.InMemoryQqBotKeyValueStore
import com.aliothmoon.maafw.notification.qqbot.QqBotControlResult
import com.aliothmoon.maafw.notification.qqbot.QqBotFlowSnapshot
import com.aliothmoon.maafw.notification.qqbot.QqBotProfileItem
import com.aliothmoon.maafw.notification.qqbot.QqBotRemoteControlPort
import com.aliothmoon.maafw.notification.qqbot.QqBotStatusSnapshotProvider
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpServer
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.runBlocking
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

    private class StubControlPort : QqBotRemoteControlPort {
        override suspend fun listProfiles(): List<QqBotProfileItem> = listOf(
            QqBotProfileItem(1, "p1", "Daily", isSelected = true, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
        )
        override suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult =
            QqBotControlResult.Started("Daily", oneBasedIndex ?: 1)
        override suspend fun stopCurrentRun(): QqBotControlResult = QqBotControlResult.NotRunning
        override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): QqBotFlowSnapshot? = null
        override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): QqBotControlResult =
            QqBotControlResult.ProfileSwitched("Daily", oneBasedProfileIndex)
        override suspend fun setTaskEnabled(oneBasedTaskIndex: Int, enabled: Boolean, oneBasedProfileIndex: Int?): QqBotControlResult =
            QqBotControlResult.TaskToggled("Daily", "Task", oneBasedTaskIndex, enabled)
        override suspend fun moveTask(fromOneBasedIndex: Int, toOneBasedIndex: Int, oneBasedProfileIndex: Int?): QqBotControlResult =
            QqBotControlResult.TaskMoved("Daily", "Task", fromOneBasedIndex, toOneBasedIndex)
        override suspend fun runSingleTask(oneBasedTaskIndex: Int, oneBasedProfileIndex: Int?): QqBotControlResult =
            QqBotControlResult.SingleTaskStarted("Daily", "Task", oneBasedTaskIndex)
    }

    private fun newStatusProvider(): QqBotStatusSnapshotProvider = QqBotStatusSnapshotProvider(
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
        val kv = InMemoryQqBotKeyValueStore()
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
}
