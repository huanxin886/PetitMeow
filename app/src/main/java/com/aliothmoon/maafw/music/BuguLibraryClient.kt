package com.aliothmoon.maafw.music

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.ResponseTooLargeException
import com.aliothmoon.maafw.util.readBodyCapped
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import java.io.File
import java.io.IOException
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import timber.log.Timber

/** 布谷小调公开曲库请求与解析错误码。 */
enum class BuguLibraryErrorCode {
    REQUEST_FAILED,
    HTTP_ERROR,
    RESPONSE_TOO_LARGE,
    INVALID_CATALOG,
    EMPTY_CATALOG,
    UNTRUSTED_REDIRECT,
}

/** 曲库加载来源，便于 UI 区分实时数据、本地新鲜缓存与断网过期兜底。 */
enum class BuguCatalogSource {
    CACHE_FRESH,
    NETWORK,
    CACHE_STALE_FALLBACK,
    BUILT_IN_OFFLINE,
}

/** 曲库加载成功载荷。 */
data class BuguCatalogLoadResult(
    val catalog: BuguCatalog,
    val source: BuguCatalogSource,
    val cachedAtEpochMs: Long? = null,
    val fallbackError: BuguLibraryErrorCode? = null,
)

/** 曲库加载统一结果。 */
sealed interface BuguCatalogFetchOutcome {
    data class Success(val result: BuguCatalogLoadResult) : BuguCatalogFetchOutcome
    data class Failure(
        val code: BuguLibraryErrorCode,
        val detail: String,
    ) : BuguCatalogFetchOutcome
}

