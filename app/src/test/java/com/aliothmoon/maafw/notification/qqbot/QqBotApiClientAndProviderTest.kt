package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.provider.QqBotProvider
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger

/**
 * 覆盖 QQ Bot API v2 客户端主动推送、被动回复 Markdown -> 纯文本递增 msg_seq 自动降级、
 * 401/11243 刷新重试、IP 白名单与主动消息拒收错误映射，以及 QqBotProvider 配置前置拦截。
 */
class QqBotApiClientAndProviderTest {

    private val credentials = QqBotCredentials("102009", "sec_api_1", "fp_api_1")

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
    fun markdownRejectionAutoDegradesToPlainTextWithIncrementedMsgSeq() = runTest {
        val sendCount = AtomicInteger(0)
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_ok","expires_in":7200}"""

                call.url.contains("/v2/users/OPENID_USER_1/messages") -> {
                    val attempt = sendCount.incrementAndGet()
                    if (attempt == 1) {
                        400 to """{"code":50056,"err_code":50056,"message":"markdown content not allowed"}"""
                    } else {
                        200 to """{"id":"msg_reply_plain_ok"}"""
                    }
                }

                else -> 404 to """{"code":404,"message":"not found"}"""
            }
        }
        val tokenMgr = QqBotTokenManager(harness.helper)
        val apiClient = QqBotApiClient(harness.helper, tokenMgr)

        val res = apiClient.sendC2CMessage(
            credentials = credentials,
            targetOpenId = "OPENID_USER_1",
            markdownContent = "## Title\n> Summary",
            plainContent = "[Title]\nSummary",
            markdownMode = QqBotMarkdownMode.AUTO,
            replyToMsgId = "ROBOT1.0_INCOMING_MSG",
        )

        assertTrue(res is QqBotSendResult.Success)
        val ok = res as QqBotSendResult.Success
        assertTrue(ok.degradedToPlain)
        assertEquals("msg_reply_plain_ok", ok.messageId)

        val messageCalls = harness.calls.filter { it.url.contains("/v2/users/OPENID_USER_1/messages") }
        assertEquals(2, messageCalls.size)

        // 首跳 msg_type = 2, msg_seq = 1
        val firstJson = qqBotJson.parseToJsonElement(messageCalls[0].body).jsonObject
        assertEquals(2, firstJson["msg_type"]!!.jsonPrimitive.int)
        assertEquals("ROBOT1.0_INCOMING_MSG", firstJson["msg_id"]!!.jsonPrimitive.content)
        assertEquals(1, firstJson["msg_seq"]!!.jsonPrimitive.int)
        assertEquals("QQBot tok_ok", messageCalls[0].authorization)

        // 自动降级跳 msg_type = 0, msg_seq 严格递增为 2
        val secondJson = qqBotJson.parseToJsonElement(messageCalls[1].body).jsonObject
        assertEquals(0, secondJson["msg_type"]!!.jsonPrimitive.int)
        assertEquals("[Title]\nSummary", secondJson["content"]!!.jsonPrimitive.content)
        assertEquals("ROBOT1.0_INCOMING_MSG", secondJson["msg_id"]!!.jsonPrimitive.content)
        assertEquals(2, secondJson["msg_seq"]!!.jsonPrimitive.int)
        assertFalse(secondJson.containsKey("markdown"))
    }

    @Test
    fun apiClientRefreshesTokenOn11243AndMapsIpWhitelistAndProactiveRejectErrors() = runTest {
        val tokenSeq = AtomicInteger(0)
        val msgCalls = AtomicInteger(0)
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") -> {
                    val n = tokenSeq.incrementAndGet()
                    200 to """{"access_token":"tok_v$n","expires_in":7200}"""
                }

                call.url.contains("/v2/users/RETRY_USER/messages") -> {
                    val n = msgCalls.incrementAndGet()
                    if (n == 1) {
                        401 to """{"err_code":11243,"message":"token expired"}"""
                    } else {
                        200 to """{"id":"ok_after_refresh"}"""
                    }
                }

                call.url.contains("/v2/users/IP_BLOCKED/messages") ->
                    403 to """{"err_code":11298,"message":"ip not in whitelist"}"""

                call.url.contains("/v2/users/PROACTIVE_OFF/messages") ->
                    400 to """{"err_code":40054013,"message":"user rejected proactive message"}"""

                call.url.contains("/v2/users/RATE_LIMIT/messages") ->
                    429 to """{"err_code":40034100,"message":"too many requests"}"""

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))

        // 1. 401/11243 自动刷新 token 后重发成功
        val refreshed = apiClient.sendC2CMessage(
            credentials = credentials,
            targetOpenId = "RETRY_USER",
            markdownContent = "## Hi",
            plainContent = "Hi",
        )
        assertTrue(refreshed is QqBotSendResult.Success)
        assertEquals(2, tokenSeq.get())

        // 2. IP 白名单错误 -> Failed(notification_err_qqbot_ip_whitelist)
        val ipErr = apiClient.sendC2CMessage(credentials, "IP_BLOCKED", "## Hi", "Hi")
        assertTrue(ipErr is QqBotSendResult.Failed)
        assertEquals(R.string.notification_err_qqbot_ip_whitelist, ((ipErr as QqBotSendResult.Failed).message as UiText.Resource).resId)

        // 3. 拒收主动消息 40054013 -> Failed(notification_err_qqbot_proactive_rejected)
        val proactiveErr = apiClient.sendC2CMessage(credentials, "PROACTIVE_OFF", "## Hi", "Hi")
        assertTrue(proactiveErr is QqBotSendResult.Failed)
        assertEquals(R.string.notification_err_qqbot_proactive_rejected, ((proactiveErr as QqBotSendResult.Failed).message as UiText.Resource).resId)

        // 4. 限频 -> Transient
        val rateErr = apiClient.sendC2CMessage(credentials, "RATE_LIMIT", "## Hi", "Hi")
        assertTrue(rateErr is QqBotSendResult.Transient)
    }

    @Test
    fun providerValidatesConfigBeforeNetworkAndSendsFormattedReport() = runTest {
        val secretStore = QqBotSecretStore(InMemoryQqBotKeyValueStore(), FakeSecretCipher())
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_provider","expires_in":7200}"""

                call.url.contains("/v2/users/ADMIN_OPENID/messages") ->
                    200 to """{"id":"msg_report_1"}"""

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))

        // 缺 AppID：零网络请求
        val emptySettings = mockk<NotificationSettingsManager> { coEvery { current() } returns NotificationSettings() }
        val r1 = QqBotProvider(apiClient, emptySettings, secretStore).send("t", "c")
        assertEquals(R.string.notification_err_qqbot_appid_empty, ((r1 as NotificationSendResult.Failed).message as UiText.Resource).resId)
        assertTrue(harness.calls.isEmpty())

        // 缺 AppSecret：零网络请求
        val appIdOnly = mockk<NotificationSettingsManager> {
            coEvery { current() } returns NotificationSettings(qqBotAppId = "102009")
        }
        val r2 = QqBotProvider(apiClient, appIdOnly, secretStore).send("t", "c")
        assertEquals(R.string.notification_err_qqbot_secret_empty, ((r2 as NotificationSendResult.Failed).message as UiText.Resource).resId)
        assertTrue(harness.calls.isEmpty())

        // 缺 OpenID：零网络请求
        secretStore.setAppSecret("sec_provider_1")
        val r3 = QqBotProvider(apiClient, appIdOnly, secretStore).send("t", "c")
        assertEquals(R.string.notification_err_qqbot_openid_empty, ((r3 as NotificationSendResult.Failed).message as UiText.Resource).resId)
        assertTrue(harness.calls.isEmpty())

        // 完整配置 -> 发送结构化大厂 Markdown 报告成功
        val fullSettings = NotificationSettings(
            qqBotAppId = "102009",
            qqBotOwnerOpenId = "ADMIN_OPENID",
            qqBotMarkdownMode = "auto",
        )
        val fullMgr = mockk<NotificationSettingsManager> { coEvery { current() } returns fullSettings }
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-15",
            title = "Daily Done",
            summary = "All tasks completed",
            profileName = "Daily",
            tasks = NotificationReport.TaskSummary(total = 4, succeeded = 4, failed = 0),
        )
        val r4 = QqBotProvider(apiClient, fullMgr, secretStore).send(report, frozenSettings = fullSettings)
        assertEquals(NotificationSendResult.Success, r4)

        val msgCall = harness.calls.last { it.url.contains("/v2/users/ADMIN_OPENID/messages") }
        val payload = qqBotJson.parseToJsonElement(msgCall.body) as JsonObject
        assertEquals(2, payload["msg_type"]!!.jsonPrimitive.int)
        val md = payload["markdown"]!!.jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(md.contains("## "))
        assertTrue(md.contains("[██████████] 100%"))
        assertFalse("Must not use GFM tables", md.contains("| --- |"))
        assertFalse("Must not use fenced code blocks", md.contains("```"))
    }

    @Test
    fun sendC2CMessageDegradesThreeTiersMarkdownKeyboardToMarkdownToPlainWithIncrementingMsgSeq() = runTest {
        val attempt = AtomicInteger(0)
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_degrade","expires_in":7200}"""

                call.url.contains("/v2/users/DEGRADE_USER/messages") -> {
                    when (attempt.incrementAndGet()) {
                        1 -> 400 to """{"err_code":40034012,"message":"keyboard permission denied"}"""
                        2 -> 400 to """{"err_code":40034124,"message":"markdown permission denied"}"""
                        else -> 200 to """{"id":"msg_plain_fallback_ok"}"""
                    }
                }

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val keyboard = QqBotKeyboardBuilder.buildMenuKeyboard(
            profiles = listOf(QqBotProfileItem(1, "p1", "Coastal", isSelected = true, isRunning = false)),
        )

        val res = apiClient.sendC2CMessage(
            credentials = credentials,
            targetOpenId = "DEGRADE_USER",
            markdownContent = "## Menu",
            plainContent = "[Menu]",
            markdownMode = QqBotMarkdownMode.AUTO,
            replyToMsgId = "evt_degrade_1",
            keyboard = keyboard,
        )

        assertTrue(res is QqBotSendResult.Success)
        val ok = res as QqBotSendResult.Success
        assertTrue(ok.degradedKeyboard)
        assertTrue(ok.degradedToPlain)

        val sendCalls = harness.calls.filter { it.url.contains("/v2/users/DEGRADE_USER/messages") }
        assertEquals(3, sendCalls.size)

        val p1 = qqBotJson.parseToJsonElement(sendCalls[0].body) as JsonObject
        val p2 = qqBotJson.parseToJsonElement(sendCalls[1].body) as JsonObject
        val p3 = qqBotJson.parseToJsonElement(sendCalls[2].body) as JsonObject

        // Tier 1: msg_type=2 + keyboard, msg_seq=1
        assertEquals(2, p1["msg_type"]!!.jsonPrimitive.int)
        assertTrue(p1.containsKey("keyboard"))
        assertEquals(1, p1["msg_seq"]!!.jsonPrimitive.int)

        // Tier 2: msg_type=2, keyboard stripped, msg_seq=2
        assertEquals(2, p2["msg_type"]!!.jsonPrimitive.int)
        assertFalse(p2.containsKey("keyboard"))
        assertEquals(2, p2["msg_seq"]!!.jsonPrimitive.int)

        // Tier 3: msg_type=0, keyboard & markdown stripped, msg_seq=3
        assertEquals(0, p3["msg_type"]!!.jsonPrimitive.int)
        assertFalse(p3.containsKey("keyboard"))
        assertFalse(p3.containsKey("markdown"))
        assertEquals("[Menu]", p3["content"]!!.jsonPrimitive.content)
        assertEquals(3, p3["msg_seq"]!!.jsonPrimitive.int)
    }

    @Test
    fun sendC2CMessagePlainModeSkipsMarkdownAndKeyboardDirectly() = runTest {
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_plain","expires_in":7200}"""

                call.url.contains("/v2/users/PLAIN_USER/messages") ->
                    200 to """{"id":"msg_plain_only"}"""

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val keyboard = QqBotKeyboardBuilder.buildQuickActionsKeyboard(isRunning = true)

        val res = apiClient.sendC2CMessage(
            credentials = credentials,
            targetOpenId = "PLAIN_USER",
            markdownContent = "## Ignored",
            plainContent = "[Plain Card]",
            markdownMode = QqBotMarkdownMode.PLAIN,
            replyToMsgId = "evt_plain_1",
            keyboard = keyboard,
        )

        assertTrue(res is QqBotSendResult.Success)
        val ok = res as QqBotSendResult.Success
        assertFalse(ok.degradedToPlain)
        assertFalse(ok.degradedKeyboard)

        val sendCalls = harness.calls.filter { it.url.contains("/v2/users/PLAIN_USER/messages") }
        assertEquals(1, sendCalls.size)
        val payload = qqBotJson.parseToJsonElement(sendCalls[0].body) as JsonObject
        assertEquals(0, payload["msg_type"]!!.jsonPrimitive.int)
        assertFalse(payload.containsKey("keyboard"))
        assertFalse(payload.containsKey("markdown"))
        assertEquals("[Plain Card]", payload["content"]!!.jsonPrimitive.content)
    }

    @Test
    fun menuKeyboardConformsToQqPlatformLimitsAndCommandActionType() {
        val fiveProfiles = (1..5).map { idx ->
            QqBotProfileItem(
                oneBasedIndex = idx,
                profileId = "prof_$idx",
                name = "Flow $idx",
                isSelected = idx == 1,
                isRunning = idx == 1,
            )
        }
        val keyboard = QqBotKeyboardBuilder.buildMenuKeyboard(fiveProfiles)
        val rows = keyboard["content"]!!.jsonObject["rows"]!!.let {
            kotlinx.serialization.json.Json.decodeFromJsonElement(
                kotlinx.serialization.builtins.ListSerializer(JsonObject.serializer()),
                it,
            )
        }
        assertEquals(4, rows.size)
        assertTrue(rows.size <= QqBotKeyboardBuilder.MAX_ROWS)

        val allCommandData = mutableListOf<String>()
        val rowCounts = rows.map { row ->
            val btns = kotlinx.serialization.json.Json.decodeFromJsonElement(
                kotlinx.serialization.builtins.ListSerializer(JsonObject.serializer()),
                row["buttons"]!!,
            )
            assertTrue(btns.size <= QqBotKeyboardBuilder.MAX_BUTTONS_PER_ROW)
            btns.forEach { btn ->
                val action = btn["action"]!!.jsonObject
                assertEquals(2, action["type"]!!.jsonPrimitive.int)
                assertEquals("true", action["enter"]!!.jsonPrimitive.content)
                val data = action["data"]!!.jsonPrimitive.content
                assertTrue(data.startsWith("/"))
                allCommandData += data
            }
            btns.size
        }
        // PR #1761: Row 1 start 1..3; Row 2 numbered stop 1..3; Row 3 status/menu; Row 4 progress/summary
        assertEquals(listOf(3, 3, 2, 2), rowCounts)
        for (idx in 1..3) {
            assertTrue("Missing /start $idx", "/start $idx" in allCommandData)
            assertTrue("Missing /stop $idx", "/stop $idx" in allCommandData)
        }
        assertFalse("Menu keyboard must not emit unnumbered bare /stop", "/stop" in allCommandData)
    }
}
