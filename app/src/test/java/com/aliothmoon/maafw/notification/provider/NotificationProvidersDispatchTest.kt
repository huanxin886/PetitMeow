package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationImage
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.mockk
import io.mockk.slot
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.MultipartBody
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 线级验证各外部推送 Provider 在 `send(report, image, frozenSettings, canAttachImage)` 下的行为：
 * - 使用渠道原生格式化载荷（HTML / Embed / CardMessage / Markdown / Plain / JSON）；
 * - 透传 [frozenSettings] 时绝不二次读盘 `settingsManager.current()`；
 * - Telegram / KOOK 在发图前复核 `canAttachImage`，被撤回时立即丢弃附件；
 * - Discord / Discord Webhook 在图片发送被拒时用同一份冻结配置回落纯 Embed。
 */
class NotificationProvidersDispatchTest {

    private val sampleReport = NotificationReport(
        status = NotificationReportStatus.ERROR,
        datePrefix = "12-15",
        title = "Run failed <x> \"q\"",
        summary = "Task \"Fishing\" failed & timed out",
        profileName = "Daily",
        timestampMs = 1_765_783_420_000L,
    )

    private val sampleImage = NotificationImage(byteArrayOf(1, 2, 3, 4))

    /** 故意不 stub `current()`：若 Provider 绕过 frozenSettings 二次读盘会立刻抛异常暴露。 */
    private fun strictUnusedManager(): NotificationSettingsManager = mockk()

    private fun jsonResponse(url: String, code: Int = 200, body: String): Response =
        Response.Builder()
            .request(Request.Builder().url(url).build())
            .protocol(Protocol.HTTP_1_1)
            .code(code)
            .message("mock")
            .body(body.toResponseBody("application/json".toMediaType()))
            .build()

    @Test
    fun serverChanUsesFrozenSettingsAndFormattedFormFields() = runTest {
        val http = mockk<HttpClientHelper>()
        val paramsSlot = slot<Map<String, String>>()
        coEvery { http.postForm(any(), capture(paramsSlot), any()) } answers {
            jsonResponse(firstArg(), 200, """{"code":0}""")
        }

        val frozen = NotificationSettings(serverChanSendKey = "SCT123456")
        val result = ServerChanProvider(http, strictUnusedManager()).send(sampleReport, null, frozen)

        assertEquals(NotificationSendResult.Success, result)
        assertTrue(paramsSlot.captured["text"]!!.length <= 32)
        assertTrue(paramsSlot.captured["desp"]!!.contains("### "))
    }

