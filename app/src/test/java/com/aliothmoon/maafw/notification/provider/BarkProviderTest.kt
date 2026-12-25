package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationDeliveryGuard
import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationReportStatus
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.mockk
import kotlinx.coroutines.runBlocking
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class BarkProviderTest {

    private fun response(
        code: Int,
        body: String,
        retryAfter: String? = null,
    ): Response = Response.Builder()
        .request(Request.Builder().url("https://api.day.app/push").build())
        .protocol(Protocol.HTTP_1_1)
        .code(code)
        .message("status-$code")
        .apply { if (retryAfter != null) header("Retry-After", retryAfter) }
        .body(body.toResponseBody("application/json; charset=utf-8".toMediaType()))
        .build()

    private fun manager(settings: NotificationSettings = NotificationSettings(barkSendKey = "SyntheticBarkKey22")) =
        mockk<NotificationSettingsManager> { coEvery { current() } returns settings }

    @Test
    fun `canonicalizes default and known Bark levels`() {
        assertEquals("active", BarkLevel.canonicalize(null))
        assertEquals("active", BarkLevel.canonicalize(""))
        assertEquals("active", BarkLevel.canonicalize("  active  "))
        assertEquals("timeSensitive", BarkLevel.canonicalize("timesensitive"))
        assertEquals("critical", BarkLevel.canonicalize("CRITICAL"))
        assertEquals("passive", BarkLevel.canonicalize("passive"))
        assertEquals("active", BarkLevel.canonicalize("unknown-level"))

        assertTrue(BarkLevel.isDefault(null))
        assertTrue(BarkLevel.isDefault(""))
        assertTrue(BarkLevel.isDefault("active"))
        assertFalse(BarkLevel.isDefault("critical"))
        assertEquals("", BarkLevel.normalizeForFingerprint(null))
        assertEquals("", BarkLevel.normalizeForFingerprint(""))
        assertEquals("", BarkLevel.normalizeForFingerprint("active"))
        assertEquals("timeSensitive", BarkLevel.normalizeForFingerprint("timeSensitive"))
    }

    @Test
    fun `http 429 retries with bounded backoff and succeeds`() = runBlocking {
        val waits = mutableListOf<Long>()
        val client = mockk<HttpClientHelper>()
        coEvery { client.post(any(), any(), any()) } returnsMany listOf(
            response(429, "", retryAfter = "2"),
            response(200, """{"code":200,"message":"success"}"""),
        )
        val provider = BarkProvider(
            httpClient = client,
            settingsManager = manager(),
            delayFn = { waits += it },
            maxRateLimitRetries = 2,
            maxBackoffMs = 5_000L,
        )

        val result = provider.send("Title", "Body")

        assertEquals(NotificationSendResult.Success, result)
        assertEquals(listOf(2_000L), waits)
        coVerify(exactly = 2) { client.post(any(), any(), any()) }
    }

    @Test
    fun `http 429 and json business code 429 expose distinct labels with retry-after`() = runBlocking {
        val clientHttp = mockk<HttpClientHelper>()
        coEvery { clientHttp.post(any(), any(), any()) } returns response(429, "", retryAfter = "30")
        val httpProvider = BarkProvider(
            httpClient = clientHttp,
            settingsManager = manager(),
            delayFn = {},
            maxRateLimitRetries = 2,
            maxBackoffMs = 5_000L,
        )
        val httpFailed = httpProvider.send("Title", "Body") as NotificationSendResult.Failed
        val httpMsg = httpFailed.message as UiText.Resource
        assertEquals(R.string.notification_err_bark_rate_limited_retry_after, httpMsg.resId)
        assertEquals(30L, httpMsg.args[0])
        assertEquals(R.string.notification_err_bark_http_429_label, (httpMsg.args[1] as UiText.Resource).resId)
        assertEquals(DeliveryEvidence.Failed("bark_rate_limited"), httpFailed.evidenceOverride)

        val clientCode = mockk<HttpClientHelper>()
        coEvery { clientCode.post(any(), any(), any()) } returns response(
            200,
            """{"code":429,"message":"rate limit","timestamp":1725659426}""",
            retryAfter = "30",
        )
        val codeProvider = BarkProvider(
            httpClient = clientCode,
            settingsManager = manager(),
            delayFn = {},
            maxRateLimitRetries = 2,
            maxBackoffMs = 5_000L,
        )
        val codeFailed = codeProvider.send("Title", "Body") as NotificationSendResult.Failed
        val codeMsg = codeFailed.message as UiText.Resource
        assertEquals(R.string.notification_err_bark_rate_limited_retry_after, codeMsg.resId)
        assertEquals(30L, codeMsg.args[0])
        assertEquals(R.string.notification_err_bark_code_429_label, (codeMsg.args[1] as UiText.Resource).resId)
    }

    @Test
    fun `429 retry respects deliveryGuard cancellation`() = runBlocking {
        val client = mockk<HttpClientHelper>()
        coEvery { client.post(any(), any(), any()) } returns response(429, "", retryAfter = "1")
        val provider = BarkProvider(
            httpClient = client,
            settingsManager = manager(),
            delayFn = {},
            maxRateLimitRetries = 2,
            maxBackoffMs = 5_000L,
        )
        val guard = NotificationDeliveryGuard { attempt -> attempt == 0 }
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "2026-12-25",
            title = "Done",
            summary = "OK",
        )
        try {
            provider.send(report, deliveryGuard = guard)
            fail("expected DeliveryAbortedByGuardException on retry")
        } catch (_: DeliveryAbortedByGuardException) {
            // expected
        }
        coVerify(exactly = 1) { client.post(any(), any(), any()) }
    }

    @Test
    fun `rejects malformed bark server url as config failure without network call`() = runBlocking {
        val client = mockk<HttpClientHelper>()
        val badUrls = listOf("https://bad host/path", "ftp://api.day.app", "not-a-url")
        for (bad in badUrls) {
            val mgr = mockk<NotificationSettingsManager> {
                coEvery { current() } returns NotificationSettings(barkServer = bad, barkSendKey = "k")
            }
            val result = BarkProvider(httpClient = client, settingsManager = mgr).send("Title", "Body")
                as NotificationSendResult.Failed
            assertEquals(
                "url=$bad",
                R.string.notification_err_bark_server_invalid,
                (result.message as UiText.Resource).resId,
            )
            assertEquals(DeliveryEvidence.Failed("config_invalid"), result.evidenceOverride)
        }
        coVerify(exactly = 0) { client.post(any(), any(), any()) }
    }
}
