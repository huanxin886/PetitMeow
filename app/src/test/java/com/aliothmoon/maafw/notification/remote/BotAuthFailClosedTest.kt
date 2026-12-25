package com.aliothmoon.maafw.notification.remote

import com.aliothmoon.maafw.bot.BotCommandOutcome
import com.aliothmoon.maafw.bot.BotCommandRouter
import com.aliothmoon.maafw.bot.BotControlPort
import com.aliothmoon.maafw.bot.BotControlResult
import com.aliothmoon.maafw.bot.BotFlowSnapshot
import com.aliothmoon.maafw.bot.BotProfileItem
import com.aliothmoon.maafw.bot.BotStatusProvider
import com.aliothmoon.maafw.bot.BotWebSocketConnector
import com.aliothmoon.maafw.bot.BotWebSocketListener
import com.aliothmoon.maafw.bot.BotWebSocketSession
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneOffset

/**
 * P1-08 (V21-KOOK) & P1-09 (V21-TG) 远控鉴权安全回归测试：
 * - KOOK 频道模式禁止将频道 target_id 当作发送者，必须校验真实 author_id / user_id 与独立 adminUserId 白名单，未配默认 Fail-Closed；
 * - KOOK 按钮回调解析 user_info.bot 拒绝其他 Bot；
 * - Telegram 群组 / Forum 必须校验真实 from.id 与 adminUserId 白名单（私聊保持向后兼容），未配默认 Fail-Closed；
 * - Telegram answerCallbackQuery 仅在参数判空与管理员鉴权通过后调用。
 */
class BotAuthFailClosedTest {

    private val json = Json { ignoreUnknownKeys = true }

    private class RecordingControlPort : BotControlPort {
        var mutationCalls = 0
        override suspend fun listProfiles(): List<BotProfileItem> = listOf(
            BotProfileItem(1, "p1", "Main Flow", isSelected = true, isRunning = false, enabledTaskCount = 1, totalTaskCount = 1),
        )
        override suspend fun startProfile(oneBasedIndex: Int?): BotControlResult {
            mutationCalls++
            return BotControlResult.Started("Main Flow", oneBasedIndex ?: 1)
        }
        override suspend fun stopCurrentRun(): BotControlResult {
            mutationCalls++
            return BotControlResult.Stopped("Main Flow", "Patrol")
        }
        override suspend fun inspectProfileTasks(oneBasedProfileIndex: Int?): BotFlowSnapshot? = null
        override suspend fun switchActiveProfile(oneBasedProfileIndex: Int): BotControlResult {
            mutationCalls++
            return BotControlResult.ProfileSwitched("Main Flow", oneBasedProfileIndex)
        }
        override suspend fun setTaskEnabled(oneBasedTaskIndex: Int, enabled: Boolean, oneBasedProfileIndex: Int?): BotControlResult {
            mutationCalls++
            return BotControlResult.TaskToggled("Main Flow", "Task", oneBasedTaskIndex, enabled)
        }
        override suspend fun moveTask(fromOneBasedIndex: Int, toOneBasedIndex: Int, oneBasedProfileIndex: Int?): BotControlResult {
            mutationCalls++
            return BotControlResult.TaskMoved("Main Flow", "Task", fromOneBasedIndex, toOneBasedIndex)
        }
        override suspend fun runSingleTask(oneBasedTaskIndex: Int, oneBasedProfileIndex: Int?): BotControlResult {
            mutationCalls++
            return BotControlResult.SingleTaskStarted("Main Flow", "Task", oneBasedTaskIndex)
        }
    }

    private data class RecordedPost(val url: String, val body: String)

    private fun fakeHttp(posts: MutableList<RecordedPost>): HttpClientHelper = mockk {
        coEvery { post(any(), any(), any(), any()) } answers {
            val url = firstArg<String>()
            val body = secondArg<String>()
            posts.add(RecordedPost(url, body))
            Response.Builder()
                .request(Request.Builder().url(url).build())
                .protocol(Protocol.HTTP_1_1)
                .code(200)
                .message("OK")
                .body("""{"ok":true,"code":0}""".toResponseBody("application/json".toMediaType()))
                .build()
        }
    }

