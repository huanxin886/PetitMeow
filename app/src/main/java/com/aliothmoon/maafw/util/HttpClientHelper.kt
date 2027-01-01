package com.aliothmoon.maafw.util

import com.aliothmoon.maafw.MaaDispatchers
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import okhttp3.Call
import okhttp3.Callback
import okhttp3.FormBody
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.MediaType
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.MediaType.Companion.toMediaTypeOrNull
import okhttp3.MultipartBody
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import timber.log.Timber
import java.io.IOException
import kotlin.coroutines.resumeWithException

/**
 * 进程级共享的 HTTP 出口，update 与 notification 共用
 *
 * 返回原始 [Response] 而不是解析结果：各调用方的成功判据不一样（HTTP 码 / 业务 code /
 * 空响应体），这里判不出通用的对错。调用方负责 `use {}` 关闭；读完整 body 走 [readBody]
 */
class HttpClientHelper(
    private val okHttpClient: OkHttpClient
) {
    companion object {
        val JSON_MEDIA_TYPE = "application/json; charset=utf-8".toMediaType()
        const val CONTENT_TYPE = "Content-Type"
    }


    /**
     * 不要在 [headers] 里传 Accept-Encoding：那会关掉 OkHttp 的透明 gzip 与自动解压，
     * 调用方读到的将是压缩字节
     */
    suspend fun get(
        url: String,
        query: Map<String, String?> = emptyMap(),
        headers: Map<String, String> = emptyMap()
    ): Response {
        val request = Request.Builder().apply {
            val requestUrl = url.toHttpUrl().run {
                if (query.isEmpty()) {
                    this
                } else {
                    newBuilder().also { builder ->
                        for (it in query) {
                            builder.addQueryParameter(it.key, it.value)
                        }
                    }.build()

                }
            }
            url(requestUrl)
        }.apply { headers.forEach { (k, v) -> header(k, v) } }
            .get()
            .build()
            .also { Timber.d("GET ${it.url.host}") }
        return okHttpClient.newCall(request).await()
    }

    /**
     * [headers] 里的 Content-Type 会被拿来当请求体的 media type：
     * OkHttp 的 BridgeInterceptor 在请求体 contentType 非空时会无条件覆盖同名请求头，
     * 单纯 header("Content-Type", ...) 会被静默丢掉
     */
    suspend fun post(
        url: String,
        body: String,
        query: Map<String, String?> = emptyMap(),
        headers: Map<String, String> = emptyMap()
    ): Response {
        val contentTypeEntry = headers.entries
            .firstOrNull { it.key.equals(CONTENT_TYPE, ignoreCase = true) }
        val mediaType = contentTypeEntry?.value?.toMediaTypeOrNull()
            ?: JSON_MEDIA_TYPE.also {
                if (contentTypeEntry != null) {
                    Timber.w("unparsable Content-Type, sending as JSON: %s", contentTypeEntry.value)
                }
            }
        val request = Request.Builder().apply {
            val requestUrl = url.toHttpUrl().run {
                if (query.isEmpty()) {
                    this
                } else {
                    newBuilder().also { builder ->
                        for (it in query) {
                            builder.addQueryParameter(it.key, it.value)
                        }
                    }.build()

                }
            }
            url(requestUrl)
        }.apply {
            headers.forEach { (k, v) -> if (k != contentTypeEntry?.key) header(k, v) }
        }
            .post(body.toRequestBody(mediaType)).build()
        return okHttpClient.newCall(request).await()
    }


    suspend fun postForm(
        url: String,
        params: Map<String, String>,
        headers: Map<String, String> = emptyMap()
    ): Response {
        val formBody = FormBody.Builder().apply {
            params.forEach { (k, v) -> add(k, v) }
        }.build()
        val request = Request.Builder()
            .url(url.toHttpUrl())
            .apply { headers.forEach { (k, v) -> header(k, v) } }
            .post(formBody)
            .build()
        return okHttpClient.newCall(request).await()
    }

    suspend fun postBytes(
        url: String,
        bytes: ByteArray,
        mediaType: MediaType,
        headers: Map<String, String> = emptyMap(),
    ): Response {
        val request = Request.Builder()
            .url(url.toHttpUrl())
            .apply {
                headers.forEach { (k, v) ->
                    if (!k.equals(CONTENT_TYPE, ignoreCase = true)) header(k, v)
                }
            }
            .post(bytes.toRequestBody(mediaType))
            .build()
        return okHttpClient.newCall(request).await()
    }

    suspend fun postMultipart(
        url: String,
        body: MultipartBody,
        headers: Map<String, String> = emptyMap(),
    ): Response {
        val request = Request.Builder()
            .url(url.toHttpUrl())
            .apply { headers.forEach { (k, v) -> header(k, v) } }
            .post(body)
            .build()
        return okHttpClient.newCall(request).await()
    }

    private val noRedirectClient: OkHttpClient by lazy {
        // 从共享 okHttpClient 衍生，完整继承系统 HTTP 代理配置；禁止 HTTP/HTTPS 重定向，
        // 保留幂等 GET 对陈旧 keep-alive 连接的底层重试，避免 304/代理空闲回收后误报网络错误
        okHttpClient.newBuilder()
            .followRedirects(false)
            .followSslRedirects(false)
            .build()
    }

    private val noRedirectNoRetryClient: OkHttpClient by lazy {
        // 从共享 okHttpClient 衍生，完整继承系统 HTTP 代理配置，绝不绕过系统代理；默认仅允许公网 + 有界 DNS
        okHttpClient.newBuilder()
            .followRedirects(false)
            .followSslRedirects(false)
            .retryOnConnectionFailure(false)
            .dns(WebhookNetworkGuard.boundedDns(allowLocalNetwork = false))
            .build()
    }

    private val localAllowedNoRedirectNoRetryClient: OkHttpClient by lazy {
        // 内网显式授权专用衍生客户端：保留系统代理，允许回环/私网/ULA/CGNAT，仍硬拒云元数据与链路本地并使用有界 DNS
        okHttpClient.newBuilder()
            .followRedirects(false)
            .followSslRedirects(false)
            .retryOnConnectionFailure(false)
            .dns(WebhookNetworkGuard.boundedDns(allowLocalNetwork = true))
            .build()
    }

    /**
     * 无重定向的幂等 GET 请求：用于在线公告等固定域名公开接口，
     * 防止跨站 3xx 重定向跳转并完整继承系统 HTTP 代理配置。
     */
    suspend fun getNoRedirect(
        url: String,
        query: Map<String, String> = emptyMap(),
        headers: Map<String, String> = emptyMap(),
    ): Response {
        val request = Request.Builder().apply {
            val requestUrl = url.toHttpUrl().run {
                if (query.isEmpty()) {
                    this
                } else {
                    newBuilder().also { builder ->
                        for (it in query) {
                            builder.addQueryParameter(it.key, it.value)
                        }
                    }.build()
                }
            }
            url(requestUrl)
        }.apply { headers.forEach { (k, v) -> header(k, v) } }
            .get()
            .build()
            .also { Timber.d("GET(no-redirect) %s", it.url.host) }
        return noRedirectClient.newCall(request).await()
    }

    /**
     * R1 (#1065) & #1769/#1773: 自动 Webhook 投递专用 POST：禁止 HTTP/HTTPS 重定向与底层重试，
     * 接入公网 SSRF 与有界并发 DNS 校验，完整继承系统 HTTP 代理配置。
     */
    suspend fun postNoRedirectNoRetry(
        url: String,
        body: String,
        query: Map<String, String?> = emptyMap(),
        headers: Map<String, String> = emptyMap(),
    ): Response = postWithClient(noRedirectNoRetryClient, url, body, query, headers)

    /**
     * #1773: 显式授权内网/CGNAT 的 Custom Webhook 投递专用 POST（仍硬拒云元数据与链路本地，禁止重定向与重试，保留系统代理）。
     */
    suspend fun postLocalAllowedNoRedirectNoRetry(
        url: String,
        body: String,
        query: Map<String, String?> = emptyMap(),
        headers: Map<String, String> = emptyMap(),
    ): Response = postWithClient(localAllowedNoRedirectNoRetryClient, url, body, query, headers)

    private suspend fun postWithClient(
        client: OkHttpClient,
        url: String,
        body: String,
        query: Map<String, String?>,
        headers: Map<String, String>,
    ): Response {
        val contentTypeEntry = headers.entries
            .firstOrNull { it.key.equals(CONTENT_TYPE, ignoreCase = true) }
        val mediaType = contentTypeEntry?.value?.toMediaTypeOrNull() ?: JSON_MEDIA_TYPE
        val request = Request.Builder().apply {
            val requestUrl = url.toHttpUrl().run {
                if (query.isEmpty()) {
                    this
                } else {
                    newBuilder().also { builder ->
                        for (it in query) {
                            builder.addQueryParameter(it.key, it.value)
                        }
                    }.build()
                }
            }
            url(requestUrl)
        }.apply {
            headers.forEach { (k, v) -> if (k != contentTypeEntry?.key) header(k, v) }
        }
            .post(body.toRequestBody(mediaType))
            .build()
        return client.newCall(request).await()
    }

    fun rawClient(): OkHttpClient = okHttpClient

}

