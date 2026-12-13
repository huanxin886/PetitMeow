package com.aliothmoon.maafw.ui.settings

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.MaaDispatchers
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import okhttp3.Call
import okhttp3.Callback
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import timber.log.Timber
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest
import java.util.Locale
import java.util.concurrent.TimeUnit
import kotlin.coroutines.resumeWithException

@Serializable
data class ContributorsPayload(
    @SerialName("schema_version")
    val schemaVersion: Int = 1,
    @SerialName("generated_at")
    val generatedAt: String = "",
    val repos: ContributorRepos = ContributorRepos(),
    val stats: ContributorStats = ContributorStats(),
    val contributors: List<ContributorEntry> = emptyList(),
)

@Serializable
data class ContributorRepos(
    val petitmeow: String = "",
    val upstream: String = "",
)

@Serializable
data class ContributorStats(
    val total: Int = 0,
    val petitmeow: Int = 0,
    val upstream: Int = 0,
    val both: Int = 0,
)

@Serializable
data class ContributorEntry(
    val login: String,
    @SerialName("avatar_url")
    val avatarUrl: String,
    @SerialName("html_url")
    val htmlUrl: String,
    @SerialName("petitmeow_commits")
    val petitmeowCommits: Int = 0,
    @SerialName("upstream_commits")
    val upstreamCommits: Int = 0,
    @SerialName("total_commits")
    val totalCommits: Int = 0,
    val sources: List<String> = emptyList(),
) {
    val hasPetitmeow: Boolean
        get() = petitmeowCommits > 0 || SOURCE_PETITMEOW in sources

    val hasUpstream: Boolean
        get() = upstreamCommits > 0 || SOURCE_UPSTREAM in sources

    companion object {
        const val SOURCE_PETITMEOW = "petitmeow"
        const val SOURCE_UPSTREAM = "upstream"
    }
}

enum class ContributorFilter {
    ALL,
    PETITMEOW,
    UPSTREAM,
}

enum class ContributorsDataOrigin {
    CACHE,
    BUNDLED,
    REMOTE,
}

data class ContributorsSnapshot(
    val payload: ContributorsPayload,
    val origin: ContributorsDataOrigin,
    val lastUpdatedMillis: Long?,
)

sealed interface ContributorsRefreshResult {
    data class Success(val snapshot: ContributorsSnapshot) : ContributorsRefreshResult
    data class Failure(
        val fallback: ContributorsSnapshot?,
        val errorMessage: String,
    ) : ContributorsRefreshResult
}

private const val MAX_AVATAR_MEMORY_ENTRIES = 64

/**
 * 线程安全的定长内存 LRU 缓存。
 *
 * 不直接依赖 `android.util.LruCache`：在 JVM 单元测试启用 `isReturnDefaultValues=true` 时，
 * Android stub 的 `LruCache` 不会保留键值；使用 `LinkedHashMap` 可在真机与单测保持一致行为。
 */
internal class AvatarMemoryLruCache(private val maxEntries: Int = MAX_AVATAR_MEMORY_ENTRIES) {
    private val map = object : LinkedHashMap<String, Bitmap>(maxEntries + 1, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, Bitmap>?): Boolean =
            size > maxEntries
    }

    @Synchronized
    fun get(key: String): Bitmap? = map[key]

    @Synchronized
    fun put(key: String, bitmap: Bitmap) {
        map[key] = bitmap
    }

    @Synchronized
    fun clear() {
        map.clear()
    }
}

/**
 * 开发者与贡献者数据仓库。
 *
 * 严格遵守“默认零静默联网”约束：
 * - 初始化、设置页摘要与离线首屏渲染仅读取磁盘缓存 `cacheDir/contributors/contributors.json`
 *   或 APK 内置 `assets/contributors.json`；
 * - 仅当用户主动打开贡献者弹窗且本地缓存已过期（>24h）或手动点击刷新按钮时，
 *   才异步请求远端权威快照并原子写入磁盘缓存。
 */