    @Test
    fun telegramSendsHtmlAndHonorsSecondaryImageGuardWithFrozenSettings() = runTest {
        val http = mockk<HttpClientHelper>()
        val urlSlot = slot<String>()
        val bodySlot = slot<String>()
        coEvery { http.post(capture(urlSlot), capture(bodySlot), any(), any()) } answers {
            jsonResponse(firstArg(), 200, """{"ok":true}""")
        }
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 200, """{"ok":true}""")
        }

        val frozen = NotificationSettings(telegramBotToken = "tok123", telegramChatId = "999")
        val provider = TelegramProvider(http, strictUnusedManager())

        // 场景 A：文字发出后发图许可被撤回（Astra 05-05）-> 绝不调用 sendPhoto
        val revoked = provider.send(sampleReport, sampleImage, frozen, canAttachImage = { false })
        assertEquals(NotificationSendResult.Success, revoked)
        val reqObj = Json.parseToJsonElement(bodySlot.captured).jsonObject
        assertEquals("HTML", reqObj["parse_mode"]!!.jsonPrimitive.content)
        assertTrue(reqObj["text"]!!.jsonPrimitive.content.contains("&lt;x&gt;"))
        coVerify(exactly = 0) { http.postMultipart(any(), any(), any()) }

        // 场景 B：发图许可有效 -> 使用 frozenSettings 调用 sendPhoto
        val allowed = provider.send(sampleReport, sampleImage, frozen, canAttachImage = { true })
        assertEquals(NotificationSendResult.Success, allowed)
        coVerify(exactly = 1) {
            http.postMultipart(match { it == "https://api.telegram.org/bottok123/sendPhoto" }, any(), any())
        }
    }

    @Test
    fun discordBotUsesJsonEmbedAndFallsBackToTextEmbedWithSameFrozenSettings() = runTest {
        val http = mockk<HttpClientHelper>()
        val postBodies = mutableListOf<String>()
        coEvery { http.post(any(), any(), any(), any()) } answers {
            val url = firstArg<String>()
            val body = secondArg<String>()
            postBodies += body
            if (url.endsWith("/users/@me/channels")) {
                jsonResponse(url, 200, """{"id":"dm-42"}""")
            } else {
                jsonResponse(url, 200, """{"id":"msg-1"}""")
            }
        }
        // 首次带图 multipart 模拟 400 拒绝，验证自动退回不带图 JSON Embed 且复用同一份 frozenSettings
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 400, """{"message":"bad file"}""")
        }

        val frozen = NotificationSettings(discordBotToken = "bot-tok", discordUserId = "u-7")
        val result = DiscordProvider(http, strictUnusedManager()).send(sampleReport, sampleImage, frozen)

        assertEquals(NotificationSendResult.Success, result)
        val fallbackEmbedJson = Json.parseToJsonElement(postBodies.last()).jsonObject
        assertEquals(0, fallbackEmbedJson["allowed_mentions"]!!.jsonObject["parse"]!!.jsonArray.size)
        assertEquals(1, fallbackEmbedJson["embeds"]!!.jsonArray.size)
        coVerify(exactly = 0) { http.postForm(any(), any(), any()) }
    }

    @Test
    fun discordWebhookSendsEmbedMultipartAndFallsBackWithoutImage() = runTest {
        val http = mockk<HttpClientHelper>()
        val multipartSlot = slot<MultipartBody>()
        coEvery { http.postMultipart(any(), capture(multipartSlot), any()) } answers {
            Response.Builder()
                .request(Request.Builder().url(firstArg<String>()).build())
                .protocol(Protocol.HTTP_1_1)
                .code(204)
                .message("No Content")
                .body("".toResponseBody("application/json".toMediaType()))
                .build()
        }

        val frozen = NotificationSettings(discordWebhookUrl = "https://discord.com/api/webhooks/1/abc")
        val result = DiscordWebhookProvider(http, strictUnusedManager()).send(sampleReport, sampleImage, frozen)

        assertEquals(NotificationSendResult.Success, result)
        assertEquals(2, multipartSlot.captured.parts.size)
    }

    @Test
    fun dingTalkSendsMarkdownPayloadWithKeywordUsingFrozenSettings() = runTest {
        val http = mockk<HttpClientHelper>()
        val bodySlot = slot<String>()
        coEvery { http.post(any(), capture(bodySlot), any(), any()) } answers {
            jsonResponse(firstArg(), 200, """{"errcode":0}""")
        }

        val frozen = NotificationSettings(dingTalkAccessToken = "dt-tok")
        val result = DingTalkProvider(http, strictUnusedManager()).send(sampleReport, null, frozen)

        assertEquals(NotificationSendResult.Success, result)
        val obj = Json.parseToJsonElement(bodySlot.captured).jsonObject
        assertEquals("markdown", obj["msgtype"]!!.jsonPrimitive.content)
        val md = obj["markdown"]!!.jsonObject
        assertTrue(md["title"]!!.jsonPrimitive.content.contains("[PetitMeow]"))
        assertTrue(md["text"]!!.jsonPrimitive.content.contains("  \n"))
    }

    @Test
    fun kookSendsCardMessageAndHonorsSecondaryImageGuardWithFrozenSettings() = runTest {
        val http = mockk<HttpClientHelper>()
        val postedBodies = mutableListOf<String>()
        coEvery { http.post(any(), any(), any(), any()) } answers {
            postedBodies += secondArg<String>()
            jsonResponse(firstArg(), 200, """{"code":0,"message":"ok"}""")
        }
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 200, """{"code":0,"data":{"url":"https://img.kookapp.cn/a.jpg"}}""")
        }

        val frozen = NotificationSettings(kookBotToken = "k-tok", kookTargetId = "ch-1")
        val provider = KookProvider(http, strictUnusedManager())

        // 撤销发图许可 -> 仅发 CardMessage，不上传资产也不发 type=2
        val revoked = provider.send(sampleReport, sampleImage, frozen, canAttachImage = { false })
        assertEquals(NotificationSendResult.Success, revoked)
        val firstReq = Json.parseToJsonElement(postedBodies.single()).jsonObject
        assertEquals(10, firstReq["type"]!!.jsonPrimitive.int)
        coVerify(exactly = 0) { http.postMultipart(any(), any(), any()) }

        // 放行发图许可 -> 上传资产并发送 type=2
        val allowed = provider.send(sampleReport, sampleImage, frozen, canAttachImage = { true })
        assertEquals(NotificationSendResult.Success, allowed)
        coVerify(exactly = 1) { http.postMultipart(any(), any(), any()) }
        val imgReq = Json.parseToJsonElement(postedBodies.last()).jsonObject
        assertEquals(2, imgReq["type"]!!.jsonPrimitive.int)
    }

    @Test
    fun barkQmsgQmsgV3GotifyAndCustomWebhookUseNativePayloadsWithFrozenSettings() = runTest {
        val http = mockk<HttpClientHelper>()
        val bodySlot = slot<String>()
        coEvery { http.post(any(), capture(bodySlot), any(), any()) } answers {
            val url = firstArg<String>()
            when {
                url.contains("/push") -> jsonResponse(url, 200, """{"code":200}""")
                url.contains("/jsend/") -> jsonResponse(url, 200, """{"success":true}""")
                url.contains("/message") -> jsonResponse(url, 200, """{"id":7}""")
                else -> jsonResponse(url, 200, """{"ok":true}""")
            }
        }
        coEvery { http.postNoRedirectNoRetry(any(), capture(bodySlot), any(), any()) } answers {
            jsonResponse(firstArg(), 200, """{"ok":true}""")
        }

        // Bark
        val barkRes = BarkProvider(http, strictUnusedManager()).send(
            sampleReport,
            null,
            NotificationSettings(barkServer = "https://api.day.app", barkSendKey = "bk-1"),
        )
        assertEquals(NotificationSendResult.Success, barkRes)
        val barkJson = Json.parseToJsonElement(bodySlot.captured).jsonObject
        assertEquals("timeSensitive", barkJson["level"]!!.jsonPrimitive.content)
        assertTrue(bodySlot.captured.encodeToByteArray().size <= 4096)

        // Qmsg
        val qmsgRes = QmsgProvider(http, strictUnusedManager()).send(
            sampleReport,
            null,
            NotificationSettings(qmsgServer = "https://qmsg.example.com", qmsgKey = "qk-1", qmsgUser = "10001"),
        )
        assertEquals(NotificationSendResult.Success, qmsgRes)
        val qmsgText = Json.parseToJsonElement(bodySlot.captured).jsonObject["msg"]!!.jsonPrimitive.content
        assertFalse(qmsgText.contains("**"))

        // QmsgV3 (blank group omitted)
        val qmsgV3Res = QmsgV3Provider(http, strictUnusedManager()).send(
            sampleReport,
            null,
            NotificationSettings(qmsgV3Key = "qk-3", qmsgV3Group = " "),
        )
        assertEquals(NotificationSendResult.Success, qmsgV3Res)
        assertEquals(setOf("msg"), Json.parseToJsonElement(bodySlot.captured).jsonObject.keys)

        // Gotify
        val gotifyRes = GotifyProvider(http, strictUnusedManager()).send(
            sampleReport,
            null,
            NotificationSettings(gotifyServer = "https://gotify.example.com", gotifyToken = "gt-1"),
        )
        assertEquals(NotificationSendResult.Success, gotifyRes)
        val gotifyObj = Json.parseToJsonElement(bodySlot.captured).jsonObject
        assertEquals(8, gotifyObj["priority"]!!.jsonPrimitive.int)
        assertEquals(
            "text/markdown",
            gotifyObj["extras"]!!.jsonObject["client::display"]!!.jsonObject["contentType"]!!.jsonPrimitive.content,
        )

        // CustomWebhook
        val webhookRes = CustomWebhookProvider(http, strictUnusedManager()).send(
            sampleReport,
            null,
            NotificationSettings(
                customWebhookUrl = "https://hook.example.com/notify",
                customWebhookBody = """{"title":"{title}","content":"{content}","status":"{status}","summary":{summary_json}}""",
            ),
        )
        assertEquals(NotificationSendResult.Success, webhookRes)
        val webhookObj = Json.parseToJsonElement(bodySlot.captured).jsonObject
        assertEquals("error", webhookObj["status"]!!.jsonPrimitive.content)
        assertEquals("error", webhookObj["summary"]!!.jsonObject["status"]!!.jsonPrimitive.content)
    }
}