/**
 * enqueue 只把响应头带回来，body 仍是 socket 读——在主线程直接 `body.string()`
 * 会抛 NetworkOnMainThreadException，读完整 body 一律走这里
 */
suspend fun Response.readBody(): String =
    withContext(MaaDispatchers.IO) { use { it.body.string() } }

/** 响应体超过调用方设定的字节硬上限时抛出，避免恶意或异常大包撑爆进程内存。 */
class ResponseTooLargeException(val maxBytes: Int) :
    IOException("Response body exceeds limit of $maxBytes bytes")

/**
 * 有界流式读取响应体，严格限制在 [MaaDispatchers.IO] 上最多缓冲 `maxBytes` 字节。
 * 使用外层 `use` 包裹 `withContext`，即使协程在切入 IO 调度器前已被取消也会立即关闭底层连接；
 * 若声明长度或实际流式字节数超过 [maxBytes]，立即关闭响应并抛出 [ResponseTooLargeException]。
 */
@Throws(ResponseTooLargeException::class, IOException::class)
suspend fun Response.readBodyCapped(maxBytes: Int): String = use { resp ->
    require(maxBytes > 0) { "maxBytes must be positive" }
    withContext(MaaDispatchers.IO) {
        val body = resp.body
        val limit = maxBytes.toLong()
        val declared = body.contentLength()
        if (declared > limit) {
            throw ResponseTooLargeException(maxBytes)
        }
        val source = body.source()
        val buffer = okio.Buffer()
        var total = 0L
        while (true) {
            val remainingPlusOne = (limit - total + 1L).coerceAtMost(8192L)
            val read = source.read(buffer, remainingPlusOne)
            if (read == -1L) break
            total += read
            if (total > limit) {
                throw ResponseTooLargeException(maxBytes)
            }
        }
        buffer.readString(body.contentType()?.charset(Charsets.UTF_8) ?: Charsets.UTF_8)
    }
}

/**
 * 取消协程时连着取消请求；已经拿到的响应在取消赛跑中要关掉，否则连接漏在池子里
 */
suspend fun Call.await(): Response = suspendCancellableCoroutine { continuation ->
    continuation.invokeOnCancellation { cancel() }
    enqueue(object : Callback {
        override fun onFailure(call: Call, e: IOException) {
            if (continuation.isActive) continuation.resumeWithException(e)
        }

        override fun onResponse(call: Call, response: Response) {
            continuation.resume(response) { _, _, _ -> runCatching { response.close() } }
        }
    })
}
