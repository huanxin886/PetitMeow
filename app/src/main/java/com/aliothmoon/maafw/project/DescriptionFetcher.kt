package com.aliothmoon.maafw.project

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.util.WebhookNetworkGuard
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.withContext
import okhttp3.Cache
import okhttp3.Dns
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.ResponseBody
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.InetAddress
import java.nio.charset.StandardCharsets
import java.util.concurrent.TimeUnit

/** URL 形态 description 的拉取器：OkHttp + ETag 磁盘缓存 */
class DescriptionFetcher private constructor(context: Context) : RemoteTextFetcher {

    private val client = OkHttpClient.Builder()
        // 重定向必须自己管：OkHttp 默认跟随 302，而重定向后的 URL 不会再过 isPublicHttps
        // （恶意 PI 可以首跳给公网 https，302 再跳到 http://192.168.1.1/admin）
        .followRedirects(false)
        .followSslRedirects(false)
        .connectTimeout(CONNECT_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .readTimeout(READ_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .callTimeout(CALL_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .dns(PUBLIC_ONLY_DNS)
        .cache(Cache(File(context.cacheDir, "pi_description_http"), CACHE_SIZE_BYTES))
        .build()

    /** 失败时回落返回原始 URL 文本 */
    suspend fun fetch(url: String): String = fetchOrNull(url) ?: url

    override suspend fun fetchOrNull(url: String): String? = withContext(MaaDispatchers.IO) {
        // 只允许公网 HTTPS：PI 正文的 URL 来自第三方资源包，不能当 SSRF 跳板去打内网/本机
        val parsed = url.toHttpUrlOrNull()
        if (parsed == null || !parsed.isPublicHttps()) {
            Timber.w("Refused non-public description URL: %s", url)
            return@withContext null
        }
        try {
            client.newCall(Request.Builder().url(parsed).build()).execute().use { response ->
                if (!response.isSuccessful) {
                    Timber.w("Failed to fetch description: HTTP %d for %s", response.code, url)
                    return@withContext null
                }
                val text = readBoundedUtf8Body(response.body, MAX_BODY_BYTES)
                if (text == null) {
                    Timber.w("Refused oversized description body (>%d bytes) for %s", MAX_BODY_BYTES, url)
                }
                text
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "Failed to fetch description: %s", url)
            null
        }
    }

    companion object {
        private const val CACHE_SIZE_BYTES = 5L * 1024 * 1024
        internal const val MAX_BODY_BYTES = 256 * 1024
        private const val CONNECT_TIMEOUT_SECONDS = 10L
        private const val READ_TIMEOUT_SECONDS = 10L
        private const val CALL_TIMEOUT_SECONDS = 15L

        /**
         * 有界读取响应正文：严禁对不受信任的第三方 PI URL 调无界 `response.body.string()` 导致 OOM；
         * 无论是否带 `Content-Length`（含 chunked 流式响应），一旦累计超过 [maxBytes] 立即中止并返回 null。
         */
        internal fun readBoundedUtf8Body(body: ResponseBody, maxBytes: Int = MAX_BODY_BYTES): String? {
            val declaredLength = body.contentLength()
            if (declaredLength > maxBytes.toLong()) return null
            val charset = body.contentType()?.charset(StandardCharsets.UTF_8) ?: StandardCharsets.UTF_8
            val initialCapacity = if (declaredLength in 1L..maxBytes.toLong()) declaredLength.toInt() else 4096
            val out = ByteArrayOutputStream(initialCapacity)
            val chunk = ByteArray(8 * 1024)
            var total = 0
            body.byteStream().use { input ->
                while (true) {
                    val read = input.read(chunk)
                    if (read < 0) break
                    total += read
                    if (total > maxBytes) return null
                    out.write(chunk, 0, read)
                }
            }
            return String(out.toByteArray(), charset)
        }

        /**
         * 只接受公网解析结果（复用 [WebhookNetworkGuard] 的有界并发 DNS 与全量 CIDR 守卫）。
         */
        private val PUBLIC_ONLY_DNS: Dns = WebhookNetworkGuard.boundedDns(allowLocalNetwork = false)

        internal fun InetAddress.isNonPublicAddress(): Boolean =
            WebhookNetworkGuard.isNonPublicAddress(this)

        @Volatile
        private var instance: DescriptionFetcher? = null

        fun get(context: Context): DescriptionFetcher =
            instance ?: synchronized(this) {
                instance ?: DescriptionFetcher(context.applicationContext).also { instance = it }
            }
    }
}

/**
 * 公网 HTTPS 判定
 *
 * 拦截：非 https、localhost / .local / .internal、IPv6 字面量、私有与保留 IPv4 段。
 * 域名解析后的实际地址不在这里管（那需要拨号前解析 IP）；这一层只挡住最容易被
 * 写成字面量的部分。
 */
internal fun HttpUrl.isPublicHttps(): Boolean {
    if (!isHttps) return false
    val h = host.lowercase()
    if (h == "localhost" || h.endsWith(".local") || h.endsWith(".internal")) return false
    if (h.contains(':')) return false
    val parts = h.split('.')
    if (parts.size != 4) return true
    val octets = parts.map { it.toIntOrNull() ?: return true }
    if (octets.any { it !in 0..255 }) return true
    val a = octets[0]
    val b = octets[1]
    return !(a == 0 || a == 10 || a == 127 ||
        (a == 172 && b in 16..31) ||
        (a == 192 && b == 168) ||
        (a == 169 && b == 254) ||
        (a == 100 && b in 64..127) ||
        (a == 198 && b in 18..19) ||
        a >= 224)
}
