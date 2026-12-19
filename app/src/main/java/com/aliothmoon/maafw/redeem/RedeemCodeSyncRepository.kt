package com.aliothmoon.maafw.redeem

import android.content.Context
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.ByteArrayOutputStream
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import java.io.File
import java.io.IOException
import java.security.MessageDigest
import java.time.Instant
import java.time.LocalDate
import java.time.LocalDateTime
import java.time.OffsetDateTime
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.time.format.DateTimeParseException
import java.util.Locale
import java.util.concurrent.TimeUnit
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import okhttp3.Call
import okhttp3.Callback
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import timber.log.Timber

/** 单条礼包兑换码目录项（对齐上游 PR #346 API Schema）。 */
@Serializable
data class RedeemCodeEntry(
    val code: String,
    val reward: String = "",
    @SerialName("all_rewards")
    val allRewards: String = "",
    @SerialName("expires_at")
    val expiresAt: String = "",
)

enum class RedeemCatalogSource {
    REMOTE,
    CACHE,
    BUNDLED,
}

data class RedeemCatalogSnapshot(
    val author: String = "",
    val codes: List<RedeemCodeEntry> = emptyList(),
    val source: RedeemCatalogSource = RedeemCatalogSource.BUNDLED,
    val fetchedAt: String? = null,
    val fetchedAtEpochMs: Long? = null,
)

enum class RedeemCodeOutcome {
    REDEEMED,
    INVALID,
}

@Serializable
data class RedeemCodeRecord(
    val status: String,
    @SerialName("updated_at_ms")
    val updatedAtEpochMs: Long = 0L,
) {
    fun outcomeOrNull(): RedeemCodeOutcome? = when (status.lowercase(Locale.ROOT)) {
        OUTCOME_REDEEMED -> RedeemCodeOutcome.REDEEMED
        OUTCOME_INVALID -> RedeemCodeOutcome.INVALID
        else -> null
    }

    companion object {
        const val OUTCOME_REDEEMED = "redeemed"
        const val OUTCOME_INVALID = "invalid"
    }
}

@Serializable
private data class RedeemCacheFile(
    @SerialName("schema_version")
    val schemaVersion: Int = CACHE_SCHEMA_VERSION,
    @SerialName("source_url")
    val sourceUrl: String = RedeemCodeSyncRepository.REDEEM_CODES_API_URL,
    val author: String = "",
    @SerialName("fetched_at")
    val fetchedAt: String = "",
    @SerialName("fetched_at_ms")
    val fetchedAtEpochMs: Long = 0L,
    val codes: List<RedeemCodeEntry> = emptyList(),
)

@Serializable
private data class RedeemAccountBucketFile(
    @SerialName("last_seen_at_ms")
    val lastSeenAtEpochMs: Long = 0L,
    val records: Map<String, RedeemCodeRecord> = emptyMap(),
)

@Serializable
private data class RedeemAccountHistoryFile(
    @SerialName("schema_version")
    val schemaVersion: Int = HISTORY_SCHEMA_VERSION,
    @SerialName("active_account_hash")
    val activeAccountHash: String = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
    val buckets: Map<String, RedeemAccountBucketFile> = emptyMap(),
)

/** 面向 UI 与业务层的不可变聚合快照（所有账号桶键均为 `default` 或 `acct_<16hex>`，绝无明文 UID）。 */
data class RedeemSyncUiSnapshot(
    val catalog: RedeemCatalogSnapshot = RedeemCatalogSnapshot(),
    val activeAccountHash: String = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
    val knownAccountHashes: List<String> = listOf(RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH),
    /** Map<accountHash, Map<UPPER_CODE, RedeemCodeRecord>> */
    val recordsByAccount: Map<String, Map<String, RedeemCodeRecord>> = emptyMap(),
    val nowEpochMs: Long = 0L,
) {
    fun recordsFor(accountHash: String): Map<String, RedeemCodeRecord> =
        recordsByAccount[RedeemCodeSyncRepository.sanitizeAccountHash(accountHash)].orEmpty()

    fun activeCatalogEntries(nowMs: Long = nowEpochMs.takeIf { it > 0L } ?: System.currentTimeMillis()): List<RedeemCodeEntry> =
        catalog.codes.filterNot { RedeemCodeSyncRepository.isCodeExpired(it, nowMs) }

    fun expiredCatalogCount(nowMs: Long = nowEpochMs.takeIf { it > 0L } ?: System.currentTimeMillis()): Int =
        catalog.codes.count { RedeemCodeSyncRepository.isCodeExpired(it, nowMs) }
}

sealed interface RedeemSyncResult {
    data class Success(
        val snapshot: RedeemSyncUiSnapshot,
        val activeCount: Int,
        val expiredFilteredCount: Int,
    ) : RedeemSyncResult

    data class Failure(
        val fallback: RedeemSyncUiSnapshot,
        val errorCode: String,
    ) : RedeemSyncResult
}

