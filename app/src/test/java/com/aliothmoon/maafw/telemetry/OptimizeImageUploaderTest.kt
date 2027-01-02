package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.media.EncodedScreenshot
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.util.HttpClientHelper
import com.sun.net.httpserver.HttpExchange
import com.sun.net.httpserver.HttpServer
import java.io.File
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.double
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import okhttp3.OkHttpClient
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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
    fun `accepts all 12 categories including backpack and preserves structured model-reason X-Sample-Tag header`() =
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
                "backpack",
                "hud",
            )
            assertEquals(expectedCategories, OptimizeImageUploader.VALID_CATEGORIES)
            assertEquals(24, OptimizeImageUploader.MAX_QUEUE_FRAMES)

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
                    Triple("backpack", "slot_uncertain", "model:backpack_item|reason:hard"),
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

    @Test
    fun `sanitizes X-Sample-Meta header with scrubbing, ASCII escaping, priority-key fallback, and end-to-end CapturedFrame passthrough`() =
        runBlocking {
            // 1) 非 JSON / 非对象 / 空对象必须返回 null
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader(null))
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader("   "))
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader("not-json"))
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader("[1,2,3]"))
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader("\"hello\""))
            assertNull(OptimizeImageUploader.sanitizeMetaJsonHeader("{}"))

            // 2) 敏感字段脱敏 + 非 ASCII 安全转义为 \uXXXX + 控制字符清理
            val dirtyUnicodeJson = buildJsonObject {
                put("model", "backpack_item")
                put("ep", "ort_int8")
                put("label", "星布谷地\u007F花卉")
                put("uid", "12345678")
                put("client_ip", "10.0.0.42")
                put("note", "peer=192.168.0.5 secret=DynSecretX88")
                put("conf", 0.58)
            }.toString()
            val cleanHeader = OptimizeImageUploader.sanitizeMetaJsonHeader(
                raw = dirtyUnicodeJson,
                dynamicSecrets = listOf("DynSecretX88"),
            )
            assertNotNull(cleanHeader)
            assertTrue("X-Sample-Meta must be strict printable ASCII", cleanHeader!!.all { it in ' '..'~' })
            assertTrue("Non-ASCII characters must be \\uXXXX escaped", cleanHeader.contains("\\u"))
            listOf("12345678", "10.0.0.42", "192.168.0.5", "DynSecretX88").forEach { leaked ->
                assertFalse("Secret leaked into X-Sample-Meta: $leaked -> $cleanHeader", cleanHeader.contains(leaked))
            }
            val parsedClean = Json.parseToJsonElement(cleanHeader).jsonObject
            assertEquals("backpack_item", parsedClean["model"]!!.jsonPrimitive.content)
            assertEquals("星布谷地\u007F花卉", parsedClean["label"]!!.jsonPrimitive.content)
            assertEquals(DatasetCaptureStore.REDACTED_IP, parsedClean["client_ip"]!!.jsonPrimitive.content)

            // 3) 超出 1024 字节时保留高价值核心键，产出合法紧凑 JSON
            val oversizedWithPriority = buildJsonObject {
                put("model", "beachcombing_det")
                put("variant", "int8")
                put("ep", "ort_cpu")
                put("reason", "hard")
                put("conf", 0.44)
                put("ms", 18)
                put("debug_blob", "x".repeat(1500))
            }.toString()
            val trimmedPriority = OptimizeImageUploader.sanitizeMetaJsonHeader(oversizedWithPriority)
            assertNotNull(trimmedPriority)
            assertTrue(trimmedPriority!!.length <= OptimizeImageUploader.MAX_META_HEADER_BYTES)
            val parsedTrimmed = Json.parseToJsonElement(trimmedPriority).jsonObject
            assertEquals("beachcombing_det", parsedTrimmed["model"]!!.jsonPrimitive.content)
            assertEquals("hard", parsedTrimmed["reason"]!!.jsonPrimitive.content)
            assertEquals(18, parsedTrimmed["ms"]!!.jsonPrimitive.int)
            assertFalse("Non-priority oversized key must be dropped", "debug_blob" in parsedTrimmed)

            // 4) 核心键含单个超长字段时跳过该超长键并保住其他核心键；完全放不下时返回 null 绝不发畸形 JSON
            val oversizedPriorityField = buildJsonObject {
                put("model", "woodcut")
                put("label", "z".repeat(1200))
                put("ms", 12)
            }.toString()
            val greedyKept = OptimizeImageUploader.sanitizeMetaJsonHeader(oversizedPriorityField)
            assertNotNull(greedyKept)
            assertTrue(greedyKept!!.length <= OptimizeImageUploader.MAX_META_HEADER_BYTES)
            val parsedGreedy = Json.parseToJsonElement(greedyKept).jsonObject
            assertEquals("woodcut", parsedGreedy["model"]!!.jsonPrimitive.content)
            assertEquals(12, parsedGreedy["ms"]!!.jsonPrimitive.int)
            assertFalse("Oversized label must be skipped cleanly", "label" in parsedGreedy)

            val oversizedNoPriority = buildJsonObject {
                put("noise_blob", "y".repeat(1500))
            }.toString()
            assertNull("Oversized payload without priority keys must be skipped", OptimizeImageUploader.sanitizeMetaJsonHeader(oversizedNoPriority))
            assertNull("Impossible maxLen must return null instead of malformed JSON", OptimizeImageUploader.sanitizeMetaJsonHeader("""{"model":"a"}""", maxLen = 5))

            // 5) 端到端链路：DatasetCaptureStore.captureFrame -> CapturedFrame.meta -> OptimizeImageUploader -> HTTP X-Sample-Meta + 默认 24 帧队列上限
            val tempRoot = createTempDirectory("meta-e2e-store").toFile()
            val tempEphemeral = createTempDirectory("meta-e2e-eph").toFile()
            val server = LoopbackImageServer { _, req ->
                202 to """{"ok":true,"category":"${req.headers["x-sample-category"]}"}"""
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val store = DatasetCaptureStore(
                    rootDir = tempRoot,
                    throttleWindowMs = 0L,
                    encodeFrame = { raw ->
                        EncodedScreenshot(raw.copyOf(), DatasetCaptureStore.CONTENT_TYPE_JPEG, "jpg")
                    },
                    ephemeralDirProvider = { tempEphemeral },
                )
                val frame = store.captureFromBytes(
                    runId = "run-meta-e2e",
                    shot = PetitShot(
                        event = "backpack",
                        stage = "slot_uncertain",
                        tag = "model:backpack_item|reason:hard",
                        meta = buildJsonObject {
                            put("model", "backpack_item")
                            put("ep", "ncnn")
                            put("conf", 0.51)
                            put("label", "向日葵")
                            put("uid", "55667788")
                            put("client_ip", "172.16.0.9")
                        },
                    ),
                    rawBytes = jpegPayload(999),
                    dynamicSecrets = listOf("EndToEndSecret7"),
                )
                assertNotNull(frame)

                val uploader = OptimizeImageUploader(
                    scope = scope,
                    ioDispatcher = Dispatchers.IO,
                    transport = OptimizeImageUploader.defaultHttpTransport(newHttpClient()),
                    anonIdProvider = { fakeAnonId },
                    secretsProvider = { listOf("EndToEndSecret7") },
                    baseUrlOverride = server.baseUrl,
                    minSendIntervalMs = 0L,
                    retryDelayMs = 10L,
                )
                uploader.activate(dualOptInActive(attachScreenshots = true))
                assertTrue(uploader.enqueue(frame!!))
                assertTrue(server.awaitRequests(1))

                val req = server.requests.single()
                assertEquals("backpack", req.headers["x-sample-category"])
                val sentMeta = req.headers["x-sample-meta"]
                assertNotNull("X-Sample-Meta must arrive on server", sentMeta)
                assertTrue(sentMeta!!.all { it in ' '..'~' })
                assertFalse(sentMeta.contains("55667788"))
                assertFalse(sentMeta.contains("172.16.0.9"))
                val decoded = Json.parseToJsonElement(sentMeta).jsonObject
                assertEquals("backpack_item", decoded["model"]!!.jsonPrimitive.content)
                assertEquals("ncnn", decoded["ep"]!!.jsonPrimitive.content)
                assertEquals(0.51, decoded["conf"]!!.jsonPrimitive.double, 1e-6)
                assertEquals("向日葵", decoded["label"]!!.jsonPrimitive.content)

                // 默认 MAX_QUEUE_FRAMES = 24：压入 28 帧保留最新 24 帧
                uploader.deactivateAndClear()
                uploader.activate(dualOptInActive(attachScreenshots = true))
                repeat(28) { idx ->
                    assertTrue(
                        uploader.enqueue(
                            OptimizeImageItem(
                                runId = "run-q24",
                                category = "woodcut",
                                tag = "q$idx",
                                imageBytes = jpegPayload(1200 + idx, size = 512),
                            ),
                            triggerFlush = false,
                        ),
                    )
                }
                assertEquals(24, uploader.pendingCount())
                uploader.deactivateAndClear()
            } finally {
                scope.cancel()
                server.close()
                tempRoot.deleteRecursively()
                tempEphemeral.deleteRecursively()
            }
        }

    @Test
    fun `accepts 13th hud category from PetitShot hud and hud_icon_tiny through optimize-images`() =
        runBlocking {
            assertTrue("hud must be in OptimizeImageUploader.VALID_CATEGORIES", "hud" in OptimizeImageUploader.VALID_CATEGORIES)
            assertEquals(13, OptimizeImageUploader.VALID_CATEGORIES.size)

            val tempRoot = createTempDirectory("opt-hud-e2e").toFile()
            val tempEphemeral = createTempDirectory("opt-hud-ephemeral").toFile()
            val server = LoopbackImageServer { _, req ->
                202 to """{"ok":true,"sample_id":13,"sha256":"hud","duplicate":false,"category":"${req.headers["x-sample-category"]}"}"""
            }
            val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
            try {
                val parsed = com.aliothmoon.maafw.runner.parsePetitShotLine(
                    """@@PETIT:SHOT@@ {"event":"hud_icon_tiny","stage":"hud_cls","tag":"hud_tiny_1","meta":{"model":"hud_icon_tiny","conf":0.61}}""",
                )
                assertNotNull(parsed)
                assertEquals("hud", parsed!!.event)
                assertEquals(com.aliothmoon.maafw.runner.RuntimeShotCategory.HUD, parsed.category)

                val store = DatasetCaptureStore(
                    rootDir = tempRoot,
                    throttleWindowMs = 0L,
                    encodeFrame = { raw ->
                        EncodedScreenshot(raw.copyOf(), DatasetCaptureStore.CONTENT_TYPE_JPEG, "jpg")
                    },
                    ephemeralDirProvider = { tempEphemeral },
                )
                val frame = store.captureFromBytes(
                    runId = "run-hud-1",
                    shot = parsed,
                    rawBytes = jpegPayload(777),
                )
                assertNotNull(frame)
                assertEquals("hud", frame!!.category)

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
                assertTrue(uploader.enqueue(frame))
                assertTrue(server.awaitRequests(1))

                val req = server.requests.single()
                assertEquals("POST", req.method)
                assertEquals("/ingest/v1/optimize-images", req.path)
                assertEquals("hud", req.headers["x-sample-category"])
                assertEquals("true", req.headers["x-uid-masked"])
                assertEquals("hud_cls", req.headers["x-sample-stage"])
                uploader.deactivateAndClear()
            } finally {
                scope.cancel()
                server.close()
                tempRoot.deleteRecursively()
                tempEphemeral.deleteRecursively()
            }
        }
}
