package com.aliothmoon.maafw.aggregator

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.text.Normalizer
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import timber.log.Timber

/** 已通过魔数校验的图标二进制缓存条目。 */
data class AggregatorIcon(
    val bytes: ByteArray,
    val mimeType: String,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is AggregatorIcon) return false
        return mimeType == other.mimeType && bytes.contentEquals(other.bytes)
    }

    override fun hashCode(): Int = 31 * bytes.contentHashCode() + mimeType.hashCode()
}

/**
 * 聚合站 BWIKI 图标按需有界并发下载与本地原子磁盘缓存。
 *
 * - 严格按需联网，初始化零网络请求；
 * - 仅允许 `https://patchwiki.biligame.com/images/xbgd/` 与正则白名单相对路径，阻断 SSRF/路径穿越；
 * - 单飞去重 + 有界并发（4 并发）+ 2 MB 体积上限 + PNG/JPEG/WEBP 文件魔数校验；
 * - 通过注入 [AggregatorHttpTransport] 复用项目共享 `HttpClientHelper` 并完整尊重系统 HTTP 代理。
 */
class AggregatorIconCache(
    private val transport: AggregatorHttpTransport,
    private val iconPaths: Map<String, String>,
    private val aliases: Map<String, String> = emptyMap(),
    private val cacheDir: File? = null,
    private val iconOrigin: String = DEFAULT_ICON_ORIGIN,
    private val maxMemoryEntries: Int = DEFAULT_MEMORY_CAPACITY,
) {
    constructor(
        httpClientHelper: HttpClientHelper,
        iconPaths: Map<String, String>,
        aliases: Map<String, String> = emptyMap(),
        cacheDir: File? = null,
    ) : this(
        transport = HttpClientHelperAggregatorTransport(httpClientHelper),
        iconPaths = iconPaths,
        aliases = aliases,
        cacheDir = cacheDir,
    )

    private val lock = Mutex()
    private val downloadSemaphore = Semaphore(MAX_CONCURRENT_DOWNLOADS)
    private val memoryLru = LinkedHashMap<String, AggregatorIcon>(64, 0.75f, true)
    private val inFlight = HashMap<String, CompletableDeferred<AggregatorIcon?>>()

    fun hasIcon(itemName: String): Boolean = resolveRelativePath(itemName) != null

    fun resolveIconUrl(itemName: String): String? {
        val rel = resolveRelativePath(itemName) ?: return null
        val base = if (iconOrigin.endsWith('/')) iconOrigin else "$iconOrigin/"
        return base + rel
    }

    /** 按需获取指定物品图标：内存 LRU -> 本地磁盘缓存 -> 单飞有界并发下载。 */
    suspend fun getIcon(itemName: String): AggregatorIcon? {
        val rel = resolveRelativePath(itemName) ?: return null
        val cacheKey = rel

        val existing = lock.withLock { memoryLru[cacheKey] }
        if (existing != null) return existing

        val (deferred, isLeader) = lock.withLock {
            memoryLru[cacheKey]?.let { return it }
            val current = inFlight[cacheKey]
            if (current != null) {
                current to false
            } else {
                val created = CompletableDeferred<AggregatorIcon?>()
                inFlight[cacheKey] = created
                created to true
            }
        }

        if (!isLeader) {
            return deferred.await()
        }

        return try {
            val loaded = loadFromDiskOrNetwork(rel)
            if (loaded != null) {
                lock.withLock {
                    memoryLru[cacheKey] = loaded
                    while (memoryLru.size > maxMemoryEntries) {
                        val eldest = memoryLru.keys.firstOrNull() ?: break
                        memoryLru.remove(eldest)
                    }
                }
            }
            deferred.complete(loaded)
            loaded
        } catch (ce: CancellationException) {
            deferred.cancel(ce)
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "AggregatorIconCache: failed to load icon")
            deferred.complete(null)
            null
        } finally {
            lock.withLock {
                if (inFlight[cacheKey] === deferred) {
                    inFlight.remove(cacheKey)
                }
            }
        }
    }

    private suspend fun loadFromDiskOrNetwork(relativePath: String): AggregatorIcon? {
        val localFile = diskFileFor(relativePath)
        if (localFile != null) {
            val fromDisk = withContext(MaaDispatchers.IO) {
                readValidDiskIcon(localFile)
            }
            if (fromDisk != null) return fromDisk
        }

        return downloadSemaphore.withPermit {
            val base = if (iconOrigin.endsWith('/')) iconOrigin else "$iconOrigin/"
            val response = transport.execute(
                AggregatorHttpRequest(
                    method = "GET",
                    url = base + relativePath,
                    maxBytes = MAX_ICON_BYTES,
                ),
            )
            if (response.statusCode !in 200..299) return@withPermit null
            val bytes = response.bodyBytes
            if (bytes.isEmpty() || bytes.size > MAX_ICON_BYTES) return@withPermit null
            val mime = detectIconMime(bytes) ?: return@withPermit null
            if (localFile != null) {
                withContext(MaaDispatchers.IO) {
                    val res = AtomicFileStore.writeBytesAtomic(localFile, bytes, maintainBackup = false)
                    if (!res.ok) {
                        Timber.w("AggregatorIconCache: disk write unavailable (%s), serving from memory", res.errorCode)
                    }
                }
            }
            AggregatorIcon(bytes = bytes, mimeType = mime)
        }
    }

    private fun readValidDiskIcon(file: File): AggregatorIcon? {
        if (!file.isFile) return null
        val size = file.length()
        if (size <= 0L || size > MAX_ICON_BYTES.toLong()) return null
        val bytes = try {
            file.readBytes()
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            return null
        }
        val mime = detectIconMime(bytes) ?: return null
        return AggregatorIcon(bytes = bytes, mimeType = mime)
    }

    private fun diskFileFor(relativePath: String): File? {
        val root = cacheDir ?: return null
        val safeName = relativePath.replace('/', '_')
        if (!SAFE_FILENAME_REGEX.matches(safeName)) return null
        return File(File(root, "icons"), safeName)
    }

    private fun resolveRelativePath(rawName: String): String? {
        val normalized = Normalizer.normalize(rawName, Normalizer.Form.NFKC).trim()
        if (normalized.isEmpty() || normalized.length > 128) return null
        val direct = iconPaths[normalized]
        if (direct != null && isValidRelativePath(direct)) return direct
        val aliased = aliases[normalized]
        if (aliased != null) {
            val aliasedPath = iconPaths[aliased]
            if (aliasedPath != null && isValidRelativePath(aliasedPath)) return aliasedPath
        }
        return null
    }

    companion object {
        const val DEFAULT_ICON_ORIGIN: String = "https://patchwiki.biligame.com/images/xbgd/"
        const val WIKI_ICONS_ASSET_PATH: String = "data/wiki_icons.json"
        const val MAX_ICON_BYTES: Int = 2 * 1024 * 1024
        const val MAX_CONCURRENT_DOWNLOADS: Int = 4
        const val DEFAULT_MEMORY_CAPACITY: Int = 96

        private val VALID_REL_PATH_REGEX: Regex =
            Regex("^[0-9a-f]/[0-9a-f]{2}/[A-Za-z0-9_-]+\\.(?:png|webp|jpe?g)$")
        private val SAFE_FILENAME_REGEX: Regex =
            Regex("^[A-Za-z0-9_.-]{1,128}$")

        fun isValidRelativePath(path: String): Boolean =
            path.length <= 128 &&
                !path.contains("..") &&
                !path.contains("://") &&
                VALID_REL_PATH_REGEX.matches(path)

        /** 校验图片二进制魔数，拒绝 HTML 错误页或 SVG 脚本载荷。 */
        fun detectIconMime(bytes: ByteArray): String? {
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
                return "image/png"
            }
            if (bytes.size >= 3 &&
                bytes[0] == 0xFF.toByte() &&
                bytes[1] == 0xD8.toByte() &&
                bytes[2] == 0xFF.toByte()
            ) {
                return "image/jpeg"
            }
            if (bytes.size >= 12 &&
                bytes[0] == 'R'.code.toByte() &&
                bytes[1] == 'I'.code.toByte() &&
                bytes[2] == 'F'.code.toByte() &&
                bytes[3] == 'F'.code.toByte() &&
                bytes[8] == 'W'.code.toByte() &&
                bytes[9] == 'E'.code.toByte() &&
                bytes[10] == 'B'.code.toByte() &&
                bytes[11] == 'P'.code.toByte()
            ) {
                return "image/webp"
            }
            return null
        }

        fun parseWikiIconsJson(rawJson: String): Pair<Map<String, String>, Map<String, String>> {
            if (rawJson.isBlank()) return emptyMap<String, String>() to emptyMap()
            val root = runCatching { AppJson.Lenient.parseToJsonElement(rawJson).jsonObject }.getOrNull()
                ?: return emptyMap<String, String>() to emptyMap()
            val pathsObj = (root["paths"] as? JsonObject) ?: root
            val validPaths = LinkedHashMap<String, String>(pathsObj.size)
            for ((k, v) in pathsObj) {
                val normKey = Normalizer.normalize(k, Normalizer.Form.NFKC).trim()
                val rel = (v as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
                if (normKey.isNotEmpty() && isValidRelativePath(rel)) {
                    validPaths[normKey] = rel
                }
            }
            val aliasesMap = LinkedHashMap<String, String>()
            val aliasesObj = root["aliases"] as? JsonObject
            if (aliasesObj != null) {
                for ((k, v) in aliasesObj) {
                    val normKey = Normalizer.normalize(k, Normalizer.Form.NFKC).trim()
                    val target = Normalizer.normalize(
                        (v as? JsonPrimitive)?.contentOrNull.orEmpty(),
                        Normalizer.Form.NFKC,
                    ).trim()
                    if (normKey.isNotEmpty() && target.isNotEmpty()) {
                        aliasesMap[normKey] = target
                    }
                }
            }
            return validPaths to aliasesMap
        }

        fun fromAssets(
            context: Context,
            httpClientHelper: HttpClientHelper,
            cacheDir: File? = null,
        ): AggregatorIconCache {
            val appContext = context.applicationContext ?: context
            val raw = runCatching {
                appContext.assets.open(WIKI_ICONS_ASSET_PATH).bufferedReader(Charsets.UTF_8).use { it.readText() }
            }.getOrDefault("")
            val (paths, aliases) = parseWikiIconsJson(raw)
            return AggregatorIconCache(
                httpClientHelper = httpClientHelper,
                iconPaths = paths,
                aliases = aliases,
                cacheDir = cacheDir ?: File(appContext.cacheDir, "aggregator_cache"),
            )
        }
    }
}
