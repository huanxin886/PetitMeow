package com.aliothmoon.maafw.util

import com.aliothmoon.maafw.notification.DeliveryEvidence
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.notification.provider.CustomWebhookProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.sun.net.httpserver.HttpServer
import io.mockk.coEvery
import io.mockk.mockk
import kotlinx.coroutines.runBlocking
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.UnknownHostException
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

class WebhookNetworkGuardTest {

    @Test
    fun `validateWebhookUrl enforces hard denies, CGNAT opt-in, and invalid schemes`() {
        val invalidUrls = listOf(
            "",
            "   ",
            "not-a-url",
            "file:///etc/passwd",
            "ftp://1.1.1.1/file",
            "https://",
            "http://example.com/\nheader",
            "http://169.254.169.254/latest/meta-data/",
            "http://[fd00:ec2::254]/latest/meta-data/",
            "http://168.63.129.16/machine",
            "http://0.0.0.0/",
            "http://[::]/",
            "http://100.100.100.200/",
            "http://[::ffff:100.100.100.200]/",
            "http://[fe80::1]/",
        )
        for (url in invalidUrls) {
            for (allowLocal in listOf(false, true)) {
                val res = WebhookNetworkGuard.validateWebhookUrl(url, allowLocalNetwork = allowLocal)
                assertTrue("Expected InvalidUrl for $url (allowLocal=$allowLocal), got $res", res is WebhookNetworkGuard.UrlCheckResult.InvalidUrl)
            }
        }

        val localGatedUrls = listOf(
            "http://127.0.0.1:8080/notify",
            "http://[::1]:8080/notify",
            "http://10.1.2.3/notify",
            "http://172.16.0.1/notify",
            "http://192.168.1.1/notify",
            "https://100.64.0.1/notify",
            "https://100.99.255.254/notify",
            "https://100.101.0.1/notify",
            "https://100.127.255.254/notify",
            "https://[::ffff:100.64.0.1]/notify",
            "http://[::ffff:127.0.0.1]/notify",
            "http://0x7f000001/notify",
            "http://2130706433/notify",
            "http://0177.0.0.1/notify",
            "http://127.1/notify",
            "https://[fd00::1]/notify",
            "http://localhost:8080/notify",
        )
        for (url in localGatedUrls) {
            val denied = WebhookNetworkGuard.validateWebhookUrl(url, allowLocalNetwork = false)
            assertTrue("Expected PrivateDenied for $url, got $denied", denied is WebhookNetworkGuard.UrlCheckResult.PrivateDenied)
            val allowed = WebhookNetworkGuard.validateWebhookUrl(url, allowLocalNetwork = true)
            assertTrue("Expected Allowed when opt-in for $url, got $allowed", allowed is WebhookNetworkGuard.UrlCheckResult.Allowed)
        }

        val publicOk = WebhookNetworkGuard.validateWebhookUrl("https://1.1.1.1/hook", allowLocalNetwork = false)
        assertTrue(publicOk is WebhookNetworkGuard.UrlCheckResult.Allowed)
    }

    @Test
    fun `resolveBounded holds semaphore permit until blocking lookup returns and rejects mixed disallowed IPs`() {
        val semaphore = Semaphore(1)
        val started = CountDownLatch(1)
        val releaseLookup = CountDownLatch(1)

        val timedOut = try {
            WebhookNetworkGuard.resolveBounded(
                hostname = "slow.example.test",
                allowLocalNetwork = false,
                semaphore = semaphore,
                timeoutMs = 80L,
                lookup = {
                    started.countDown()
                    releaseLookup.await(5, TimeUnit.SECONDS)
                    listOf(InetAddress.getByName("1.1.1.1"))
                },
            )
            false
        } catch (_: UnknownHostException) {
            true
        }
        assertTrue("Expected slow DNS lookup to time out", timedOut)
        assertTrue(started.await(2, TimeUnit.SECONDS))
        // 超时后阻塞解析尚未结束，许可必须仍被占用，防止慢 DNS 堆积后台线程
        assertEquals(0, semaphore.availablePermits())

        releaseLookup.countDown()
        val deadline = System.currentTimeMillis() + 2_000L
        while (semaphore.availablePermits() == 0 && System.currentTimeMillis() < deadline) {
            Thread.sleep(10L)
        }
        assertEquals(1, semaphore.availablePermits())

        // 混合公网 + 私网记录时必须 fail-closed
        val mixedBlocked = try {
            WebhookNetworkGuard.resolveBounded(
                hostname = "mixed.example.test",
                allowLocalNetwork = false,
                lookup = {
                    listOf(
                        InetAddress.getByName("1.1.1.1"),
                        InetAddress.getByName("100.64.0.1"),
                    )
                },
            )
            null
        } catch (e: WebhookNetworkGuard.WebhookAddressBlockedException) {
            e
        }
        assertTrue("Mixed public + CGNAT must be PrivateDenied without opt-in", mixedBlocked?.privateDenied == true)

        val mixedAllowed = WebhookNetworkGuard.resolveBounded(
            hostname = "mixed.example.test",
            allowLocalNetwork = true,
            lookup = {
                listOf(
                    InetAddress.getByName("1.1.1.1"),
                    InetAddress.getByName("100.64.0.1"),
                )
            },
        )
        assertEquals(2, mixedAllowed.size)
    }

