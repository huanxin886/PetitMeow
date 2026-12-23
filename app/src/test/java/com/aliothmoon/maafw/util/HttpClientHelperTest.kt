package com.aliothmoon.maafw.util

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import okhttp3.Interceptor
import okhttp3.MediaType
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody
import okio.Buffer
import okio.ForwardingSource
import okio.buffer
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.Executors

class HttpClientHelperTest {

    // 冻结 readBody 的存在理由：body 是 socket 读，主线程会抛 NetworkOnMainThreadException
    @Test
    fun `readBody reads the body off the caller thread`() {
        val callerThread = Thread.currentThread()
        var readThread: Thread? = null
        val helper = helper(body = "ok".repeat(1024), onRead = { readThread = Thread.currentThread() })

        val dispatcher = Executors.newSingleThreadExecutor().asCoroutineDispatcher()
        try {
            val body = runBlocking(dispatcher) {
                helper.get("https://example.com/api").readBody()
            }

            assertEquals("ok".repeat(1024), body)
            assertTrue(readThread !== callerThread)
            assertTrue(readThread!!.name.startsWith("DefaultDispatcher-worker-"))
        } finally {
            dispatcher.close()
        }
    }

    @Test
    fun `get appends query parameters`() {
        var requestUrl: okhttp3.HttpUrl? = null
        val helper = helper(body = "{}", onRequest = { requestUrl = it.url })

        runBlocking {
            helper.get("https://example.com/api", query = mapOf("channel" to "stable")).close()
        }

        assertEquals("stable", requestUrl!!.queryParameter("channel"))
    }

    @Test
    fun `readBodyCapped allows payloads up to exact limit and rejects oversize streaming bodies`() {
        val exactHelper = helper(body = "a".repeat(64), declareContentLength = false)
        val exact = runBlocking {
            exactHelper.getNoRedirect("https://example.com/exact").readBodyCapped(64)
        }
        assertEquals("a".repeat(64), exact)

        val tooBigStreamHelper = helper(body = "a".repeat(65), declareContentLength = false)
        var thrownStream = false
        runBlocking {
            try {
                tooBigStreamHelper.getNoRedirect("https://example.com/big").readBodyCapped(64)
            } catch (e: ResponseTooLargeException) {
                thrownStream = e.maxBytes == 64
            }
        }
        assertTrue("Expected ResponseTooLargeException for chunked body > cap", thrownStream)

        val tooBigDeclaredHelper = helper(body = "a".repeat(65), declareContentLength = true)
        var thrownDeclared = false
        runBlocking {
            try {
                tooBigDeclaredHelper.getNoRedirect("https://example.com/big-cl").readBodyCapped(64)
            } catch (e: ResponseTooLargeException) {
                thrownDeclared = e.maxBytes == 64
            }
        }
        assertTrue("Expected ResponseTooLargeException for Content-Length > cap", thrownDeclared)
    }

    @Test
    fun `getNoRedirect does not follow 3xx responses`() {
        val client = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_1_1)
                        .code(302)
                        .message("Found")
                        .header("Location", "https://evil.example/redirect")
                        .body(recordingBody("", declareContentLength = true) {})
                        .build()
                },
            )
            .build()
        val helper = HttpClientHelper(client)
        val code = runBlocking {
            helper.getNoRedirect("https://telemetry.petitmeow.cn/api/v1/public/announcements/index").use { it.code }
        }
        assertEquals(302, code)
    }

    @Test
    fun `readBodyCapped closes underlying response even when coroutine is already cancelled`() {
        var closed = false
        val rawBody = object : ResponseBody() {
            private val buffer = Buffer().writeUtf8("payload")
            override fun contentType(): MediaType = "application/json; charset=utf-8".toMediaType()
            override fun contentLength(): Long = buffer.size
            override fun source() = buffer
            override fun close() {
                closed = true
                super.close()
            }
        }
        val response = Response.Builder()
            .request(okhttp3.Request.Builder().url("https://telemetry.petitmeow.cn/test").build())
            .protocol(Protocol.HTTP_1_1)
            .code(200)
            .message("OK")
            .body(rawBody)
            .build()

        var cancelled = false
        runBlocking {
            val child = launch {
                coroutineContext.cancel()
                response.readBodyCapped(1024)
            }
            child.invokeOnCompletion { cause ->
                if (cause is CancellationException) cancelled = true
            }
            child.join()
        }
        assertTrue("Expected CancellationException", cancelled)
        assertTrue("Response body MUST be closed on pre-dispatch cancellation", closed)
    }

    private fun helper(
        body: String,
        declareContentLength: Boolean = true,
        onRead: () -> Unit = {},
        onRequest: (okhttp3.Request) -> Unit = {},
    ): HttpClientHelper {
        val client = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    onRequest(chain.request())
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("ok")
                        .body(recordingBody(body, declareContentLength, onRead))
                        .build()
                },
            )
            .build()
        return HttpClientHelper(client)
    }

    private fun recordingBody(
        value: String,
        declareContentLength: Boolean = true,
        onRead: () -> Unit,
    ): ResponseBody =
        object : ResponseBody() {
            private val buffer = Buffer().writeUtf8(value)

            override fun contentType(): MediaType = "application/json; charset=utf-8".toMediaType()

            override fun contentLength(): Long = if (declareContentLength) buffer.size else -1L

            override fun source() = object : ForwardingSource(buffer) {
                override fun read(sink: Buffer, byteCount: Long): Long {
                    onRead()
                    return super.read(sink, byteCount)
                }
            }.buffer()
        }
}