class ContributorsRepository internal constructor(
    private val cacheRootDir: File,
    okHttpClient: OkHttpClient,
    private val bundledAssetOpener: () -> InputStream?,
    private val avatarDecoder: (ByteArray) -> Bitmap?,
    private val remoteUrl: String = REMOTE_CONTRIBUTORS_URL,
    private val clockMillis: () -> Long = System::currentTimeMillis,
) {
    constructor(
        context: Context,
        okHttpClient: OkHttpClient,
    ) : this(
        cacheRootDir = File(context.applicationContext.cacheDir, CACHE_SUBDIR),
        okHttpClient = okHttpClient,
        bundledAssetOpener = openBundledAsset(context.applicationContext),
        avatarDecoder = { bytes -> BitmapFactory.decodeByteArray(bytes, 0, bytes.size) },
    )

    private val shortTimeoutClient: OkHttpClient = okHttpClient.newBuilder()
        .connectTimeout(CONNECT_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .readTimeout(READ_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .callTimeout(CALL_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .build()

    private val jsonCacheFile: File
        get() = File(cacheRootDir, BUNDLED_ASSET_NAME)

    private val avatarsCacheDir: File
        get() = File(cacheRootDir, AVATARS_SUBDIR)

    private val cacheWriteMutex = Mutex()
    private val avatarMemoryCache = AvatarMemoryLruCache()

    /**
     * 离线即时读取贡献者快照：优先读取本地磁盘缓存，无缓存或缓存损坏时回落 APK 内置快照。
     * 不触发任何网络请求。
     */
    suspend fun loadOfflineSnapshot(): ContributorsSnapshot? = withContext(MaaDispatchers.IO) {
        readCachedSnapshot() ?: readBundledSnapshot()
    }

    /** 判断磁盘缓存是否缺失或已超过 24 小时有效期。 */
    fun isCacheExpired(): Boolean {
        val file = jsonCacheFile
        if (!file.isFile) return true
        val modifiedAt = file.lastModified()
        if (modifiedAt <= 0L) return true
        val age = clockMillis() - modifiedAt
        return age < 0L || age >= CACHE_TTL_MILLIS
    }

    /**
     * 从 GitHub Raw 权威源拉取最新 `contributors.json`，成功时原子覆盖磁盘缓存，
     * 失败时静默降级至现有磁盘缓存或内置快照。
     */
    suspend fun refreshFromRemote(): ContributorsRefreshResult {
        val parsedUrl = remoteUrl.toHttpUrlOrNull()
        if (parsedUrl == null || !parsedUrl.isHttps) {
            return ContributorsRefreshResult.Failure(
                fallback = loadOfflineSnapshot(),
                errorMessage = "Invalid remote contributors URL",
            )
        }

        val request = Request.Builder()
            .url(parsedUrl)
            .header("Accept", "application/json")
            .header("Cache-Control", "no-cache")
            .get()
            .build()

        return try {
            val response = shortTimeoutClient.newCall(request).awaitResponse()
            val bodyText = withContext(MaaDispatchers.IO) {
                response.use { resp ->
                    if (!resp.isSuccessful) {
                        throw IOException("HTTP ${resp.code}")
                    }
                    resp.body.string()
                }
            }
            val parsed = decodeAndNormalizePayload(bodyText)
                ?: throw IOException("Empty or invalid contributors payload")

            val updatedAt = withContext(MaaDispatchers.IO) {
                cacheWriteMutex.withLock {
                    writeAtomically(jsonCacheFile, bodyText.toByteArray(Charsets.UTF_8))
                    val now = clockMillis()
                    jsonCacheFile.setLastModified(now)
                    jsonCacheFile.lastModified().takeIf { it > 0L } ?: now
                }
            }

            ContributorsRefreshResult.Success(
                ContributorsSnapshot(
                    payload = parsed,
                    origin = ContributorsDataOrigin.REMOTE,
                    lastUpdatedMillis = updatedAt,
                ),
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "Failed to refresh contributors list from remote")
            ContributorsRefreshResult.Failure(
                fallback = loadOfflineSnapshot(),
                errorMessage = e.message?.takeIf(String::isNotBlank) ?: e::class.java.simpleName,
            )
        }
    }

    /** 同步读取内存缓存中的头像位图，避免弹窗切换筛选时重复闪烁。 */
    fun getCachedAvatar(login: String): Bitmap? =
        avatarMemoryCache.get(login.trim().lowercase(Locale.ROOT))

    /**
     * 按需加载单个贡献者头像：内存 LRU -> 磁盘缓存 -> 远端 `?s=128` 拉取并解码落盘。
     * 任意环节失败均返回 null，由界面平滑回退至 Material 3 主题色首字母圆标。
     */
    suspend fun loadAvatar(entry: ContributorEntry): Bitmap? {
        val key = entry.login.trim().lowercase(Locale.ROOT)
        if (key.isEmpty()) return null

        avatarMemoryCache.get(key)?.let { return it }

        val diskHit = withContext(MaaDispatchers.IO) {
            readAvatarFromDisk(key)
        }
        if (diskHit != null) {
            avatarMemoryCache.put(key, diskHit)
            return diskHit
        }

        val avatarUrl = buildAvatarFetchUrl(entry.avatarUrl, AVATAR_FETCH_SIZE) ?: return null
        val request = Request.Builder()
            .url(avatarUrl)
            .get()
            .build()

        return try {
            val response = shortTimeoutClient.newCall(request).awaitResponse()
            val decoded = withContext(MaaDispatchers.IO) {
                val bytes = response.use { resp ->
                    if (!resp.isSuccessful) return@withContext null
                    val contentLength = resp.body.contentLength()
                    if (contentLength > MAX_AVATAR_BYTES) return@withContext null
                    resp.body.bytes()
                }
                if (bytes.isEmpty() || bytes.size > MAX_AVATAR_BYTES) return@withContext null
                val bitmap = runCatching { avatarDecoder(bytes) }.getOrNull() ?: return@withContext null
                runCatching { writeAtomically(avatarCacheFile(key), bytes) }
                bitmap
            }
            if (decoded != null) {
                avatarMemoryCache.put(key, decoded)
            }
            decoded
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.d(e, "Failed to fetch avatar for %s", entry.login)
            null
        }
    }

    /** 仅用于测试验证磁盘命中与冷启动行为时清空内存缓存。 */
    internal fun clearMemoryAvatarCacheForTest() {
        avatarMemoryCache.clear()
    }

    private fun readCachedSnapshot(): ContributorsSnapshot? {
        val file = jsonCacheFile
        if (!file.isFile) return null
        val payload = runCatching {
            file.readText(Charsets.UTF_8).let(::decodeAndNormalizePayload)
        }.getOrNull()
        if (payload == null) {
            runCatching { file.delete() }
            return null
        }
        return ContributorsSnapshot(
            payload = payload,
            origin = ContributorsDataOrigin.CACHE,
            lastUpdatedMillis = file.lastModified().takeIf { it > 0L },
        )
    }

    private fun readBundledSnapshot(): ContributorsSnapshot? {
        val payload = runCatching {
            bundledAssetOpener()?.use { stream ->
                stream.bufferedReader(Charsets.UTF_8).readText().let(::decodeAndNormalizePayload)
            }
        }.getOrNull() ?: return null
        return ContributorsSnapshot(
            payload = payload,
            origin = ContributorsDataOrigin.BUNDLED,
            lastUpdatedMillis = null,
        )
    }

    private fun readAvatarFromDisk(loginKey: String): Bitmap? {
        val file = avatarCacheFile(loginKey)
        if (!file.isFile || file.length() <= 0L || file.length() > MAX_AVATAR_BYTES) return null
        val bytes = runCatching { file.readBytes() }.getOrNull() ?: return null
        val bitmap = runCatching { avatarDecoder(bytes) }.getOrNull()
        if (bitmap == null) {
            runCatching { file.delete() }
        }
        return bitmap
    }

    private fun avatarCacheFile(loginKey: String): File =
        File(avatarsCacheDir, "${sha256Hex(loginKey)}.img")

    private fun writeAtomically(target: File, bytes: ByteArray) {
        val parent = target.parentFile ?: return
        if (!parent.exists()) {
            parent.mkdirs()
        }
        val temp = File(parent, "${target.name}.tmp")
        try {
            temp.writeBytes(bytes)
            if (target.exists() && !temp.renameTo(target)) {
                // 某些文件系统不支持直接覆盖已存在目标，先删除再移动
                target.delete()
                check(temp.renameTo(target)) { "Failed to replace ${target.name}" }
            } else if (!target.exists()) {
                check(temp.renameTo(target)) { "Failed to move ${target.name} into place" }
            }
        } finally {
            temp.delete()
        }
    }

    companion object {
        const val REMOTE_CONTRIBUTORS_URL =
            "https://raw.githubusercontent.com/huanxin886/PetitMeow/main/app/src/main/assets/contributors.json"
        const val BUNDLED_ASSET_NAME = "contributors.json"
        const val CACHE_SUBDIR = "contributors"
        const val AVATARS_SUBDIR = "avatars"
        const val AVATAR_FETCH_SIZE = 128

        private const val SCHEMA_VERSION_V1 = 1
        private const val CONNECT_TIMEOUT_SECONDS = 8L
        private const val READ_TIMEOUT_SECONDS = 10L
        private const val CALL_TIMEOUT_SECONDS = 15L
        private const val MAX_AVATAR_BYTES = 2 * 1024 * 1024
        internal val CACHE_TTL_MILLIS = TimeUnit.HOURS.toMillis(24)

        private fun openBundledAsset(appContext: Context): () -> InputStream? = {
            runCatching { appContext.assets.open(BUNDLED_ASSET_NAME) }.getOrNull()
        }

        private val jsonCodec = Json {
            ignoreUnknownKeys = true
            isLenient = true
        }

        internal fun decodeAndNormalizePayload(raw: String): ContributorsPayload? {
            if (raw.isBlank()) return null
            val decoded = runCatching {
                jsonCodec.decodeFromString<ContributorsPayload>(raw)
            }.getOrNull() ?: return null
            if (decoded.schemaVersion != SCHEMA_VERSION_V1 || decoded.contributors.isEmpty()) {
                return null
            }
            val sorted = sortContributors(decoded.contributors, ContributorFilter.ALL)
            val computedStats = ContributorStats(
                total = sorted.size,
                petitmeow = sorted.count { it.hasPetitmeow },
                upstream = sorted.count { it.hasUpstream },
                both = sorted.count { it.hasPetitmeow && it.hasUpstream },
            )
            return decoded.copy(
                stats = computedStats,
                contributors = sorted,
            )
        }

        /**
         * 统一排序与分组筛选：
         * - `ALL` / `PETITMEOW`：本仓提交者优先 -> 本仓提交数降序 -> 上游提交数降序 -> login 升序；
         * - `UPSTREAM`：上游提交数降序 -> 本仓提交数降序 -> login 升序。
         */
        fun sortContributors(
            contributors: List<ContributorEntry>,
            filter: ContributorFilter = ContributorFilter.ALL,
        ): List<ContributorEntry> {
            val filtered = when (filter) {
                ContributorFilter.ALL -> contributors
                ContributorFilter.PETITMEOW -> contributors.filter { it.hasPetitmeow }
                ContributorFilter.UPSTREAM -> contributors.filter { it.hasUpstream }
            }
            return when (filter) {
                ContributorFilter.ALL, ContributorFilter.PETITMEOW -> filtered.sortedWith(
                    compareBy<ContributorEntry>(
                        { if (it.hasPetitmeow) 0 else 1 },
                        { -it.petitmeowCommits },
                        { -it.upstreamCommits },
                        { it.login.lowercase(Locale.ROOT) },
                        { it.login },
                    ),
                )

                ContributorFilter.UPSTREAM -> filtered.sortedWith(
                    compareBy<ContributorEntry>(
                        { -it.upstreamCommits },
                        { -it.petitmeowCommits },
                        { it.login.lowercase(Locale.ROOT) },
                        { it.login },
                    ),
                )
            }
        }

        /** 校验头像 URL 仅指向 GitHub 可信域的 HTTPS 地址并附加 `?s=128` 尺寸参数。 */
        internal fun buildAvatarFetchUrl(rawUrl: String, size: Int = AVATAR_FETCH_SIZE): String? {
            val parsed = rawUrl.trim().toHttpUrlOrNull() ?: return null
            if (!parsed.isHttps) return null
            val host = parsed.host.lowercase(Locale.ROOT)
            if (host != "avatars.githubusercontent.com" && host != "github.com") return null
            return parsed.newBuilder()
                .removeAllQueryParameters("s")
                .removeAllQueryParameters("size")
                .addQueryParameter("s", size.toString())
                .build()
                .toString()
        }

        internal fun sha256Hex(input: String): String {
            val digest = MessageDigest.getInstance("SHA-256")
                .digest(input.toByteArray(Charsets.UTF_8))
            return digest.joinToString("") { "%02x".format(it) }
        }
    }
}

private suspend fun Call.awaitResponse(): Response = suspendCancellableCoroutine { continuation ->
    continuation.invokeOnCancellation { cancel() }
    enqueue(object : Callback {
        override fun onFailure(call: Call, e: IOException) {
            if (continuation.isActive) {
                continuation.resumeWithException(e)
            }
        }

        override fun onResponse(call: Call, response: Response) {
            continuation.resume(response) { _, _, _ ->
                runCatching { response.close() }
            }
        }
    })
}