    @Test
    fun `CustomWebhookProvider enforces local opt-in, rejects redirects, and requires 2xx end-to-end`() = runBlocking {
        val originHits = AtomicInteger(0)
        val redirectSinkHits = AtomicInteger(0)
        val statusToReturn = AtomicInteger(200)

        val sinkServer = HttpServer.create(InetSocketAddress("127.0.0.1", 0), 0)
        sinkServer.createContext("/sink") { exchange ->
            redirectSinkHits.incrementAndGet()
            exchange.sendResponseHeaders(200, 0)
            exchange.responseBody.close()
        }
        sinkServer.start()

        val originServer = HttpServer.create(InetSocketAddress("127.0.0.1", 0), 0)
        originServer.createContext("/hook") { exchange ->
            originHits.incrementAndGet()
            exchange.requestBody.use { it.readBytes() }
            val code = statusToReturn.get()
            exchange.responseHeaders.set("Connection", "close")
            if (code in 300..399) {
                exchange.responseHeaders.add("Location", "http://127.0.0.1:${sinkServer.address.port}/sink")
            }
            val body = "resp".toByteArray(Charsets.UTF_8)
            exchange.sendResponseHeaders(code, if (code == 204) -1L else body.size.toLong())
            exchange.responseBody.use { if (code != 204) it.write(body) }
        }
        originServer.start()

        try {
            val http = HttpClientHelper(OkHttpClient())
            val hookUrl = "http://127.0.0.1:${originServer.address.port}/hook"
            fun mgr(settings: NotificationSettings): NotificationSettingsManager = mockk {
                coEvery { current() } returns settings
            }

            // 1. 默认未授权内网 -> 直接拒绝，绝不触达本地监听端口
            val deniedRes = CustomWebhookProvider(
                http,
                mgr(NotificationSettings(customWebhookUrl = hookUrl, customWebhookBody = """{"t":"{title}"}""")),
            ).send("title", "body")
            assertTrue(deniedRes is NotificationSendResult.Failed)
            assertEquals(DeliveryEvidence.Failed("private_webhook_denied"), (deniedRes as NotificationSendResult.Failed).evidenceOverride)
            assertEquals(0, originHits.get())

            // 2. 云元数据即使开启内网授权也硬拒绝
            val metaRes = CustomWebhookProvider(
                http,
                mgr(
                    NotificationSettings(
                        customWebhookUrl = "http://100.100.100.200/latest/meta-data/",
                        customWebhookBody = """{"t":"{title}"}""",
                        customWebhookAllowLocalNetwork = "true",
                    ),
                ),
            ).send("title", "body")
            assertTrue(metaRes is NotificationSendResult.Failed)
            assertEquals(DeliveryEvidence.Failed("invalid_url"), (metaRes as NotificationSendResult.Failed).evidenceOverride)

            // 3. 显式授权内网 -> 200/204 成功，302 拒绝且绝不跟随，503 返回 Failed
            val localSettings = NotificationSettings(
                customWebhookUrl = hookUrl,
                customWebhookBody = """{"t":"{title}"}""",
                customWebhookAllowLocalNetwork = "true",
            )
            val localProvider = CustomWebhookProvider(http, mgr(localSettings))

            statusToReturn.set(200)
            assertEquals(NotificationSendResult.Success, localProvider.send("t", "b"))

            statusToReturn.set(204)
            assertEquals(NotificationSendResult.Success, localProvider.send("t", "b"))

            statusToReturn.set(302)
            val redirRes = localProvider.send("t", "b")
            assertTrue(redirRes is NotificationSendResult.Failed)
            assertEquals(DeliveryEvidence.Failed("redirect_302"), (redirRes as NotificationSendResult.Failed).evidenceOverride)
            assertEquals(0, redirectSinkHits.get())

            statusToReturn.set(503)
            val errRes = localProvider.send("t", "b")
            assertTrue(errRes is NotificationSendResult.Failed)
            assertEquals(DeliveryEvidence.Failed("http_503"), (errRes as NotificationSendResult.Failed).evidenceOverride)
        } finally {
            originServer.stop(0)
            sinkServer.stop(0)
        }
    }
}
