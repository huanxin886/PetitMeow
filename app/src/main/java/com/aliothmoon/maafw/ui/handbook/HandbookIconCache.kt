package com.aliothmoon.maafw.ui.handbook

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.util.await
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.InputStream
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import kotlin.math.max
import kotlin.math.roundToInt
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Deferred
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import timber.log.Timber

/**
 * 线程安全的定长内存 LRU 缓存。
 *
 * 使用 `LinkedHashMap`（accessOrder=true）而非 `android.util.LruCache`，
 * 确保在真机与启用 `isReturnDefaultValues=true` 的 JVM 单测下行为一致。
 */
internal class HandbookIconMemoryCache(
    private val maxEntries: Int = MAX_MEMORY_ENTRIES,
) {
    private val map = object : LinkedHashMap<String, ImageBitmap>(maxEntries + 1, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, ImageBitmap>?): Boolean =
            size > maxEntries
    }

    @Synchronized
    fun get(key: String): ImageBitmap? = map[key]

    @Synchronized
    fun put(key: String, bitmap: ImageBitmap) {
        map[key] = bitmap
    }

    @Synchronized
    fun clear() {
        map.clear()
    }

    @Synchronized
    fun size(): Int = map.size

    companion object {
        const val MAX_MEMORY_ENTRIES: Int = 240
    }
}

/**
 * 图鉴图标按需二级缓存器（L1 内存 LRU + L2 磁盘缓存）。
 *
 * 设计红线：
 * - 零启动期静默联网：仅在界面实际渲染某个 [HandbookIconSpec] 时按需发起请求；
 * - 完整遵循系统 HTTP 代理：通过默认 `OkHttpClient.Builder()` 构造客户端，不覆盖代理配置；
 * - 显式移除 `Referer` 请求头，超时 10 秒，响应体严格上限 `<= 2 MiB`，魔数仅放行 PNG/JPEG/WEBP；
 * - 解码缩放最大边长 `<= 256px` 防 OOM；磁盘上限 40 MiB 自动按 mtime 清理旧文件；
 * - 同 key 并发请求去重，失败写入 60 秒短暂负缓存避免离线滚动高频重试。
 */