    private fun stubSettingsManager(): NotificationSettingsManager = mockk {
        every { settings } returns MutableStateFlow(NotificationSettings())
    }

    private fun noopWsConnector(): BotWebSocketConnector = object : BotWebSocketConnector {
        override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession =
            object : BotWebSocketSession {
                override fun send(text: String): Boolean = true
                override fun close(code: Int, reason: String): Boolean = true
                override fun cancel() = Unit
            }
    }

    private fun newEngine(port: RecordingControlPort): RemoteCommandEngine {
        val provider = BotStatusProvider(
            progressSnapshotProvider = {
                AuthoritativeRunSnapshot(
                    appSessionId = "s-auth",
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
        return RemoteCommandEngine(
            statusSnapshotProvider = provider,
            remoteControlPort = port,
            appVersion = "0.5.0-test",
            zoneId = ZoneOffset.UTC,
        )
    }

    @Test
    fun `BotCommandRouter supports comma-separated admin allowlist with constant-time check`() {
        assertTrue(BotCommandRouter.isAuthorizedSender("1001, 2002", "1001"))
        assertTrue(BotCommandRouter.isAuthorizedSender("1001, 2002", "2002"))
        assertFalse(BotCommandRouter.isAuthorizedSender("1001, 2002", "3003"))
        assertFalse(BotCommandRouter.isAuthorizedSender(" , , ", "1001"))
    }

    @Test
    fun `KOOK channel mode fails closed without adminUserId and blocks non-admin or bot commands and buttons`() = runTest {
        val posts = mutableListOf<RecordedPost>()
        val port = RecordingControlPort()
        val listener = KookCommandListener(
            httpClient = fakeHttp(posts),
            wsConnector = noopWsConnector(),
            settingsManager = stubSettingsManager(),
            engine = newEngine(port),
            appScope = backgroundScope,
        )

        val channelTextFromMember = json.parseToJsonElement(
            """
            {
              "type": 9,
              "channel_type": "GROUP",
              "msg_id": "m_ch_1",
              "author_id": "member_999",
              "target_id": "chan_100",
              "content": "/start",
              "extra": { "author": { "id": "member_999", "bot": false } }
            }
            """.trimIndent(),
        ).jsonObject

        // 1. 频道模式未配置 adminUserId：默认 Fail-Closed 拒绝控制指令，严禁用 chan_100 当发送者放行
        val unsetTextReply = listener.handleEventPayload(
            data = channelTextFromMember,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "",
        )
        assertNotNull(unsetTextReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unsetTextReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        // 频道模式未配置 adminUserId 时，按钮点击同样 Fail-Closed 拒绝
        val channelBtnFromMember = json.parseToJsonElement(
            """
            {
              "type": 255,
              "channel_type": "GROUP",
              "msg_id": "m_btn_1",
              "target_id": "chan_100",
              "extra": {
                "type": "message_btn_click",
                "body": {
                  "value": "/start",
                  "msg_id": "orig_1",
                  "user_id": "member_999",
                  "target_id": "chan_100",
                  "user_info": { "id": "member_999", "bot": false }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val unsetBtnReply = listener.handleEventPayload(
            data = channelBtnFromMember,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "",
        )
        assertNotNull(unsetBtnReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unsetBtnReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        // 频道模式未配置 adminUserId 时，/info 返回真实用户 ID 而非频道 ID
        val channelInfo = json.parseToJsonElement(
            """
            {
              "type": 1,
              "channel_type": "GROUP",
              "msg_id": "m_info_1",
              "author_id": "member_999",
              "target_id": "chan_100",
              "content": "/info",
              "extra": { "author": { "id": "member_999", "bot": false } }
            }
            """.trimIndent(),
        ).jsonObject
        val infoReply = listener.handleEventPayload(
            data = channelInfo,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "",
        )
        assertNotNull(infoReply)
        assertEquals(BotCommandOutcome.REPLIED_INFO, infoReply!!.outcome)
        assertTrue(infoReply.plainText.contains("member_999"))
        assertFalse(infoReply.plainText.contains("chan_100"))

        // 2. 频道模式配置了 adminUserId 白名单：非管理员文本与按钮一律 REPLIED_DENIED_UNAUTHORIZED
        val nonAdminText = json.parseToJsonElement(
            """
            {
              "type": 9,
              "channel_type": "GROUP",
              "msg_id": "m_ch_2",
              "author_id": "member_999",
              "target_id": "chan_100",
              "content": "/start",
              "extra": { "author": { "id": "member_999", "bot": false } }
            }
            """.trimIndent(),
        ).jsonObject
        val nonAdminTextReply = listener.handleEventPayload(
            data = nonAdminText,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "admin_1, admin_2",
        )
        assertNotNull(nonAdminTextReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, nonAdminTextReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        val nonAdminBtn = json.parseToJsonElement(
            """
            {
              "type": 255,
              "channel_type": "GROUP",
              "msg_id": "m_btn_2",
              "target_id": "chan_100",
              "extra": {
                "type": "message_btn_click",
                "body": {
                  "value": "/stop",
                  "msg_id": "orig_2",
                  "user_id": "member_999",
                  "target_id": "chan_100",
                  "user_info": { "id": "member_999", "bot": false }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val nonAdminBtnReply = listener.handleEventPayload(
            data = nonAdminBtn,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "admin_1, admin_2",
        )
        assertNotNull(nonAdminBtnReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, nonAdminBtnReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        // 3. 按钮回调解析 user_info.bot == true：即使 user_id 匹配管理员也必须忽略
        val botBtn = json.parseToJsonElement(
            """
            {
              "type": 255,
              "channel_type": "GROUP",
              "msg_id": "m_btn_bot",
              "target_id": "chan_100",
              "extra": {
                "type": "message_btn_click",
                "body": {
                  "value": "/start",
                  "msg_id": "orig_bot",
                  "user_id": "admin_1",
                  "target_id": "chan_100",
                  "user_info": { "id": "admin_1", "bot": true }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        assertNull(
            listener.handleEventPayload(
                data = botBtn,
                botToken = "k-tok",
                ownerTargetId = "chan_100",
                directMessage = false,
                adminUserId = "admin_1",
            ),
        )
        assertEquals(0, port.mutationCalls)

        // 4. 管理员在已配置频道发指令与点按钮正常通过，且回复发往该频道
        val adminText = json.parseToJsonElement(
            """
            {
              "type": 9,
              "channel_type": "GROUP",
              "msg_id": "m_ch_admin",
              "author_id": "admin_2",
              "target_id": "chan_100",
              "content": "/start",
              "extra": { "author": { "id": "admin_2", "bot": false } }
            }
            """.trimIndent(),
        ).jsonObject
        val adminReply = listener.handleEventPayload(
            data = adminText,
            botToken = "k-tok",
            ownerTargetId = "chan_100",
            directMessage = false,
            adminUserId = "admin_1, admin_2",
        )
        assertNotNull(adminReply)
        assertEquals(BotCommandOutcome.REPLIED_START, adminReply!!.outcome)
        assertEquals(1, port.mutationCalls)
        assertTrue(posts.last().url.endsWith("/message/create"))
        assertTrue(posts.last().body.contains("\"target_id\":\"chan_100\""))

        // 5. 私聊模式向后兼容：未填 adminUserId 时沿用 kookTargetId 作为管理员用户 ID
        val dmOwnerText = json.parseToJsonElement(
            """
            {
              "type": 1,
              "channel_type": "PERSON",
              "msg_id": "m_dm_1",
              "author_id": "dm_user_7",
              "target_id": "dm_user_7",
              "content": "/status",
              "extra": { "author": { "id": "dm_user_7", "bot": false } }
            }
            """.trimIndent(),
        ).jsonObject
        val dmReply = listener.handleEventPayload(
            data = dmOwnerText,
            botToken = "k-tok",
            ownerTargetId = "dm_user_7",
            directMessage = true,
            adminUserId = "",
        )
        assertNotNull(dmReply)
        assertEquals(BotCommandOutcome.REPLIED_STATUS, dmReply!!.outcome)
    }

    @Test
    fun `Telegram group and forum fail closed, reject non-admin commands and buttons, and skip answerCallbackQuery when unauthorized`() = runTest {
        val posts = mutableListOf<RecordedPost>()
        val port = RecordingControlPort()
        val listener = TelegramCommandListener(
            httpClient = fakeHttp(posts),
            settingsManager = stubSettingsManager(),
            engine = newEngine(port),
            appScope = backgroundScope,
        )

        // 1. 群组未配置 adminUserId：非管理员发 /start 与点按钮均 Fail-Closed 拒绝，且绝不调用 answerCallbackQuery
        val groupText = json.parseToJsonElement(
            """
            {
              "update_id": 1001,
              "message": {
                "message_id": 10,
                "chat": { "id": -100123456, "type": "supergroup" },
                "from": { "id": 55555, "is_bot": false },
                "text": "/start"
              }
            }
            """.trimIndent(),
        ).jsonObject
        val unsetGroupReply = listener.processUpdate(
            update = groupText,
            botToken = "tg-tok",
            ownerChatId = "-100123456",
            topicId = "42",
            adminUserId = "",
        )
        assertNotNull(unsetGroupReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unsetGroupReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        posts.clear()
        val groupCallbackUnset = json.parseToJsonElement(
            """
            {
              "update_id": 1002,
              "callback_query": {
                "id": "cb_unset_1",
                "from": { "id": 55555, "is_bot": false },
                "data": "/start",
                "message": {
                  "message_id": 11,
                  "message_thread_id": 42,
                  "chat": { "id": -100123456, "type": "supergroup" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val unsetCbReply = listener.processUpdate(
            update = groupCallbackUnset,
            botToken = "tg-tok",
            ownerChatId = "-100123456",
            topicId = "42",
            adminUserId = "",
        )
        assertNotNull(unsetCbReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unsetCbReply!!.outcome)
        assertEquals(0, port.mutationCalls)
        assertFalse(
            "Unconfigured group callback must NOT call answerCallbackQuery",
            posts.any { it.url.contains("/answerCallbackQuery") },
        )

        // 2. 群组已配置 adminUserId：非管理员发文本和点按钮均拒绝，且点按钮绝不调用 answerCallbackQuery
        posts.clear()
        val nonAdminGroupText = json.parseToJsonElement(
            """
            {
              "update_id": 1003,
              "message": {
                "message_id": 12,
                "chat": { "id": -100123456, "type": "supergroup" },
                "from": { "id": 55555, "is_bot": false },
                "text": "/stop@PetitMeowBot"
              }
            }
            """.trimIndent(),
        ).jsonObject
        val nonAdminGroupReply = listener.processUpdate(
            update = nonAdminGroupText,
            botToken = "tg-tok",
            ownerChatId = "-100123456",
            topicId = "42",
            adminUserId = "88888, 99999",
        )
        assertNotNull(nonAdminGroupReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, nonAdminGroupReply!!.outcome)
        assertEquals(0, port.mutationCalls)

        posts.clear()
        val nonAdminGroupCb = json.parseToJsonElement(
            """
            {
              "update_id": 1004,
              "callback_query": {
                "id": "cb_unauth_1",
                "from": { "id": 55555, "is_bot": false },
                "data": "/start",
                "message": {
                  "message_id": 13,
                  "chat": { "id": -100123456, "type": "supergroup" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val nonAdminCbReply = listener.processUpdate(
            update = nonAdminGroupCb,
            botToken = "tg-tok",
            ownerChatId = "-100123456",
            topicId = "42",
            adminUserId = "88888, 99999",
        )
        assertNotNull(nonAdminCbReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, nonAdminCbReply!!.outcome)
        assertEquals(0, port.mutationCalls)
        assertFalse(
            "Unauthorized callback must NOT call answerCallbackQuery",
            posts.any { it.url.contains("/answerCallbackQuery") },
        )

        // 3. 参数为空的回调绝不调用 answerCallbackQuery
        posts.clear()
        val blankDataCb = json.parseToJsonElement(
            """
            {
              "update_id": 1005,
              "callback_query": {
                "id": "cb_blank_1",
                "from": { "id": 88888, "is_bot": false },
                "data": "   ",
                "message": {
                  "message_id": 14,
                  "chat": { "id": -100123456, "type": "supergroup" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        assertNull(
            listener.processUpdate(
                update = blankDataCb,
                botToken = "tg-tok",
                ownerChatId = "-100123456",
                topicId = "42",
                adminUserId = "88888",
            ),
        )
        assertTrue(posts.isEmpty())

        // 4. 群组白名单管理员点按钮：鉴权通过后调用 answerCallbackQuery 并发送回复
        posts.clear()
        val adminGroupCb = json.parseToJsonElement(
            """
            {
              "update_id": 1006,
              "callback_query": {
                "id": "cb_admin_ok",
                "from": { "id": 99999, "is_bot": false },
                "data": "/start",
                "message": {
                  "message_id": 15,
                  "chat": { "id": -100123456, "type": "supergroup" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val adminCbReply = listener.processUpdate(
            update = adminGroupCb,
            botToken = "tg-tok",
            ownerChatId = "-100123456",
            topicId = "42",
            adminUserId = "88888, 99999",
        )
        assertNotNull(adminCbReply)
        assertEquals(BotCommandOutcome.REPLIED_START, adminCbReply!!.outcome)
        assertEquals(1, port.mutationCalls)
        assertEquals(1, posts.count { it.url.contains("/answerCallbackQuery") })
        assertTrue(posts.any { it.url.contains("/sendMessage") && it.body.contains("\"message_thread_id\":\"42\"") })

        // 5. 私聊模式向后兼容：未配置 adminUserId 时沿用正数 ownerChatId，且陌生人私聊不调 answerCallbackQuery
        posts.clear()
        val dmOwnerCb = json.parseToJsonElement(
            """
            {
              "update_id": 1007,
              "callback_query": {
                "id": "cb_dm_ok",
                "from": { "id": 10001, "is_bot": false },
                "data": "/status",
                "message": {
                  "message_id": 16,
                  "chat": { "id": 10001, "type": "private" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val dmOwnerReply = listener.processUpdate(
            update = dmOwnerCb,
            botToken = "tg-tok",
            ownerChatId = "10001",
            topicId = null,
            adminUserId = "",
        )
        assertNotNull(dmOwnerReply)
        assertEquals(BotCommandOutcome.REPLIED_STATUS, dmOwnerReply!!.outcome)
        assertEquals(1, posts.count { it.url.contains("/answerCallbackQuery") })

        posts.clear()
        val dmStrangerCb = json.parseToJsonElement(
            """
            {
              "update_id": 1008,
              "callback_query": {
                "id": "cb_dm_bad",
                "from": { "id": 77777, "is_bot": false },
                "data": "/start",
                "message": {
                  "message_id": 17,
                  "chat": { "id": 77777, "type": "private" }
                }
              }
            }
            """.trimIndent(),
        ).jsonObject
        val dmStrangerReply = listener.processUpdate(
            update = dmStrangerCb,
            botToken = "tg-tok",
            ownerChatId = "10001",
            topicId = null,
            adminUserId = "",
        )
        assertNotNull(dmStrangerReply)
        assertEquals(BotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, dmStrangerReply!!.outcome)
        assertEquals(1, port.mutationCalls)
        assertFalse(posts.any { it.url.contains("/answerCallbackQuery") })
    }
}
