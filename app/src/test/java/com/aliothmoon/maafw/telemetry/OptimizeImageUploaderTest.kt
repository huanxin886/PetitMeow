package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpExchange
import com.sun.net.httpserver.HttpServer
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import okhttp3.OkHttpClient
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class OptimizeImageUploaderTest {

    private val fakePmkKey = "pmk_0123456789abcdef0123456789abcdef"
    private val fakeDsn = "https://$fakePmkKey@telemetry.petitmeow.cn/1"
    private val fakeAnonId = "b".repeat(64)

    private data class CapturedImageRequest(
        val method: String,
        val path: String,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    private class LoopbackImageServer(
        private val handler: (HttpExchange, CapturedImageRequest) -> Pair<Int, String>,
    ) {
        val requests = CopyOnWriteArrayList<CapturedImageRequest>()
        private val executor = Executors.newCachedThreadPool()
        private val server: HttpServer = HttpServer.create(
            InetSocketAddress(InetAddress.getLoopbackAddress(), 0),
            0,
        ).apply {
            this.executor = this@LoopbackImageServer.executor
            createContext("/") { exchange ->
                val rawBody = exchange.requestBody.use { it.readBytes() }
                val headers = exchange.requestHeaders.entries.associate { (k, v) ->
                    k.lowercase() to v.joinToString(",")
                }
                val captured = CapturedImageRequest(
                    method = exchange.requestMethod,
                    path = exchange.requestURI.rawPath,
                    headers = headers,
                    body = rawBody,
                )
                requests += captured
                val (status, respBody) = handler(exchange, captured)
                val outBytes = respBody.toByteArray(Charsets.UTF_8)
                exchange.responseHeaders.add("Content-Type", "application/json; charset=utf-8")
                exchange.sendResponseHeaders(status, outBytes.size.toLong())
                exchange.responseBody.use { it.write(outBytes) }
            }
            start()
        }

        val baseUrl: String get() = "http://127.0.0.1:${server.address.port}"

        fun awaitRequests(minCount: Int, timeoutMs: Long = 5_000L): Boolean {
            val deadline = System.nanoTime() + timeoutMs * 1_000_000L
            while (requests.size < minCount && System.nanoTime() < deadline) {
                Thread.sleep(15L)
            }
            return requests.size >= minCount
        }

        fun close() {
            server.stop(0)
            executor.shutdownNow()
        }
    }

    private fun newHttpClient(): HttpClientHelper = HttpClientHelper(
        OkHttpClient.Builder()
            .connectTimeout(2, TimeUnit.SECONDS)
            .readTimeout(2, TimeUnit.SECONDS)
            .writeTimeout(2, TimeUnit.SECONDS)
            .build(),
    )

    private fun dualOptInActive(attachScreenshots: Boolean = true): ActiveTelemetry =
        ActiveTelemetry(
            dsn = fakeDsn,
            tracing = false,
            tracesSampleRate = 0.0,
            appName = "PetitMeow",
            appVersion = "v0.3.7-beta.4",
            environment = "beta",
            attachMaskedScreenshot = attachScreenshots,
        )

    private fun jpegPayload(seed: Int, size: Int = 256): ByteArray =
        ByteArray(size) { idx ->
            when (idx) {
                0 -> 0xFF.toByte()
                1 -> 0xD8.toByte()
                2 -> 0xFF.toByte()
                else -> ((idx + seed * 31) and 0xFF).toByte()
            }
        }

    @Test
    fun `streams single masked jpeg to optimize-images with exact protocol headers, scrubbed ASCII metadata, and sha256 dedup`() =
        runBlocking {
            val server = LoopbackImageServer { _, req ->
                val cat = req.headers["x-sample-category"].orEmpty()
                202 to """{"ok":true,"sample_id":1,"sha256":"abc","duplicate":false,"category":"$cat"}"""
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            val anonCalls = AtomicInteger(0)
            try {
                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = {
                        anonCalls.incrementAndGet()
                        fakeAnonId
                    },
                    secretsProvider = { listOf("UltraDynSecret99") },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 0L,
                    retryDelayMs = 10L,
                )

                val body1 = jpegPayload(1)

                // 未激活或仅主开（二级关）绝不接收、绝不触碰 anonIdProvider、零联网
                assertFalse(uploader.enqueue(OptimizeImageItem("run-1", "fishing", "hook", "t1", imageBytes = body1)))
                uploader.activate(dualOptInActive(attachScreenshots = false))
                assertFalse(uploader.enqueue(OptimizeImageItem("run-1", "fishing", "hook", "t1", imageBytes = body1)))
                assertEquals(0, server.requests.size)
                assertEquals(0, anonCalls.get())

                // 双开关开启 -> 校验白名单、uidMasked、大小上限与 SHA-256 去重
                uploader.activate(dualOptInActive(attachScreenshots = true))
                assertFalse(
                    "Unmasked image must be rejected",
                    uploader.enqueue(OptimizeImageItem("run-1", "fishing", imageBytes = body1, uidMasked = false)),
                )
                assertFalse(
                    "Non-whitelisted category must be rejected",
                    uploader.enqueue(OptimizeImageItem("run-1", "chat_popup", imageBytes = body1)),
                )
                assertFalse(
                    "Image exceeding 512 KiB backend cap must be rejected",
                    uploader.enqueue(
                        OptimizeImageItem(
                            runId = "run-1",
                            category = "stuck",
                            imageBytes = ByteArray(OptimizeImageUploader.MAX_IMAGE_BYTES + 1) { 0x11 },
                        ),
                    ),
                )

                val dirtyItem = OptimizeImageItem(
                    runId = "run-1 UID:12345678",
                    category = "pier_bypass",
                    stage = "bypass_enter\r\n\u4E2D\u6587 token=tok_secret_77",
                    tag = "pier UltraDynSecret99",
                    contentType = DatasetCaptureStore.CONTENT_TYPE_JPEG,
                    imageBytes = body1,
                )
                assertTrue(uploader.enqueue(dirtyItem))
                // 相同 SHA-256 的重复帧立即去重
                assertFalse(
                    "Duplicate sha256 frame must be deduplicated client-side",
                    uploader.enqueue(dirtyItem.copy(tag = "different_tag")),
                )

                assertTrue(server.awaitRequests(1))
                Thread.sleep(80L)
                assertEquals(1, server.requests.size)

                val req = server.requests.single()
                assertEquals("POST", req.method)
                assertEquals("/ingest/v1/optimize-images", req.path)
                assertEquals(fakePmkKey, req.headers["x-ingest-key"])
                assertEquals("image/jpeg", req.headers["content-type"])
                assertEquals("true", req.headers["x-uid-masked"])
                assertEquals("pier_bypass", req.headers["x-sample-category"])
                assertEquals("v0.3.7-beta.4", req.headers["x-app-version"])
                assertEquals(fakeAnonId, req.headers["x-client-anon-id"])
                assertArrayEquals(body1, req.body)

                // 所有可选文本头必须已脱敏且纯安全 ASCII
                val allOptionalHeaders = listOfNotNull(
                    req.headers["x-run-id"],
                    req.headers["x-sample-stage"],
                    req.headers["x-sample-tag"],
                ).joinToString(" | ")
                listOf("12345678", "tok_secret_77", "UltraDynSecret99", "\r", "\n").forEach { leaked ->
                    assertFalse("Sensitive or control chars leaked in header: $leaked -> $allOptionalHeaders", allOptionalHeaders.contains(leaked))
                }
                assertTrue(allOptionalHeaders.all { it in ' '..'~' })
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `enforces 16-frame and 2 MiB memory queue bounds, retries once on 429 or 5xx, drops 400-413 without retry, and cancels immediately on revoke`() =
        runBlocking {
            val statusCode = AtomicInteger(202)
            val requestEntered = CountDownLatch(1)
            val releaseServer = CountDownLatch(1)
            val blockFirst = AtomicInteger(0)
            val server = LoopbackImageServer { _, _ ->
                if (blockFirst.compareAndSet(1, 2)) {
                    requestEntered.countDown()
                    releaseServer.await(3, TimeUnit.SECONDS)
                }
                statusCode.get() to """{"ok":true}"""
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            val fakeClock = AtomicLong(10_000L)
            try {
                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = { fakeAnonId },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 0L,
                    retryDelayMs = 15L,
                    maxQueueFrames = 16,
                    maxQueueBytes = 2 * 1024 * 1024,
                    clock = { fakeClock.get() },
                )
                uploader.activate(dualOptInActive(true))

                // 1) 400 / 401 / 403 / 413 绝不重试
                for ((idx, nonRetryStatus) in listOf(400, 401, 403, 413).withIndex()) {
                    server.requests.clear()
                    statusCode.set(nonRetryStatus)
                    assertTrue(uploader.enqueue(OptimizeImageItem("r-nr-$idx", "stuck", imageBytes = jpegPayload(10 + idx))))
                    assertTrue(server.awaitRequests(1))
                    Thread.sleep(70L)
                    assertEquals("HTTP $nonRetryStatus must not retry", 1, server.requests.size)
                }

                // 2) 429 与 503 最多重试 1 次（总计 2 次请求）
                for ((idx, retryStatus) in listOf(429, 503).withIndex()) {
                    server.requests.clear()
                    statusCode.set(retryStatus)
                    assertTrue(uploader.enqueue(OptimizeImageItem("r-rt-$idx", "fish", imageBytes = jpegPayload(30 + idx))))
                    assertTrue(server.awaitRequests(2))
                    Thread.sleep(80L)
                    assertEquals("HTTP $retryStatus must retry at most once", 2, server.requests.size)
                }

                // 3) 有界队列：最多 16 帧（连续压入 20 帧不 flush，淘汰最旧 4 帧）
                server.requests.clear()
                statusCode.set(202)
                repeat(20) { i ->
                    assertTrue(
                        uploader.enqueue(
                            OptimizeImageItem("r-cap", "cast", tag = "t$i", imageBytes = jpegPayload(100 + i, size = 1024)),
                            triggerFlush = false,
                        ),
                    )
                }
                assertEquals(16, uploader.pendingCount())
                assertEquals(16 * 1024, uploader.pendingBytes())
                uploader.flushAsync()
                assertTrue(server.awaitRequests(16))
                assertEquals((4 until 20).map { "t$it" }, server.requests.map { it.headers["x-sample-tag"] })

                // 4) 总内存预算上限（2 MiB）：每帧 400 KiB 压入 6 帧 -> 最多留 5 帧（2000 KiB <= 2048 KiB）
                uploader.deactivateAndClear()
                uploader.activate(dualOptInActive(true))
                repeat(6) { i ->
                    assertTrue(
                        uploader.enqueue(
                            OptimizeImageItem("r-mem", "turnaround", tag = "m$i", imageBytes = jpegPayload(200 + i, size = 400 * 1024)),
                            triggerFlush = false,
                        ),
                    )
                }
                assertEquals(5, uploader.pendingCount())
                assertTrue(uploader.pendingBytes() <= OptimizeImageUploader.MAX_QUEUE_BYTES)
                uploader.deactivateAndClear()
                assertEquals(0, uploader.pendingCount())
                assertEquals(0, uploader.pendingBytes())

                // 5) 关闭开关秒撤：立即取消在途 OkHttp Call 并清空后续排队帧
                server.requests.clear()
                blockFirst.set(1)
                uploader.activate(dualOptInActive(true))
                assertTrue(uploader.enqueue(OptimizeImageItem("r-cancel", "fishing", tag = "c0", imageBytes = jpegPayload(300))))
                assertTrue("First request should reach server", requestEntered.await(3, TimeUnit.SECONDS))
                assertTrue(uploader.enqueue(OptimizeImageItem("r-cancel", "fishing", tag = "c1", imageBytes = jpegPayload(301))))
                assertEquals(1, uploader.pendingCount())

                uploader.deactivateAndClear()
                assertEquals(0, uploader.pendingCount())
                assertEquals(0, uploader.pendingBytes())
                assertFalse(uploader.hasActiveUpload())

                releaseServer.countDown()
                Thread.sleep(100L)
                assertEquals("Queued frame c1 must never be uploaded after deactivateAndClear", 1, server.requests.size)

                // 6) 最小发送节流间隔：连发 2 帧须满足 minSendIntervalMs 间隔平滑发送
                server.requests.clear()
                statusCode.set(202)
                val throttledUploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = { fakeAnonId },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 120L,
                    retryDelayMs = 10L,
                )
                throttledUploader.activate(dualOptInActive(true))
                val t0 = System.currentTimeMillis()
                assertTrue(throttledUploader.enqueue(OptimizeImageItem("r-thr", "fishing", tag = "th1", imageBytes = jpegPayload(401))))
                assertTrue(throttledUploader.enqueue(OptimizeImageItem("r-thr", "fishing", tag = "th2", imageBytes = jpegPayload(402))))
                assertTrue(server.awaitRequests(2))
                val elapsed = System.currentTimeMillis() - t0
                assertTrue("Expected throttled interval >= 90ms, got ${elapsed}ms", elapsed >= 90L)
                throttledUploader.deactivateAndClear()
            } finally {
                releaseServer.countDown()
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `sanitizeHeaderValue strips raw IPv4 and IPv6 addresses`() {
        val v4 = OptimizeImageUploader.sanitizeHeaderValue("host=192.168.1.42:8080 ok", 64)
        assertNotNull(v4)
        assertFalse("IPv4 must be redacted: $v4", v4!!.contains("192.168.1.42"))
        assertTrue("Expected [ip] marker: $v4", v4.contains("[ip]"))

        val v6 = OptimizeImageUploader.sanitizeHeaderValue("peer 2001:db8:85a3::8a2e:370:7334 end", 64)
        assertNotNull(v6)
        assertFalse("IPv6 must be redacted: $v6", v6!!.contains("2001:db8"))
        assertTrue("Expected [ip] marker: $v6", v6.contains("[ip]"))
    }

    @Test
    fun `accepts all 5 new categories and preserves structured model-reason X-Sample-Tag header`() =
        runBlocking {
            val expectedCategories = setOf(
                "stuck",
                "fishing",
                "fish",
                "cast",
                "turnaround",
                "pier_bypass",
                "white_line",
                "inland_seg",
                "coastal_seg",
                "beachcombing",
                "woodcut",
            )
            assertEquals(expectedCategories, OptimizeImageUploader.VALID_CATEGORIES)

            val server = LoopbackImageServer { _, req ->
                val cat = req.headers["x-sample-category"].orEmpty()
                202 to """{"ok":true,"category":"$cat"}"""
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = { fakeAnonId },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 0L,
                    retryDelayMs = 10L,
                )
                uploader.activate(dualOptInActive(attachScreenshots = true))

                val newItems = listOf(
                    Triple("white_line", "route_lost", "model:inland_seg_v7|reason:route_lost"),
                    Triple("inland_seg", "seg_fg_drop", "model:inland_seg_v7|reason:hard"),
                    Triple("coastal_seg", "seg_uncertainty", "model:coastal_seg|reason:hard"),
                    Triple("beachcombing", "det_borderline", "model:beachcombing_det_crop|reason:uniform"),
                    Triple("woodcut", "uniform_sample", "model:chop_viewgen_seg|reason:uniform"),
                )
                newItems.forEachIndexed { idx, (cat, stage, tag) ->
                    assertTrue(
                        "Must enqueue new category $cat",
                        uploader.enqueue(
                            OptimizeImageItem(
                                runId = "run-new-cat",
                                category = cat,
                                stage = stage,
                                tag = tag,
                                imageBytes = jpegPayload(700 + idx),
                            ),
                        ),
                    )
                }

                assertTrue(server.awaitRequests(newItems.size))
                val uploaded = server.requests.map {
                    Triple(
                        it.headers["x-sample-category"],
                        it.headers["x-sample-stage"],
                        it.headers["x-sample-tag"],
                    )
                }
                assertEquals(newItems, uploaded)
                uploader.deactivateAndClear()
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `streams webp CapturedFrame and honors clamped Retry-After on 429 while falling back on invalid headers`() =
        runBlocking {
            val attemptCounter = AtomicInteger(0)
            val mode = AtomicReference("webp_ok")
            val server = LoopbackImageServer { exchange, req ->
                when (mode.get()) {
                    "webp_ok" -> 202 to """{"ok":true,"category":"${req.headers["x-sample-category"]}"}"""
                    "retry_after_1s" -> {
                        if (attemptCounter.incrementAndGet() == 1) {
                            exchange.responseHeaders.add("Retry-After", "1")
                            429 to """{"ok":false}"""
                        } else {
                            202 to """{"ok":true}"""
                        }
                    }
                    "retry_after_invalid" -> {
                        if (attemptCounter.incrementAndGet() == 1) {
                            exchange.responseHeaders.add("Retry-After", "Wed, 21 Oct 2026 07:28:00 GMT")
                            503 to """{"ok":false}"""
                        } else {
                            202 to """{"ok":true}"""
                        }
                    }
                    else -> 202 to """{"ok":true}"""
                }
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = { fakeAnonId },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 0L,
                    retryDelayMs = 15L,
                )
                uploader.activate(dualOptInActive(attachScreenshots = true))

                // 1) WebP CapturedFrame 完整透传 image/webp 与字节流
                val webpBytes = byteArrayOf(
                    'R'.code.toByte(), 'I'.code.toByte(), 'F'.code.toByte(), 'F'.code.toByte(),
                    0x18, 0x00, 0x00, 0x00,
                    'W'.code.toByte(), 'E'.code.toByte(), 'B'.code.toByte(), 'P'.code.toByte(),
                    0x01, 0x02, 0x03, 0x04,
                )
                val capturedFrame = DatasetCaptureStore.CapturedFrame(
                    runId = "run-webp-1",
                    category = "coastal_seg",
                    stage = "seg_fg_drop",
                    tag = "webp_1",
                    contentType = DatasetCaptureStore.CONTENT_TYPE_WEBP,
                    imageBytes = webpBytes,
                    sha256 = "",
                    capturedAtMs = 1_000L,
                    file = java.io.File("0001_webp_1.webp"),
                )
                assertTrue(uploader.enqueue(capturedFrame))
                assertTrue(server.awaitRequests(1))
                assertEquals("image/webp", server.requests.single().headers["content-type"])
                assertArrayEquals(webpBytes, server.requests.single().body)

                // 2) 429 + Retry-After: 1 -> 遵守 1s 退避并重试成功
                server.requests.clear()
                attemptCounter.set(0)
                mode.set("retry_after_1s")
                val t0 = System.currentTimeMillis()
                assertTrue(uploader.enqueue(OptimizeImageItem("run-ra-1", "stuck", imageBytes = jpegPayload(801))))
                assertTrue(server.awaitRequests(2, timeoutMs = 4_000L))
                val elapsedRetryAfter = System.currentTimeMillis() - t0
                assertTrue(
                    "Expected Retry-After: 1 delay >= 850ms, got ${elapsedRetryAfter}ms",
                    elapsedRetryAfter >= 850L,
                )

                // 3) 503 + HTTP-date Retry-After -> 回退 retryDelayMs (15ms) 快速重试
                server.requests.clear()
                attemptCounter.set(0)
                mode.set("retry_after_invalid")
                val t1 = System.currentTimeMillis()
                assertTrue(uploader.enqueue(OptimizeImageItem("run-ra-2", "fish", imageBytes = jpegPayload(802))))
                assertTrue(server.awaitRequests(2, timeoutMs = 3_000L))
                val elapsedFallback = System.currentTimeMillis() - t1
                assertTrue(
                    "Expected HTTP-date Retry-After fallback (< 700ms), got ${elapsedFallback}ms",
                    elapsedFallback < 700L,
                )
                uploader.deactivateAndClear()
            } finally {
                scope.cancel()
                server.close()
            }
        }

    @Test
    fun `upload gate pause avoids spin loop, keeps bounded FIFO queue, resumes after recovery, and clears on revoke`() =
        runBlocking {
            val gateChecks = AtomicInteger(0)
            val firstCheckLatch = AtomicReference(CountDownLatch(1))
            val gateDecision = AtomicReference(UploadGateDecision.pause(UploadGatePauseReason.CELLULAR_OR_METERED))
            val sentTags = CopyOnWriteArrayList<String>()
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = { _, _, headers, _ ->
                        sentTags += headers["X-Sample-Tag"].orEmpty()
                        TelemetryHttpResponse(statusCode = 202)
                    },
                    anonIdProvider = { fakeAnonId },
                    minSendIntervalMs = 0L,
                    retryDelayMs = 10L,
                    maxQueueFrames = 16,
                    maxQueueBytes = 2 * 1024 * 1024,
                    uploadGate = OptimizeUploadGate {
                        gateChecks.incrementAndGet()
                        firstCheckLatch.get().countDown()
                        gateDecision.get()
                    },
                )
                uploader.activate(dualOptInActive(attachScreenshots = true))

                // 1) 门禁暂停态入队 1 帧：只评估 1 次门禁即退出 drain，绝不触发 finally 死循环空转
                assertTrue(uploader.enqueue(OptimizeImageItem("run-gate", "fishing", tag = "g0", imageBytes = jpegPayload(900))))
                assertTrue("Expected initial gate check", firstCheckLatch.get().await(2, TimeUnit.SECONDS))
                Thread.sleep(150L)
                assertEquals("Gate pause must NOT spin-loop drain", 1, gateChecks.get())
                assertEquals("Zero frames uploaded while paused", 0, sentTags.size)
                assertEquals(1, uploader.pendingCount())
                assertFalse("Drain job must exit cleanly while paused", uploader.hasActiveUpload())

                // 2) 暂停期间继续压入 19 帧（共 20 帧）仍受 16 帧 FIFO 上限封顶且不空转
                for (i in 1..19) {
                    assertTrue(
                        uploader.enqueue(
                            OptimizeImageItem("run-gate", "fishing", tag = "g$i", imageBytes = jpegPayload(900 + i)),
                            triggerFlush = false,
                        ),
                    )
                }
                assertEquals(16, uploader.pendingCount())
                assertEquals(1, gateChecks.get())

                // 3) 门禁恢复后调用 flushAsync() 自动按 FIFO 续传剩余 16 帧（g4..g19）
                gateDecision.set(UploadGateDecision.ALLOW)
                uploader.flushAsync()
                val deadline = System.nanoTime() + 3_000L * 1_000_000L
                while ((sentTags.size < 16 || uploader.hasActiveUpload()) && System.nanoTime() < deadline) {
                    Thread.sleep(15L)
                }
                assertEquals((4..19).map { "g$it" }, sentTags.toList())
                assertEquals(0, uploader.pendingCount())
                assertFalse(uploader.hasActiveUpload())

                // 4) 再次暂停入队后撤回授权 -> 立即清空，恢复后绝不补发
                sentTags.clear()
                gateChecks.set(0)
                val revokeCheckLatch = CountDownLatch(1)
                firstCheckLatch.set(revokeCheckLatch)
                gateDecision.set(UploadGateDecision.pause(UploadGatePauseReason.LOW_BATTERY))
                assertTrue(uploader.enqueue(OptimizeImageItem("run-gate-rev", "stuck", tag = "rev1", imageBytes = jpegPayload(950))))
                assertTrue("Expected gate check before revoke", revokeCheckLatch.await(2, TimeUnit.SECONDS))
                Thread.sleep(100L)
                assertEquals(1, gateChecks.get())
                assertEquals(1, uploader.pendingCount())

                uploader.deactivateAndClear()
                assertEquals(0, uploader.pendingCount())
                assertEquals(0, uploader.pendingBytes())

                gateDecision.set(UploadGateDecision.ALLOW)
                uploader.flushAsync()
                Thread.sleep(80L)
                assertTrue("Revoked queue must remain empty after gate recovery", sentTags.isEmpty())
            } finally {
                scope.cancel()
            }
        }
}
