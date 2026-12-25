package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.mockk
import io.mockk.slot
import kotlinx.coroutines.runBlocking
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Test

class ServerChanProviderTest {

    private fun send(client: HttpClientHelper, sendKey: String) = runBlocking {
        val manager = mockk<NotificationSettingsManager> {
            coEvery { current() } returns NotificationSettings(serverChanSendKey = sendKey)
        }
        ServerChanProvider(client, manager).send("t", "c")
    }

    private fun okResponse(url: String, body: String = """{"code":0}""") = Response.Builder()
        .request(Request.Builder().url(url).build())
        .protocol(Protocol.HTTP_1_1)
        .code(200)
        .message("OK")
        .body(body.toResponseBody("application/json; charset=utf-8".toMediaType()))
        .build()

    @Test
    fun routesBySendKeyPrefix() {
        val cases = mapOf(
            "scx-12345-AbCdEf" to "https://12345.max.ft07.com/scx-12345-AbCdEf.send",
            "scx-12345678901234567890-AbCdEf" to
                "https://12345678901234567890.max.ft07.com/scx-12345678901234567890-AbCdEf.send",
            " \tscx-12345-AbCdEf\n " to "https://12345.max.ft07.com/scx-12345-AbCdEf.send",
            "sctp12345tAbCdEf" to "https://12345.push.ft07.com/send/sctp12345tAbCdEf.send",
            "SCT12345TAbCdEf" to "https://sctapi.ftqq.com/SCT12345TAbCdEf.send",
            "SCX-12345-AbCdEf" to "https://sctapi.ftqq.com/SCX-12345-AbCdEf.send",
        )
        for ((key, expected) in cases) {
            val urlSlot = slot<String>()
            val client = mockk<HttpClientHelper> {
                coEvery { postForm(capture(urlSlot), any()) } answers { okResponse(urlSlot.captured) }
            }
            assertEquals(NotificationSendResult.Success, send(client, key))
            assertEquals(expected, urlSlot.captured)
        }
    }

    @Test
    fun rejectsMalformedScxKeysWithoutNetworkCall() {
        val invalid = listOf(
            "scx-",
            "scx-0-abc",
            "scx-123-",
            "scx-abc-def",
            "scx-123456789012345678901-abc",
            "scx-123",
            "scx-123-abc/../../evil",
            "scx-123-abc?foo=1",
            "scx-123-abc#frag",
        )
        val client = mockk<HttpClientHelper>()
        for (key in invalid) {
            val result = send(client, key) as NotificationSendResult.Failed
            assertEquals(
                "key=$key",
                R.string.notification_err_serverchan_scx_fmt,
                (result.message as UiText.Resource).resId,
            )
        }
        val invalidSctp = listOf("sctp0tabc", "sctp123t../evil", "sctp123tabc?x=1", "sctp123t")
        for (key in invalidSctp) {
            val result = send(client, key) as NotificationSendResult.Failed
            assertEquals(
                "key=$key",
                R.string.notification_err_serverchan_sctp_fmt,
                (result.message as UiText.Resource).resId,
            )
        }
        val invalidDefault = listOf("SCT123/evil", "SCT123?x=1", "SCT123#frag", "SCT 123")
        for (key in invalidDefault) {
            val result = send(client, key) as NotificationSendResult.Failed
            assertEquals(
                "key=$key",
                R.string.notification_err_serverchan_key_fmt,
                (result.message as UiText.Resource).resId,
            )
        }
        coVerify(exactly = 0) { client.postForm(any(), any()) }
    }
}