/** 注入给 `RunPlanBuilder` -> `PetitRedeemCodes` 的单轮内存载荷（已过滤过期码与当前账号已兑码）。 */
data class RedeemCodeRunInjection(
    val onlineCodesCsv: String = "",
    val customCodesCsv: String = "",
    val skipCodesCsv: String = "",
    val activeAccountHash: String = RedeemCodeSyncRepository.DEFAULT_ACCOUNT_HASH,
    val source: RedeemCatalogSource = RedeemCatalogSource.BUNDLED,
    val activeCount: Int = 0,
    val expiredFilteredCount: Int = 0,
)

private const val CACHE_SCHEMA_VERSION = 1
private const val HISTORY_SCHEMA_VERSION = 1

/**
 * 按需在线兑换码同步、UTC+8 过期过滤与哈希分 UID 记忆仓库。
 *
 * 严格遵守“零静默联网”与“零明文 UID 落盘/写日志”红线：
 * - 构造、[loadOfflineSnapshot] 与进程启动初始化仅读本地缓存与内置 `redeem_codes.json`，绝不联网；
 * - 仅当用户显式点击同步按钮或显式开启“兑换前自动同步”（默认关闭）时，才请求受信任 HTTPS API；
 * - 所有账号隔离桶键均经 `SHA-256("petit-uid-v1:" + digits)` 截断 16 位十六进制（`acct_<16hex>`）
 *   并通过正则白名单校验，杜绝任何明文裸 UID 落盘或写入日志。
 */
