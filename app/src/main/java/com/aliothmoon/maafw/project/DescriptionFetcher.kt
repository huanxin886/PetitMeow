package com.aliothmoon.maafw.project

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.withContext
import okhttp3.Cache
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import timber.log.Timber
import java.io.File

/** URL 形态 description 的拉取器：OkHttp + ETag 磁盘缓存 */
class DescriptionFetcher private constructor(context: Context) : RemoteTextFetcher {

    private val client = OkHttpClient.Builder()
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
                response.body.string()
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
        (a == 100 && b in 64..127))
}