/** 曲库解析/网络受控异常。 */
class BuguLibraryException(
    val code: BuguLibraryErrorCode,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

@Serializable
data class BuguCatalogCacheEntry(
    val fetchedAtEpochMs: Long,
    val generatedAt: String? = null,
    val songs: List<BuguSong> = emptyList(),
)

/**
 * 布谷小调公开曲库客户端（`https://bugu-tunes.yixiaojiu.top/`）。
 *
 * 隐私与网络红线：
 * 1. **零冷启联网**：构造与 [loadCachedOnly] 绝不触发网络请求，仅在用户主动调用 [fetchCatalog] 时按需拉取；
 * 2. **完整继承系统代理**：全部请求走进程共享 [HttpClientHelper]，绝不绕过或覆写系统 HTTP 代理；
 * 3. **有界安全读取**：单次响应硬上限 4 MiB，禁止跨站 3xx 重定向；
 * 4. **本地磁盘缓存与过期兜底**：有效期内命中本地缓存零流量，网络异常时回退展示过期缓存并向调用方透出错误码。
 */
class BuguLibraryClient(
    private val httpClientHelper: HttpClientHelper,
    cacheDir: File,
    private val catalogUrls: List<String> = DEFAULT_CATALOG_URLS,
    private val cacheTtlMs: Long = DEFAULT_CACHE_TTL_MS,
    private val clockMillis: () -> Long = System::currentTimeMillis,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
) {
    private val cacheLock = Any()
    private val cacheFile = File(cacheDir, CACHE_FILE_NAME)
    private val cacheStore = GuardedJsonStore<BuguCatalogCacheEntry>(
        storeName = "bugu_catalog_cache",
        fileProvider = { cacheFile },
        decoder = { raw -> AppJson.Lenient.decodeFromString(raw) },
        encoder = { entry -> AppJson.DefaultEncoded.encodeToString(entry) },
        clock = clockMillis,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    /** 纯离线读取本地磁盘缓存，不触发任何网络 I/O。 */
    suspend fun loadCachedOnly(): BuguCatalogLoadResult? = withContext(ioDispatcher) {
        val entry = synchronized(cacheLock) { cacheStore.load() }
        if (entry == null || entry.songs.isEmpty()) return@withContext null
        val now = clockMillis()
        val fresh = now >= entry.fetchedAtEpochMs && (now - entry.fetchedAtEpochMs) < cacheTtlMs
        BuguCatalogLoadResult(
            catalog = BuguCatalog(songs = entry.songs, generatedAt = entry.generatedAt),
            source = if (fresh) BuguCatalogSource.CACHE_FRESH else BuguCatalogSource.CACHE_STALE_FALLBACK,
            cachedAtEpochMs = entry.fetchedAtEpochMs,
        )
    }

    /**
     * 按需加载曲库目录：
     * - [forceRefresh] 为 false 且本地缓存未过期时直接返回本地缓存；
     * - 否则通过 [HttpClientHelper] 按需请求公开曲库，成功后原子落盘；
     * - 请求或解析失败且本地存在旧缓存时，回退返回旧缓存并附带 [BuguCatalogLoadResult.fallbackError]。
     */
    suspend fun fetchCatalog(forceRefresh: Boolean = false): BuguCatalogFetchOutcome = withContext(ioDispatcher) {
        val cached = synchronized(cacheLock) { cacheStore.load() }
        val now = clockMillis()
        if (!forceRefresh && cached != null && cached.songs.isNotEmpty() &&
            now >= cached.fetchedAtEpochMs && (now - cached.fetchedAtEpochMs) < cacheTtlMs
        ) {
            return@withContext BuguCatalogFetchOutcome.Success(
                BuguCatalogLoadResult(
                    catalog = BuguCatalog(songs = cached.songs, generatedAt = cached.generatedAt),
                    source = BuguCatalogSource.CACHE_FRESH,
                    cachedAtEpochMs = cached.fetchedAtEpochMs,
                ),
            )
        }

        try {
            val freshCatalog = fetchFromEndpoints()
            val fetchedAt = clockMillis()
            synchronized(cacheLock) {
                cacheStore.save(
                    BuguCatalogCacheEntry(
                        fetchedAtEpochMs = fetchedAt,
                        generatedAt = freshCatalog.generatedAt,
                        songs = freshCatalog.songs,
                    ),
                )
            }
            BuguCatalogFetchOutcome.Success(
                BuguCatalogLoadResult(
                    catalog = freshCatalog,
                    source = BuguCatalogSource.NETWORK,
                    cachedAtEpochMs = fetchedAt,
                ),
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: BuguLibraryException) {
            Timber.w(e, "Bugu catalog fetch failed: code=%s", e.code)
            fallbackOrFailure(cached, e.code, e.message ?: e.code.name)
        } catch (e: ResponseTooLargeException) {
            Timber.w(e, "Bugu catalog response exceeded byte limit")
            fallbackOrFailure(cached, BuguLibraryErrorCode.RESPONSE_TOO_LARGE, "Response exceeds size cap")
        } catch (e: IOException) {
            Timber.w(e, "Bugu catalog network error")
            fallbackOrFailure(cached, BuguLibraryErrorCode.REQUEST_FAILED, e.message ?: "Network error")
        } catch (e: Exception) {
            Timber.w(e, "Bugu catalog unexpected error")
            fallbackOrFailure(cached, BuguLibraryErrorCode.REQUEST_FAILED, e.message ?: "Unexpected error")
        }
    }

    private fun fallbackOrFailure(
        cached: BuguCatalogCacheEntry?,
        errorCode: BuguLibraryErrorCode,
        detail: String,
    ): BuguCatalogFetchOutcome {
        if (cached != null && cached.songs.isNotEmpty()) {
            return BuguCatalogFetchOutcome.Success(
                BuguCatalogLoadResult(
                    catalog = BuguCatalog(songs = cached.songs, generatedAt = cached.generatedAt),
                    source = BuguCatalogSource.CACHE_STALE_FALLBACK,
                    cachedAtEpochMs = cached.fetchedAtEpochMs,
                    fallbackError = errorCode,
                ),
            )
        }
        return BuguCatalogFetchOutcome.Failure(code = errorCode, detail = detail)
    }

    private suspend fun fetchFromEndpoints(): BuguCatalog {
        if (catalogUrls.isEmpty()) {
            throw BuguLibraryException(BuguLibraryErrorCode.REQUEST_FAILED, "No catalog endpoint configured")
        }
        var lastError: BuguLibraryException? = null
        for ((idx, endpoint) in catalogUrls.withIndex()) {
            try {
                val body = requestSingleEndpoint(endpoint)
                return parseBuguCatalogJson(body)
            } catch (e: CancellationException) {
                throw e
            } catch (e: BuguLibraryException) {
                lastError = e
                // 仅当端点返回 404 且仍有备选路径时尝试下一个候选 JSON 路径
                val canTryNext = e.code == BuguLibraryErrorCode.HTTP_ERROR &&
                    e.message?.contains("404") == true &&
                    idx + 1 < catalogUrls.size
                if (!canTryNext) throw e
            }
        }
        throw lastError ?: BuguLibraryException(BuguLibraryErrorCode.REQUEST_FAILED, "Catalog fetch failed")
    }

    private suspend fun requestSingleEndpoint(url: String): String {
        val parsedUrl = url.toHttpUrlOrNull()
            ?: throw BuguLibraryException(BuguLibraryErrorCode.REQUEST_FAILED, "Invalid catalog URL")
        val headers = mapOf("Accept" to "application/json")
        var currentUrl = parsedUrl
        var redirectsFollowed = 0

        while (true) {
            val response = httpClientHelper.getNoRedirect(url = currentUrl.toString(), headers = headers)
            val code = response.code
            if (code in 301..308) {
                val location = response.header("Location")
                response.close()
                if (location.isNullOrBlank() || redirectsFollowed >= MAX_SAME_HOST_REDIRECTS) {
                    throw BuguLibraryException(BuguLibraryErrorCode.UNTRUSTED_REDIRECT, "Redirect limit exceeded")
                }
                val nextUrl = currentUrl.resolve(location)
                    ?: throw BuguLibraryException(BuguLibraryErrorCode.UNTRUSTED_REDIRECT, "Invalid redirect URL")
                if (!nextUrl.isHttps || !nextUrl.host.equals(currentUrl.host, ignoreCase = true)) {
                    throw BuguLibraryException(
                        BuguLibraryErrorCode.UNTRUSTED_REDIRECT,
                        "Cross-host or non-HTTPS redirect rejected",
                    )
                }
                currentUrl = nextUrl
                redirectsFollowed++
                continue
            }
            if (code !in 200..299) {
                response.close()
                throw BuguLibraryException(BuguLibraryErrorCode.HTTP_ERROR, "HTTP status $code")
            }
            return response.readBodyCapped(MAX_CATALOG_BYTES)
        }
    }

    companion object {
        const val BUGU_LIBRARY_SITE_URL: String = "https://bugu-tunes.yixiaojiu.top/"
        const val CACHE_FILE_NAME: String = "bugu_catalog_cache.json"
        const val DEFAULT_CACHE_TTL_MS: Long = 6L * 60L * 60L * 1000L
        const val MAX_CATALOG_BYTES: Int = 4 * 1024 * 1024
        private const val MAX_SAME_HOST_REDIRECTS: Int = 1

        val DEFAULT_CATALOG_URLS: List<String> = listOf(
            "https://bugu-tunes.yixiaojiu.top/songs.json",
            "https://bugu-tunes.yixiaojiu.top/data/songs.json",
        )

        /**
         * 严格解析公开曲库目录 JSON（离线纯函数，便于单测直接覆盖）。
         * 兼容 `{ "songs": [...], "generated_at": "..." }`、camelCase `generatedAt` 及顶层数组；
         * 单首异常曲目静默跳过，避免个别坏条目拖垮整库。
         */
        fun parseBuguCatalogJson(raw: String): BuguCatalog {
            val root = try {
                AppJson.Lenient.parseToJsonElement(raw)
            } catch (e: Exception) {
                throw BuguLibraryException(BuguLibraryErrorCode.INVALID_CATALOG, "Malformed catalog JSON", e)
            }

            val songsArray: JsonArray
            val generatedAt: String?
            when (root) {
                is JsonObject -> {
                    val field = root["songs"] as? JsonArray
                        ?: throw BuguLibraryException(
                            BuguLibraryErrorCode.INVALID_CATALOG,
                            "Catalog object missing songs array",
                        )
                    songsArray = field
                    generatedAt = optionalText(root["generated_at"]) ?: optionalText(root["generatedAt"])
                }
                is JsonArray -> {
                    songsArray = root
                    generatedAt = null
                }
                else -> {
                    throw BuguLibraryException(
                        BuguLibraryErrorCode.INVALID_CATALOG,
                        "Catalog root must be JSON object or array",
                    )
                }
            }

            val songs = ArrayList<BuguSong>(songsArray.size)
            val seenIds = HashSet<String>(songsArray.size)
            for (item in songsArray) {
                val song = parseSongElement(item) ?: continue
                if (seenIds.add(song.id)) {
                    songs.add(song)
                }
            }
            if (songs.isEmpty()) {
                throw BuguLibraryException(BuguLibraryErrorCode.EMPTY_CATALOG, "Catalog has no valid songs")
            }
            return BuguCatalog(songs = songs, generatedAt = generatedAt)
        }

        /** 内置离线示范曲谱（零网络依赖，供首次离线试听与地砖映射体验）。 */
        fun builtInSampleCatalog(): BuguCatalog = BuguCatalog(
            songs = listOf(
                BuguSong(
                    id = "builtin-twinkle-star",
                    title = "Twinkle Star",
                    subtitle = "Traditional 7-Scale Etude",
                    bpm = 108.0,
                    instrument = MusicInstrument.RECORDER.id,
                    sheet = "A A J J | K K J - | F F D D | S S A - | J J F F | D D S - | J J F F | D D S - | A A J J | K K J - | F F D D | S S A -",
                    tags = listOf("offline", "beginner", "recorder"),
                    difficulty = 1,
                ),
                BuguSong(
                    id = "builtin-ode-to-joy",
                    title = "Ode to Joy",
                    subtitle = "Beethoven 7-Scale Excerpt",
                    bpm = 116.0,
                    instrument = MusicInstrument.RECORDER.id,
                    sheet = "D D F J | J F D S | A A S D | D - [SS] - | D D F J | J F D S | A A S D | S - [AA] -",
                    tags = listOf("offline", "classic", "recorder"),
                    difficulty = 1,
                ),
                BuguSong(
                    id = "builtin-guitar-progression",
                    title = "Campfire Chords",
                    subtitle = "C - G - Am - F Guitar Loop",
                    bpm = 96.0,
                    instrument = MusicInstrument.GUITAR.id,
                    sheet = "A 0 A [AA] | J 0 J [JJ] | K 0 K [KK] | F 0 F [FF] | A - J - | K - F - | A 0 0 0",
                    tags = listOf("offline", "guitar", "chords"),
                    difficulty = 2,
                ),
            ),
            generatedAt = "offline-builtin",
        )

        private fun optionalText(element: JsonElement?): String? {
            val prim = element as? JsonPrimitive ?: return null
            if (!prim.isString) return null
            return prim.contentOrNull?.trim()?.takeIf { it.isNotEmpty() }
        }

        private fun parseSongElement(element: JsonElement): BuguSong? {
            val obj = element as? JsonObject ?: return null
            val id = optionalText(obj["id"]) ?: return null
            val title = optionalText(obj["title"]) ?: return null
            val sheetPrim = obj["sheet"] as? JsonPrimitive ?: return null
            if (!sheetPrim.isString) return null
            val sheet = sheetPrim.content
            if (sheet.isBlank()) return null

            val bpm = (obj["bpm"] as? JsonPrimitive)?.doubleOrNull ?: return null
            if (!bpm.isFinite() || bpm < 20.0 || bpm > 400.0) return null

            val inst = optionalText(obj["instrument"])?.lowercase(Locale.ROOT) ?: return null
            if (inst != MusicInstrument.RECORDER.id && inst != MusicInstrument.GUITAR.id) return null

            val rawDiff = (obj["difficulty"] as? JsonPrimitive)?.intOrNull
            val difficulty = rawDiff?.takeIf { it in 1..3 }

            val tags = (obj["tags"] as? JsonArray)?.mapNotNull { optionalText(it) } ?: emptyList()

            return BuguSong(
                id = id,
                title = title,
                bpm = bpm,
                sheet = sheet,
                instrument = inst,
                subtitle = optionalText(obj["subtitle"]),
                author = optionalText(obj["author"]),
                notes = optionalText(obj["notes"]),
                tags = tags,
                difficulty = difficulty,
            )
        }
    }
}