class HandbookIconCache internal constructor(
    private val cacheDir: File,
    private val httpClientProvider: () -> OkHttpClient,
    private val imageDecoder: (ByteArray) -> ImageBitmap? = { bytes -> decodeScaledImageBitmap(bytes, MAX_DECODED_EDGE_PX) },
    private val clockMillis: () -> Long = System::currentTimeMillis,
    private val allowedHosts: Set<String> = setOf(ALLOWED_WIKI_ICON_HOST),
    private val requireHttps: Boolean = true,
    private val maxDiskBytes: Long = MAX_DISK_CACHE_BYTES,
    private val diskTrimTargetBytes: Long = DISK_CACHE_TRIM_TARGET_BYTES,
    private val negativeCacheTtlMillis: Long = NEGATIVE_CACHE_TTL_MILLIS,
    maxMemoryEntries: Int = HandbookIconMemoryCache.MAX_MEMORY_ENTRIES,
) {
    private val memoryCache = HandbookIconMemoryCache(maxMemoryEntries)
    private val inFlight = ConcurrentHashMap<String, Deferred<ImageBitmap?>>()
    private val negativeCache = ConcurrentHashMap<String, Long>()
    private val diskMutex = Mutex()
    private val loadScope = CoroutineScope(SupervisorJob() + MaaDispatchers.IO)

    /** 仅在首次真正触发远端图标拉取时才惰性构造标准 OkHttpClient（遵循系统 HTTP 代理）。 */
    private val httpClient: OkHttpClient by lazy { httpClientProvider() }

    /** 同步读取内存缓存，供 Compose 首帧无闪烁直接渲染。 */
    fun getFromMemory(spec: HandbookIconSpec): ImageBitmap? = memoryCache.get(spec.cacheKey)

    /** 清空内存缓存（保留磁盘缓存，供内存紧张回调使用）。 */
    fun clearMemoryCache() {
        memoryCache.clear()
    }

    /**
     * 按需加载单个图鉴图标：L1 内存 -> L2 磁盘 -> 负缓存短路 -> 同 key 去重远端拉取。
     * 任意非取消失败均安全返回 `null`，由调用方平滑展示占位图标。
     */
    suspend fun load(spec: HandbookIconSpec): ImageBitmap? {
        if (!HandbookIconCatalog.isValidRelativePath(spec.relativePath)) return null
        val key = spec.cacheKey
        memoryCache.get(key)?.let { return it }

        inFlight[key]?.let { existing ->
            return existing.await()
        }

        val created = loadScope.async(start = CoroutineStart.LAZY) {
            try {
                loadInternal(spec)
            } finally {
                inFlight.remove(key)
            }
        }
        val winner = inFlight.putIfAbsent(key, created)
        if (winner != null) {
            created.cancel()
            return winner.await()
        }
        created.start()
        return created.await()
    }

    private suspend fun loadInternal(spec: HandbookIconSpec): ImageBitmap? {
        val key = spec.cacheKey
        memoryCache.get(key)?.let { return it }

        val diskHit = withContext(MaaDispatchers.IO) { readFromDisk(key) }
        if (diskHit != null) {
            negativeCache.remove(key)
            memoryCache.put(key, diskHit)
            return diskHit
        }

        val now = clockMillis()
        val blockedUntil = negativeCache[key]
        if (blockedUntil != null && now < blockedUntil) {
            return null
        }

        val remote = fetchFromRemote(spec)
        if (remote != null) {
            negativeCache.remove(key)
            memoryCache.put(key, remote)
            return remote
        }

        recordNegativeFailure(key, now)
        return null
    }

    private fun isAllowedUrl(url: HttpUrl): Boolean {
        if (requireHttps && !url.isHttps) return false
        return url.host.lowercase(Locale.ROOT) in allowedHosts
    }

    private fun buildIconRequest(url: HttpUrl): Request =
        Request.Builder()
            .url(url)
            .removeHeader("Referer")
            .header("Accept", "image/webp,image/png,image/jpeg,*/*;q=0.5")
            .get()
            .build()

    private sealed interface RedirectOutcome {
        data class Follow(val url: HttpUrl) : RedirectOutcome
        data class Payload(val bytes: ByteArray) : RedirectOutcome
        data object Abort : RedirectOutcome
    }

    private suspend fun fetchFromRemote(spec: HandbookIconSpec): ImageBitmap? {
        val parsedUrl = spec.url.toHttpUrlOrNull() ?: return null
        if (!isAllowedUrl(parsedUrl)) return null

        return try {
            var currentUrl = parsedUrl
            var bytes: ByteArray? = null
            for (hop in 0..MAX_SAFE_REDIRECTS) {
                val request = buildIconRequest(currentUrl)
                val response = httpClient.newCall(request).await()
                val outcome = withContext(MaaDispatchers.IO) {
                    response.use { resp ->
                        if (isSafeRedirectCode(resp.code)) {
                            if (hop >= MAX_SAFE_REDIRECTS) return@use RedirectOutcome.Abort
                            val location = resp.header("Location")?.trim()
                            val resolved = if (!location.isNullOrEmpty()) currentUrl.resolve(location) else null
                            if (resolved == null || !isAllowedUrl(resolved)) {
                                return@use RedirectOutcome.Abort
                            }
                            return@use RedirectOutcome.Follow(resolved)
                        }
                        if (!resp.isSuccessful) return@use RedirectOutcome.Abort
                        val body = resp.body
                        val contentLength = body.contentLength()
                        if (contentLength > MAX_ICON_BYTES) return@use RedirectOutcome.Abort
                        val payload = body.byteStream().use { stream -> readBoundedBytes(stream, MAX_ICON_BYTES) }
                            ?: return@use RedirectOutcome.Abort
                        RedirectOutcome.Payload(payload)
                    }
                }
                when (outcome) {
                    is RedirectOutcome.Follow -> currentUrl = outcome.url
                    is RedirectOutcome.Payload -> {
                        bytes = outcome.bytes
                        break
                    }
                    RedirectOutcome.Abort -> return null
                }
            }
            val payload = bytes ?: return null
            if (!isSupportedImageMagic(payload)) return null
            val decoded = withContext(MaaDispatchers.IO) {
                runCatching { imageDecoder(payload) }.getOrNull()
            } ?: return null

            writeToDiskAndTrim(spec.cacheKey, payload)
            decoded
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.d(e, "Failed to fetch handbook icon %s", spec.relativePath)
            null
        }
    }

    private fun readFromDisk(cacheKey: String): ImageBitmap? {
        val file = diskFileForKey(cacheKey)
        if (!file.isFile) return null
        val length = file.length()
        if (length <= 0L || length > MAX_ICON_BYTES) {
            runCatching { file.delete() }
            return null
        }
        val bytes = runCatching { file.readBytes() }.getOrNull() ?: return null
        if (!isSupportedImageMagic(bytes)) {
            runCatching { file.delete() }
            return null
        }
        val decoded = runCatching { imageDecoder(bytes) }.getOrNull()
        if (decoded == null) {
            runCatching { file.delete() }
            return null
        }
        runCatching { file.setLastModified(clockMillis()) }
        return decoded
    }

    private suspend fun writeToDiskAndTrim(cacheKey: String, bytes: ByteArray) {
        withContext(MaaDispatchers.IO) {
            diskMutex.withLock {
                val target = diskFileForKey(cacheKey)
                runCatching {
                    AtomicFileStore.writeBytesAtomicOrThrow(
                        target = target,
                        bytes = bytes,
                        maintainBackup = false,
                    )
                    target.setLastModified(clockMillis())
                    trimDiskCacheIfNeeded()
                }.onFailure { err ->
                    Timber.d(err, "Failed to persist handbook icon cache %s", target.name)
                }
            }
        }
    }

    private fun trimDiskCacheIfNeeded() {
        val files = cacheDir.listFiles { file -> file.isFile && file.name.endsWith(DISK_FILE_EXT) }
            ?: return
        var totalBytes = 0L
        for (file in files) {
            totalBytes += file.length()
        }
        if (totalBytes <= maxDiskBytes) return

        val targetLimit = diskTrimTargetBytes.coerceAtMost(maxDiskBytes)
        val sortedByOldest = files.sortedBy { it.lastModified() }
        for (file in sortedByOldest) {
            if (totalBytes <= targetLimit) break
            val size = file.length()
            if (file.delete()) {
                totalBytes -= size
            }
        }
    }

    private fun diskFileForKey(cacheKey: String): File =
        File(cacheDir, "${sha256Hex(cacheKey)}$DISK_FILE_EXT")

    private fun recordNegativeFailure(key: String, now: Long) {
        if (negativeCache.size >= MAX_NEGATIVE_CACHE_ENTRIES) {
            val iterator = negativeCache.entries.iterator()
            while (iterator.hasNext()) {
                val entry = iterator.next()
                if (entry.value <= now) iterator.remove()
            }
        }
        negativeCache[key] = now + negativeCacheTtlMillis
    }

    companion object {
        const val CACHE_SUBDIR: String = "wiki_icons"
        const val MAX_ICON_BYTES: Int = 2 * 1024 * 1024
        const val MAX_DISK_CACHE_BYTES: Long = 40L * 1024L * 1024L
        const val DISK_CACHE_TRIM_TARGET_BYTES: Long = 32L * 1024L * 1024L
        const val MAX_DECODED_EDGE_PX: Int = 256
        const val NEGATIVE_CACHE_TTL_MILLIS: Long = 60_000L

        private const val DISK_FILE_EXT = ".img"
        private const val HTTP_TIMEOUT_SECONDS = 10L
        private const val MAX_SAFE_REDIRECTS = 1
        private const val MAX_DECODE_DIMENSION = 8192
        private const val MAX_NEGATIVE_CACHE_ENTRIES = 512

        private fun isSafeRedirectCode(code: Int): Boolean =
            code == 301 || code == 302 || code == 307 || code == 308

        @Volatile
        private var instance: HandbookIconCache? = null

        fun getInstance(context: Context): HandbookIconCache {
            instance?.let { return it }
            return synchronized(this) {
                instance ?: HandbookIconCache(
                    cacheDir = File((context.applicationContext ?: context).cacheDir, CACHE_SUBDIR),
                    httpClientProvider = ::createDefaultHttpClient,
                ).also { instance = it }
            }
        }

        internal fun createDefaultHttpClient(): OkHttpClient =
            OkHttpClient.Builder()
                .connectTimeout(HTTP_TIMEOUT_SECONDS, TimeUnit.SECONDS)
                .readTimeout(HTTP_TIMEOUT_SECONDS, TimeUnit.SECONDS)
                .writeTimeout(HTTP_TIMEOUT_SECONDS, TimeUnit.SECONDS)
                .callTimeout(HTTP_TIMEOUT_SECONDS, TimeUnit.SECONDS)
                .followRedirects(false)
                .followSslRedirects(false)
                .build()

        /** 魔数校验：仅放行 PNG、JPEG 与 RIFF/WEBP，拒绝 HTML/SVG/文本等异常响应。 */
        fun isSupportedImageMagic(bytes: ByteArray): Boolean {
            if (bytes.size >= 8 &&
                bytes[0] == 0x89.toByte() &&
                bytes[1] == 0x50.toByte() &&
                bytes[2] == 0x4E.toByte() &&
                bytes[3] == 0x47.toByte() &&
                bytes[4] == 0x0D.toByte() &&
                bytes[5] == 0x0A.toByte() &&
                bytes[6] == 0x1A.toByte() &&
                bytes[7] == 0x0A.toByte()
            ) {
                return true
            }
            if (bytes.size >= 3 &&
                bytes[0] == 0xFF.toByte() &&
                bytes[1] == 0xD8.toByte() &&
                bytes[2] == 0xFF.toByte()
            ) {
                return true
            }
            if (bytes.size >= 12 &&
                bytes[0] == 0x52.toByte() && // R
                bytes[1] == 0x49.toByte() && // I
                bytes[2] == 0x46.toByte() && // F
                bytes[3] == 0x46.toByte() && // F
                bytes[8] == 0x57.toByte() && // W
                bytes[9] == 0x45.toByte() && // E
                bytes[10] == 0x42.toByte() && // B
                bytes[11] == 0x50.toByte() // P
            ) {
                return true
            }
            return false
        }

        internal fun readBoundedBytes(stream: InputStream, maxBytes: Int): ByteArray? {
            val out = ByteArrayOutputStream(minOf(maxBytes, 16 * 1024))
            val buffer = ByteArray(8 * 1024)
            var total = 0
            while (true) {
                val read = stream.read(buffer)
                if (read < 0) break
                total += read
                if (total > maxBytes) return null
                out.write(buffer, 0, read)
            }
            return if (total > 0) out.toByteArray() else null
        }

        internal fun decodeScaledImageBitmap(bytes: ByteArray, maxEdgePx: Int): ImageBitmap? {
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeByteArray(bytes, 0, bytes.size, bounds)
            val rawW = bounds.outWidth
            val rawH = bounds.outHeight
            if (rawW <= 0 || rawH <= 0 || rawW > MAX_DECODE_DIMENSION || rawH > MAX_DECODE_DIMENSION) {
                return null
            }

            var sampleSize = 1
            while ((rawW / (sampleSize * 2)) >= maxEdgePx || (rawH / (sampleSize * 2)) >= maxEdgePx) {
                sampleSize *= 2
            }

            val decodeOpts = BitmapFactory.Options().apply {
                inSampleSize = sampleSize
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
            val decoded = BitmapFactory.decodeByteArray(bytes, 0, bytes.size, decodeOpts) ?: return null
            val maxDim = max(decoded.width, decoded.height)
            if (maxDim <= maxEdgePx) {
                return decoded.asImageBitmap()
            }

            val scale = maxEdgePx.toFloat() / maxDim.toFloat()
            val targetW = (decoded.width * scale).roundToInt().coerceAtLeast(1)
            val targetH = (decoded.height * scale).roundToInt().coerceAtLeast(1)
            val scaled = Bitmap.createScaledBitmap(decoded, targetW, targetH, true)
            if (scaled !== decoded) {
                decoded.recycle()
            }
            return scaled.asImageBitmap()
        }
    }
}