class RedeemCodeSyncRepository internal constructor(
    private val storageDir: File,
    okHttpClient: OkHttpClient,
    private val bundledCodesFileProvider: () -> File?,
    private val remoteUrl: String = REDEEM_CODES_API_URL,
    private val allowLoopbackHttp: Boolean = false,
    private val clockMillis: () -> Long = System::currentTimeMillis,
) {
    constructor(
        context: Context,
        okHttpClient: OkHttpClient,
        piRootProvider: () -> File?,
    ) : this(
        storageDir = File(context.applicationContext.filesDir, STORAGE_SUBDIR),
        okHttpClient = okHttpClient,
        bundledCodesFileProvider = {
            piRootProvider()?.let { root -> File(root, BUNDLED_REDEEM_REL_PATH) }
        },
    )

    private val shortTimeoutClient: OkHttpClient = okHttpClient.newBuilder()
        .connectTimeout(CONNECT_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .readTimeout(READ_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .callTimeout(CALL_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        .build()

    private val cacheFile: File get() = File(storageDir, CACHE_FILE_NAME)
    private val historyFile: File get() = File(storageDir, HISTORY_FILE_NAME)

    private val ioLock = Any()
    private val networkMutex = Mutex()

    private val _state = MutableStateFlow(RedeemSyncUiSnapshot())
    val state: StateFlow<RedeemSyncUiSnapshot> = _state.asStateFlow()

    /**
     * 纯离线加载当前目录与分账号已兑记录（本地缓存 -> 内置 `redeem_codes.json`）。
     * 严禁触发任何网络请求。
     */
    fun loadOfflineSnapshot(): RedeemSyncUiSnapshot = synchronized(ioLock) {
        val catalog = readCachedCatalogLocked() ?: readBundledCatalogLocked()
        val history = readHistoryLocked()
        publishLocked(buildUiSnapshotLocked(catalog, history))
    }

    /**
     * 显式按需拉取在线兑换码：严格校验 HTTPS、HTTP 200、体积上限 512 KiB 与 JSON Schema；
     * 仅在校验通过且至少含 1 条合法码时原子更新磁盘缓存，否则保留原有缓存/内置兜底。
     */
    suspend fun syncOnlineCodes(): RedeemSyncResult = networkMutex.withLock {
        val targetUrl = remoteUrl.toHttpUrlOrNull()
        val schemeAllowed = targetUrl != null && (
            targetUrl.scheme == "https" ||
                (allowLoopbackHttp && targetUrl.scheme == "http" && targetUrl.host in LOOPBACK_HOSTS)
            )
        if (!schemeAllowed) {
            return@withLock RedeemSyncResult.Failure(
                fallback = loadOfflineSnapshot(),
                errorCode = ERROR_INVALID_URL,
            )
        }

        val fetched = withContext(MaaDispatchers.IO) {
            runCatching { fetchRemotePayload(remoteUrl) }
        }
        val bodyBytes = fetched.getOrElse { err ->
            if (err is CancellationException) throw err
            Timber.w(err, "Redeem code sync network request failed")
            return@withLock RedeemSyncResult.Failure(
                fallback = loadOfflineSnapshot(),
                errorCode = if (err is BodyTooLargeException) ERROR_RESPONSE_TOO_LARGE else ERROR_NETWORK,
            )
        }

        val parsed = parseCatalogJson(bodyBytes.toString(Charsets.UTF_8))
        if (parsed == null || parsed.codes.isEmpty()) {
            Timber.w("Redeem code sync rejected invalid or empty schema payload")
            return@withLock RedeemSyncResult.Failure(
                fallback = loadOfflineSnapshot(),
                errorCode = ERROR_INVALID_SCHEMA,
            )
        }

        val nowMs = clockMillis()
        val fetchedIso = formatUtc8Iso(nowMs)
        val snapshot = synchronized(ioLock) {
            val cachePayload = RedeemCacheFile(
                schemaVersion = CACHE_SCHEMA_VERSION,
                sourceUrl = REDEEM_CODES_API_URL,
                author = parsed.author,
                fetchedAt = fetchedIso,
                fetchedAtEpochMs = nowMs,
                codes = parsed.codes,
            )
            writeJsonAtomicallyLocked(cacheFile, JSON.encodeToString(cachePayload))
            val catalog = RedeemCatalogSnapshot(
                author = parsed.author,
                codes = parsed.codes,
                source = RedeemCatalogSource.REMOTE,
                fetchedAt = fetchedIso,
                fetchedAtEpochMs = nowMs,
            )
            val history = readHistoryLocked()
            publishLocked(buildUiSnapshotLocked(catalog, history))
        }
        val activeCount = snapshot.activeCatalogEntries(nowMs).size
        val expiredCount = snapshot.expiredCatalogCount(nowMs)
        RedeemSyncResult.Success(
            snapshot = snapshot,
            activeCount = activeCount,
            expiredFilteredCount = expiredCount,
        )
    }

    /**
     * 在 `PetitRedeemCodes` 启动前构建单轮注入参数：
     * - [allowNetworkSync] 为 false 时绝对不联网，仅读缓存 -> 内置兜底；
     * - [allowNetworkSync] 为 true 时先尝试按需同步，失败时优雅降级至缓存 -> 内置兜底，绝不阻断任务执行；
     * - 自动按 UTC+8 过滤已过期兑换码，并附带所选哈希账号桶已终态记录的 `skipCodesCsv`。
     */
    suspend fun resolveInjectionForRun(
        allowNetworkSync: Boolean,
        extraCustomCsv: String = "",
        selectedAccountHash: String = DEFAULT_ACCOUNT_HASH,
    ): RedeemCodeRunInjection {
        val snap = if (allowNetworkSync) {
            when (val res = syncOnlineCodes()) {
                is RedeemSyncResult.Success -> res.snapshot
                is RedeemSyncResult.Failure -> res.fallback
            }
        } else {
            loadOfflineSnapshot()
        }
        val nowMs = clockMillis()
        val bucketKey = resolveEffectiveAccountHash(selectedAccountHash, snap)
        val activeEntries = snap.activeCatalogEntries(nowMs)
        val expiredCount = snap.expiredCatalogCount(nowMs)
        val skipCodes = snap.recordsFor(bucketKey).keys.sorted()
        return RedeemCodeRunInjection(
            onlineCodesCsv = activeEntries.joinToString(",") { it.code },
            customCodesCsv = extraCustomCsv.trim(),
            skipCodesCsv = skipCodes.joinToString(","),
            activeAccountHash = bucketKey,
            source = snap.catalog.source,
            activeCount = activeEntries.size,
            expiredFilteredCount = expiredCount,
        )
    }

    /** 登记一个经哈希校验的账号桶（如运行期由 C++ 识别出的 `acct_<16hex>`），绝不接受裸 UID。 */
    fun registerAccountHash(accountHash: String): RedeemSyncUiSnapshot = synchronized(ioLock) {
        val safeKey = sanitizeAccountHash(accountHash)
        val nowMs = clockMillis()
        val history = readHistoryLocked()
        val buckets = history.buckets.toMutableMap()
        val existing = buckets[safeKey] ?: RedeemAccountBucketFile()
        buckets[safeKey] = existing.copy(lastSeenAtEpochMs = nowMs)
        val updated = history.copy(
            activeAccountHash = if (safeKey != DEFAULT_ACCOUNT_HASH) safeKey else history.activeAccountHash,
            buckets = buckets,
        )
        writeJsonAtomicallyLocked(historyFile, JSON.encodeToString(updated))
        val catalog = readCachedCatalogLocked() ?: readBundledCatalogLocked()
        publishLocked(buildUiSnapshotLocked(catalog, updated))
    }

    /** 按哈希账号桶写入单条兑换码终态（`REDEEMED` / `INVALID`），原子落盘。 */
    fun recordCodeOutcome(
        accountHash: String,
        code: String,
        outcome: RedeemCodeOutcome,
    ): RedeemSyncUiSnapshot = synchronized(ioLock) {
        val cleanCode = normalizeCodeOrNull(code) ?: return@synchronized loadOfflineSnapshot()
        val safeKey = sanitizeAccountHash(accountHash)
        val nowMs = clockMillis()
        val history = readHistoryLocked()
        val buckets = history.buckets.toMutableMap()
        val bucket = buckets[safeKey] ?: RedeemAccountBucketFile()
        val nextRecords = bucket.records.toMutableMap()
        nextRecords[cleanCode.uppercase(Locale.ROOT)] = RedeemCodeRecord(
            status = when (outcome) {
                RedeemCodeOutcome.REDEEMED -> RedeemCodeRecord.OUTCOME_REDEEMED
                RedeemCodeOutcome.INVALID -> RedeemCodeRecord.OUTCOME_INVALID
            },
            updatedAtEpochMs = nowMs,
        )
        buckets[safeKey] = bucket.copy(
            lastSeenAtEpochMs = nowMs,
            records = nextRecords,
        )
        val updated = history.copy(
            activeAccountHash = if (safeKey != DEFAULT_ACCOUNT_HASH) safeKey else history.activeAccountHash,
            buckets = buckets,
        )
        writeJsonAtomicallyLocked(historyFile, JSON.encodeToString(updated))
        val catalog = readCachedCatalogLocked() ?: readBundledCatalogLocked()
        publishLocked(buildUiSnapshotLocked(catalog, updated))
    }

    /** 清除某哈希账号桶内单条码的状态标记，允许下次重新提交。 */
    fun clearCodeRecord(accountHash: String, code: String): RedeemSyncUiSnapshot = synchronized(ioLock) {
        val keyUpper = code.trim().uppercase(Locale.ROOT)
        if (keyUpper.isEmpty()) return@synchronized loadOfflineSnapshot()
        val safeKey = sanitizeAccountHash(accountHash)
        val history = readHistoryLocked()
        val bucket = history.buckets[safeKey] ?: return@synchronized loadOfflineSnapshot()
        if (keyUpper !in bucket.records) return@synchronized loadOfflineSnapshot()
        val buckets = history.buckets.toMutableMap()
        buckets[safeKey] = bucket.copy(records = bucket.records - keyUpper)
        val updated = history.copy(buckets = buckets)
        writeJsonAtomicallyLocked(historyFile, JSON.encodeToString(updated))
        val catalog = readCachedCatalogLocked() ?: readBundledCatalogLocked()
        publishLocked(buildUiSnapshotLocked(catalog, updated))
    }

    /** 清空指定哈希账号桶的全部已兑记录。 */
    fun clearAccountRecords(accountHash: String): RedeemSyncUiSnapshot = synchronized(ioLock) {
        val safeKey = sanitizeAccountHash(accountHash)
        val history = readHistoryLocked()
        val bucket = history.buckets[safeKey] ?: return@synchronized loadOfflineSnapshot()
        if (bucket.records.isEmpty()) return@synchronized loadOfflineSnapshot()
        val buckets = history.buckets.toMutableMap()
        buckets[safeKey] = bucket.copy(records = emptyMap())
        val updated = history.copy(buckets = buckets)
        writeJsonAtomicallyLocked(historyFile, JSON.encodeToString(updated))
        val catalog = readCachedCatalogLocked() ?: readBundledCatalogLocked()
        publishLocked(buildUiSnapshotLocked(catalog, updated))
    }

    /** 消费 C++ 侧发出的 `@@PETIT:METRIC@@` 兑换码事件；非本任务事件直接忽略。 */
    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.task != METRIC_TASK_REDEEM_CODES) return
        val phase = payload.phase ?: return
        val safeAccount = sanitizeAccountHash(payload.extras["account_hash"])
        when (phase) {
            METRIC_PHASE_ACCOUNT -> {
                if (safeAccount != DEFAULT_ACCOUNT_HASH) {
                    runCatching { registerAccountHash(safeAccount) }
                        .onFailure { Timber.w(it, "Failed to register hashed redeem account bucket") }
                }
            }

            METRIC_PHASE_OUTCOME -> {
                val code = payload.extras["code"]?.trim().orEmpty()
                val outcome = when (payload.extras["outcome"]?.trim()?.lowercase(Locale.ROOT)) {
                    RedeemCodeRecord.OUTCOME_REDEEMED -> RedeemCodeOutcome.REDEEMED
                    RedeemCodeRecord.OUTCOME_INVALID -> RedeemCodeOutcome.INVALID
                    else -> null
                } ?: return
                if (code.isNotEmpty()) {
                    runCatching { recordCodeOutcome(safeAccount, code, outcome) }
                        .onFailure { Timber.w(it, "Failed to record redeem code outcome") }
                }
            }
        }
    }

    private suspend fun fetchRemotePayload(url: String): ByteArray {
        val request = Request.Builder()
            .url(url)
            .get()
            .header("Accept", "application/json")
            .header("User-Agent", USER_AGENT)
            .build()
        val call = shortTimeoutClient.newCall(request)
        return suspendCancellableCoroutine { cont ->
            cont.invokeOnCancellation { call.cancel() }
            call.enqueue(object : Callback {
                override fun onFailure(call: Call, e: IOException) {
                    if (cont.isActive) cont.resumeWithException(e)
                }

                override fun onResponse(call: Call, response: Response) {
                    response.use { resp ->
                        if (!resp.isSuccessful || resp.code != 200) {
                            if (cont.isActive) {
                                cont.resumeWithException(IOException("HTTP ${resp.code}"))
                            }
                            return
                        }
                        val body = resp.body
                        val contentLen = body.contentLength()
                        if (contentLen > MAX_RESPONSE_BYTES) {
                            if (cont.isActive) cont.resumeWithException(BodyTooLargeException())
                            return
                        }
                        try {
                            val bytes = readBoundedBytes(body.byteStream(), MAX_RESPONSE_BYTES)
                            if (cont.isActive) cont.resume(bytes)
                        } catch (t: Throwable) {
                            if (cont.isActive) cont.resumeWithException(t)
                        }
                    }
                }
            })
        }
    }

    private fun readBoundedBytes(stream: java.io.InputStream, maxBytes: Int): ByteArray {
        val out = ByteArrayOutputStream()
        val buf = ByteArray(8192)
        var total = 0
        while (true) {
            val read = stream.read(buf)
            if (read < 0) break
            total += read
            if (total > maxBytes) throw BodyTooLargeException()
            out.write(buf, 0, read)
        }
        return out.toByteArray()
    }

    private fun readCachedCatalogLocked(): RedeemCatalogSnapshot? {
        return when (
            val read = AtomicFileStore.readText(
                primaryFile = cacheFile,
                nowEpochMs = clockMillis(),
                decoder = ::decodeCachedCatalogStrict,
            )
        ) {
            is AtomicReadResult.Loaded -> read.value
            is AtomicReadResult.RecoveredFromBackup -> read.value
            AtomicReadResult.NotFound, is AtomicReadResult.Corrupted -> null
        }
    }

    private fun decodeCachedCatalogStrict(raw: String): RedeemCatalogSnapshot {
        val parsedFile = runCatching { JSON.decodeFromString<RedeemCacheFile>(raw) }.getOrNull()
        if (parsedFile != null && parsedFile.codes.isNotEmpty()) {
            val validEntries = sanitizeEntries(parsedFile.codes)
            if (validEntries.isNotEmpty()) {
                return RedeemCatalogSnapshot(
                    author = parsedFile.author.trim(),
                    codes = validEntries,
                    source = RedeemCatalogSource.CACHE,
                    fetchedAt = parsedFile.fetchedAt.trim().takeIf(String::isNotEmpty),
                    fetchedAtEpochMs = parsedFile.fetchedAtEpochMs.takeIf { it > 0L },
                )
            }
        }
        val legacy = parseCatalogJson(raw)
        if (legacy != null && legacy.codes.isNotEmpty()) {
            return RedeemCatalogSnapshot(
                author = legacy.author,
                codes = legacy.codes,
                source = RedeemCatalogSource.CACHE,
                fetchedAt = legacy.updatedAt,
                fetchedAtEpochMs = null,
            )
        }
        throw IllegalArgumentException("Invalid or empty redeem cache JSON")
    }

    private fun readBundledCatalogLocked(): RedeemCatalogSnapshot {
        val file = bundledCodesFileProvider()
        if (file == null || !file.isFile) {
            return RedeemCatalogSnapshot(source = RedeemCatalogSource.BUNDLED)
        }
        val raw = runCatching { file.readText(Charsets.UTF_8) }.getOrNull() ?: return RedeemCatalogSnapshot(
            source = RedeemCatalogSource.BUNDLED,
        )
        val parsed = parseCatalogJson(raw) ?: return RedeemCatalogSnapshot(source = RedeemCatalogSource.BUNDLED)
        return RedeemCatalogSnapshot(
            author = parsed.author,
            codes = parsed.codes,
            source = RedeemCatalogSource.BUNDLED,
            fetchedAt = parsed.updatedAt,
            fetchedAtEpochMs = null,
        )
    }

    private fun readHistoryLocked(): RedeemAccountHistoryFile {
        val parsed = when (
            val read = AtomicFileStore.readText(
                primaryFile = historyFile,
                nowEpochMs = clockMillis(),
                decoder = { raw -> JSON.decodeFromString<RedeemAccountHistoryFile>(raw) },
            )
        ) {
            is AtomicReadResult.Loaded -> read.value
            is AtomicReadResult.RecoveredFromBackup -> read.value
            AtomicReadResult.NotFound, is AtomicReadResult.Corrupted -> return RedeemAccountHistoryFile()
        }
        // 严格二次净化键名，拒绝任何历史或手动篡改的明文裸 UID 桶键。
        val sanitizedBuckets = LinkedHashMap<String, RedeemAccountBucketFile>()
        for ((rawKey, bucket) in parsed.buckets) {
            val safeKey = sanitizeAccountHash(rawKey)
            val cleanRecords = LinkedHashMap<String, RedeemCodeRecord>()
            for ((codeKey, record) in bucket.records) {
                val cleanCode = normalizeCodeOrNull(codeKey) ?: continue
                if (record.outcomeOrNull() == null) continue
                cleanRecords[cleanCode.uppercase(Locale.ROOT)] = record
            }
            val merged = sanitizedBuckets[safeKey]
            sanitizedBuckets[safeKey] = if (merged == null) {
                bucket.copy(records = cleanRecords)
            } else {
                RedeemAccountBucketFile(
                    lastSeenAtEpochMs = maxOf(merged.lastSeenAtEpochMs, bucket.lastSeenAtEpochMs),
                    records = merged.records + cleanRecords,
                )
            }
        }
        return RedeemAccountHistoryFile(
            schemaVersion = HISTORY_SCHEMA_VERSION,
            activeAccountHash = sanitizeAccountHash(parsed.activeAccountHash),
            buckets = sanitizedBuckets,
        )
    }

    private fun buildUiSnapshotLocked(
        catalog: RedeemCatalogSnapshot,
        history: RedeemAccountHistoryFile,
    ): RedeemSyncUiSnapshot {
        val known = LinkedHashSet<String>()
        known.add(DEFAULT_ACCOUNT_HASH)
        if (history.activeAccountHash != DEFAULT_ACCOUNT_HASH) {
            known.add(history.activeAccountHash)
        }
        history.buckets.keys
            .filter { it != DEFAULT_ACCOUNT_HASH }
            .sortedByDescending { history.buckets[it]?.lastSeenAtEpochMs ?: 0L }
            .forEach { known.add(it) }
        val recordsMap = history.buckets.mapValues { (_, b) -> b.records }
        return RedeemSyncUiSnapshot(
            catalog = catalog,
            activeAccountHash = history.activeAccountHash,
            knownAccountHashes = known.toList(),
            recordsByAccount = recordsMap,
            nowEpochMs = clockMillis(),
        )
    }

    private fun publishLocked(snapshot: RedeemSyncUiSnapshot): RedeemSyncUiSnapshot {
        _state.value = snapshot
        RedeemCodeSyncBus.publishIfBound(this, snapshot)
        return snapshot
    }

    private fun writeJsonAtomicallyLocked(target: File, content: String) {
        val result = AtomicFileStore.writeTextAtomic(
            target = target,
            content = content,
            maintainBackup = true,
            existingValidator = { raw -> runCatching { JSON.parseToJsonElement(raw) }.isSuccess },
        )
        if (!result.ok) {
            throw IOException(result.errorMessage ?: "Failed to write ${target.name}", result.cause)
        }
    }

    private class BodyTooLargeException : IOException("Redeem API response exceeded $MAX_RESPONSE_BYTES bytes")

    internal data class ParsedCatalogPayload(
        val author: String,
        val updatedAt: String?,
        val codes: List<RedeemCodeEntry>,
    )

    companion object {
        const val REDEEM_CODES_API_URL = "https://petiti-planet.holyfox.net/api/codes"
        const val DEFAULT_ACCOUNT_HASH = "default"
        const val METRIC_TASK_REDEEM_CODES = "redeem_codes"
        const val METRIC_PHASE_ACCOUNT = "redeem_account"
        const val METRIC_PHASE_OUTCOME = "redeem_outcome"

        const val ERROR_INVALID_URL = "invalid_url"
        const val ERROR_NETWORK = "network_error"
        const val ERROR_RESPONSE_TOO_LARGE = "response_too_large"
        const val ERROR_INVALID_SCHEMA = "invalid_schema"

        internal const val STORAGE_SUBDIR = "redeem_codes"
        internal const val CACHE_FILE_NAME = "redeem_codes_cache.json"
        internal const val HISTORY_FILE_NAME = "redeem_account_history.json"
        internal const val BUNDLED_REDEEM_REL_PATH = "resource/data/redeem_codes.json"
        internal const val MAX_RESPONSE_BYTES = 512 * 1024

        private const val CONNECT_TIMEOUT_SECONDS = 6L
        private const val READ_TIMEOUT_SECONDS = 6L
        private const val CALL_TIMEOUT_SECONDS = 8L
        private const val USER_AGENT = "PetitMeow/redeem-codes"
        private const val HASH_SALT_PREFIX = "petit-uid-v1:"

        private val LOOPBACK_HOSTS = setOf("127.0.0.1", "localhost", "::1")
        private val CODE_PATTERN = Regex("^[A-Za-z0-9_-]{4,48}$")
        private val VALID_ACCOUNT_HASH_REGEX = Regex("^(default|acct_[0-9a-f]{16})$")
        private val DIGIT_RUN_REGEX = Regex("[0-9]{6,18}")
        private val UTC_PLUS_8: ZoneOffset = ZoneOffset.ofHours(8)

        private val DATETIME_FORMATTERS: List<DateTimeFormatter> = listOf(
            DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss", Locale.ROOT),
            DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm", Locale.ROOT),
            DateTimeFormatter.ofPattern("yyyy/MM/dd HH:mm:ss", Locale.ROOT),
            DateTimeFormatter.ofPattern("yyyy/MM/dd HH:mm", Locale.ROOT),
        )
        private val DATE_FORMATTERS: List<DateTimeFormatter> = listOf(
            DateTimeFormatter.ofPattern("yyyy-MM-dd", Locale.ROOT),
            DateTimeFormatter.ofPattern("yyyy/MM/dd", Locale.ROOT),
        )

        private val JSON = Json {
            ignoreUnknownKeys = true
            isLenient = false
            prettyPrint = false
            encodeDefaults = true
        }

        /**
         * 将 6..18 位数字 UID 单向哈希为 `acct_<16位小写hex>`（与 C++ `hash_account_uid_for_storage` 逐字节对齐）。
         * 非法输入返回 null；严禁落盘或输出原始数字 UID。
         */
        fun hashAccountUid(rawText: String?): String? {
            if (rawText.isNullOrBlank()) return null
            val digits = DIGIT_RUN_REGEX.findAll(rawText)
                .map { it.value }
                .maxByOrNull { it.length }
                ?: return null
            val digest = MessageDigest.getInstance("SHA-256")
                .digest((HASH_SALT_PREFIX + digits).toByteArray(Charsets.UTF_8))
            val hex = buildString(16) {
                for (i in 0 until 8) {
                    val b = digest[i].toInt() and 0xFF
                    append(HEX_CHARS[b ushr 4])
                    append(HEX_CHARS[b and 0x0F])
                }
            }
            return "acct_$hex"
        }

        /** 强制校验账号桶键，仅放行 `default` 或 `acct_<16位小写hex>`，彻底阻断明文 UID 落盘。 */
        fun sanitizeAccountHash(raw: String?): String {
            val trimmed = raw?.trim().orEmpty()
            return if (VALID_ACCOUNT_HASH_REGEX.matches(trimmed)) trimmed else DEFAULT_ACCOUNT_HASH
        }

        /**
         * 解析生效账号哈希桶：
         * - 用户已显式选择具体 `acct_<16hex>` 桶时严格尊重；
         * - 若当前设置为 `default`、且 `default` 桶无记录、同时运行期已自动识别出非默认活跃哈希桶，
         *   则自动跟随 `snapshot.activeAccountHash`，避免次轮运行与 UI 停留在空 `default` 桶。
         */
        fun resolveEffectiveAccountHash(
            selectedAccountHash: String?,
            snapshot: RedeemSyncUiSnapshot,
        ): String {
            val sanitized = sanitizeAccountHash(selectedAccountHash)
            if (sanitized != DEFAULT_ACCOUNT_HASH) return sanitized
            val active = sanitizeAccountHash(snapshot.activeAccountHash)
            if (active != DEFAULT_ACCOUNT_HASH && snapshot.recordsFor(DEFAULT_ACCOUNT_HASH).isEmpty()) {
                return active
            }
            return DEFAULT_ACCOUNT_HASH
        }

        /** 按 UTC+8 服务器时区解析 `expires_at`；空串表示永不过期（返回 null）。 */
        fun parseExpiresAtEpochMs(raw: String?): Long? {
            val text = raw?.trim().orEmpty()
            if (text.isEmpty()) return null
            for (fmt in DATETIME_FORMATTERS) {
                try {
                    return LocalDateTime.parse(text, fmt).toInstant(UTC_PLUS_8).toEpochMilli()
                } catch (_: DateTimeParseException) {
                    // try next pattern
                }
            }
            for (fmt in DATE_FORMATTERS) {
                try {
                    return LocalDate.parse(text, fmt).atTime(23, 59, 59).toInstant(UTC_PLUS_8).toEpochMilli()
                } catch (_: DateTimeParseException) {
                    // try next pattern
                }
            }
            val isoCandidate = if (text.endsWith("Z", ignoreCase = true)) {
                text.dropLast(1) + "+00:00"
            } else {
                text
            }
            return runCatching { OffsetDateTime.parse(isoCandidate).toInstant().toEpochMilli() }.getOrNull()
                ?: runCatching { LocalDateTime.parse(isoCandidate).toInstant(UTC_PLUS_8).toEpochMilli() }.getOrNull()
        }

        /** 对齐上游 PR #346：`now > expires_at`（UTC+8）视为已过期；无过期时间永不过期。 */
        fun isCodeExpired(entry: RedeemCodeEntry, nowEpochMs: Long = System.currentTimeMillis()): Boolean {
            val expiresAtMs = parseExpiresAtEpochMs(entry.expiresAt) ?: return false
            return nowEpochMs > expiresAtMs
        }

        internal fun parseCatalogJson(rawJson: String): ParsedCatalogPayload? {
            val cleanRaw = rawJson.removePrefix("\uFEFF").trim()
            if (cleanRaw.isEmpty()) return null
            val root = runCatching { JSON.parseToJsonElement(cleanRaw) }.getOrNull() ?: return null
            var author = ""
            var updatedAt: String? = null
            val rawArray: JsonArray = when (root) {
                is JsonArray -> root
                is JsonObject -> {
                    author = root.stringField("author")
                    updatedAt = root.stringField("fetched_at").ifEmpty { root.stringField("updated_at") }
                        .takeIf(String::isNotEmpty)
                    root["codes"] as? JsonArray ?: return null
                }

                else -> return null
            }

            val parsed = ArrayList<RedeemCodeEntry>(rawArray.size)
            for (elem in rawArray) {
                when (elem) {
                    is JsonPrimitive -> {
                        if (!elem.isString) continue
                        val code = normalizeCodeOrNull(elem.contentOrNull) ?: continue
                        parsed += RedeemCodeEntry(code = code)
                    }

                    is JsonObject -> {
                        val code = normalizeCodeOrNull(elem.stringField("code")) ?: continue
                        parsed += RedeemCodeEntry(
                            code = code,
                            reward = elem.stringField("reward").take(160),
                            allRewards = elem.stringField("all_rewards").take(320),
                            expiresAt = elem.stringField("expires_at").take(64),
                        )
                    }

                    else -> continue
                }
            }
            val deduped = sanitizeEntries(parsed)
            if (deduped.isEmpty()) return null
            return ParsedCatalogPayload(author = author.take(64), updatedAt = updatedAt, codes = deduped)
        }

        private fun sanitizeEntries(entries: List<RedeemCodeEntry>): List<RedeemCodeEntry> {
            val seen = HashSet<String>()
            val out = ArrayList<RedeemCodeEntry>(entries.size)
            for (entry in entries) {
                val code = normalizeCodeOrNull(entry.code) ?: continue
                if (seen.add(code.uppercase(Locale.ROOT))) {
                    out += entry.copy(
                        code = code,
                        reward = entry.reward.trim().take(160),
                        allRewards = entry.allRewards.trim().take(320),
                        expiresAt = entry.expiresAt.trim().take(64),
                    )
                }
            }
            return out
        }

        private fun normalizeCodeOrNull(raw: String?): String? {
            val cleaned = raw?.trim().orEmpty()
            return if (cleaned.isNotEmpty() && CODE_PATTERN.matches(cleaned)) cleaned else null
        }

        private fun JsonObject.stringField(key: String): String {
            val prim = this[key] as? JsonPrimitive ?: return ""
            return if (prim.isString) prim.contentOrNull?.trim().orEmpty() else ""
        }

        private fun formatUtc8Iso(epochMs: Long): String =
            Instant.ofEpochMilli(epochMs).atOffset(UTC_PLUS_8)
                .format(DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss", Locale.ROOT))

        private val HEX_CHARS = "0123456789abcdef".toCharArray()
    }
}

/**
 * 进程级兑换码同步总线：衔接 [com.aliothmoon.maafw.runner.LiveRunMetricsBus] 与 [RedeemCodeSyncRepository]，
 * 保证运行期 `@@PETIT:METRIC@@` 终态实时落入哈希账号桶且启动阶段纯离线读盘（零静默联网）。
 */
object RedeemCodeSyncBus {
    private val lock = Any()
    @Volatile
    private var repository: RedeemCodeSyncRepository? = null

    private val _state = MutableStateFlow(RedeemSyncUiSnapshot())
    val state: StateFlow<RedeemSyncUiSnapshot> = _state.asStateFlow()

    fun initialize(repo: RedeemCodeSyncRepository) {
        synchronized(lock) {
            repository = repo
            _state.value = repo.loadOfflineSnapshot()
        }
    }

    internal fun publishIfBound(repo: RedeemCodeSyncRepository, snapshot: RedeemSyncUiSnapshot) {
        if (repository === repo) {
            _state.value = snapshot
        }
    }

    fun refreshFromRepository() {
        val repo = repository ?: return
        _state.value = repo.state.value
    }

    fun onMetric(payload: ParsedMetricPayload) {
        val repo = repository ?: return
        repo.onMetric(payload)
        _state.value = repo.state.value
    }

    /** 仅供单元测试隔离复位，严禁生产代码调用。 */
    internal fun resetForTest() {
        synchronized(lock) {
            repository = null
            _state.value = RedeemSyncUiSnapshot()
        }
    }
}
