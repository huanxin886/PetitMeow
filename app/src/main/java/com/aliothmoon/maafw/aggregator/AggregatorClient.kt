package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.aggregator.AggregatorListingParser.isSafeResourceId
import com.aliothmoon.maafw.bazaar.isValidGameUid
import com.aliothmoon.maafw.bazaar.isValidStarCode
import com.aliothmoon.maafw.bazaar.normalizeStarCode
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.PinyinSearch
import com.aliothmoon.maafw.util.ResponseTooLargeException
import com.aliothmoon.maafw.util.await
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import java.io.File
import java.io.IOException
import java.net.ConnectException
import java.net.SocketTimeoutException
import java.net.UnknownHostException
import java.time.ZonedDateTime
import java.time.format.DateTimeFormatter
import java.util.Locale
import java.util.TreeMap
import java.util.concurrent.atomic.AtomicInteger
import javax.net.ssl.SSLException
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.put
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import okio.Buffer
import timber.log.Timber

/** 聚合站底层 HTTP 请求描述（便于通过 [AggregatorHttpTransport] 隔离网络与单测）。 */
data class AggregatorHttpRequest(
    val method: String,
    val url: String,
    val query: Map<String, String> = emptyMap(),
    val headers: Map<String, String> = emptyMap(),
    val jsonBody: String? = null,
    val maxBytes: Int = AggregatorClient.MAX_RESPONSE_BYTES,
)

/** 聚合站底层 HTTP 响应结果。 */
data class AggregatorHttpResponse(
    val statusCode: Int,
    val bodyBytes: ByteArray = ByteArray(0),
    val headers: Map<String, String> = emptyMap(),
) {
    fun header(name: String): String? =
        headers.entries.firstOrNull { it.key.equals(name, ignoreCase = true) }?.value

    fun bodyText(): String = bodyBytes.toString(Charsets.UTF_8)

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is AggregatorHttpResponse) return false
        return statusCode == other.statusCode &&
            headers == other.headers &&
            bodyBytes.contentEquals(other.bodyBytes)
    }

    override fun hashCode(): Int {
        var result = statusCode
        result = 31 * result + bodyBytes.contentHashCode()
        result = 31 * result + headers.hashCode()
        return result
    }
}

/** 可注入的 HTTP 传输接口（默认实现委托 [HttpClientHelper] 共享连接池与系统代理）。 */
fun interface AggregatorHttpTransport {
    suspend fun execute(request: AggregatorHttpRequest): AggregatorHttpResponse
}

/**
 * 基于项目共享 [HttpClientHelper] 的默认传输实现。
 *
 * 从共享 `OkHttpClient` 衍生并禁用重定向，完整继承系统 HTTP 代理（绝不覆盖代理或使用无代理策略），
 * 并在 [MaaDispatchers.IO] 上按字节硬上限流式读取响应体，防止大包撑爆内存。
 */
class HttpClientHelperAggregatorTransport(
    httpClientHelper: HttpClientHelper,
) : AggregatorHttpTransport {

    private val client: OkHttpClient = httpClientHelper.rawClient()
        .newBuilder()
        .followRedirects(false)
        .followSslRedirects(false)
        .build()

    override suspend fun execute(request: AggregatorHttpRequest): AggregatorHttpResponse {
        val baseUrl = request.url.toHttpUrl()
        val finalUrl = if (request.query.isEmpty()) {
            baseUrl
        } else {
            baseUrl.newBuilder().apply {
                for ((k, v) in request.query) {
                    addQueryParameter(k, v)
                }
            }.build()
        }

        val builder = Request.Builder().url(finalUrl)
        for ((k, v) in request.headers) {
            if (!k.equals("Accept-Encoding", ignoreCase = true) &&
                !k.equals(HttpClientHelper.CONTENT_TYPE, ignoreCase = true)
            ) {
                builder.header(k, v)
            }
        }
        val reqBody = request.jsonBody?.toRequestBody(HttpClientHelper.JSON_MEDIA_TYPE)
        when (request.method.uppercase(Locale.ROOT)) {
            "GET" -> builder.get()
            "POST" -> builder.post(reqBody ?: "".toRequestBody(HttpClientHelper.JSON_MEDIA_TYPE))
            "DELETE" -> if (reqBody != null) builder.delete(reqBody) else builder.delete()
            else -> builder.method(request.method, reqBody)
        }
        val okRequest = builder.build()
        // 仅记录请求方法与主机名，严禁在日志输出查询参数、Token 或完整路径
        Timber.d("Aggregator HTTP %s %s", okRequest.method, okRequest.url.host)

        val response = client.newCall(okRequest).await()
        return readResponseCapped(response, request.maxBytes)
    }

    private suspend fun readResponseCapped(
        response: Response,
        maxBytes: Int,
    ): AggregatorHttpResponse = response.use { resp ->
        val headerMap = LinkedHashMap<String, String>()
        for (name in resp.headers.names()) {
            resp.headers[name]?.let { headerMap[name] = it }
        }
        if (resp.code == 304 || resp.code == 204) {
            return@use AggregatorHttpResponse(
                statusCode = resp.code,
                bodyBytes = ByteArray(0),
                headers = headerMap,
            )
        }
        val bytes = withContext(MaaDispatchers.IO) {
            val body = resp.body
            val limit = maxBytes.toLong()
            val declared = body.contentLength()
            if (declared > limit) {
                throw ResponseTooLargeException(maxBytes)
            }
            val source = body.source()
            val buffer = Buffer()
            var total = 0L
            while (true) {
                val chunk = (limit - total + 1L).coerceAtMost(8192L)
                val read = source.read(buffer, chunk)
                if (read == -1L) break
                total += read
                if (total > limit) {
                    throw ResponseTooLargeException(maxBytes)
                }
            }
            buffer.readByteArray()
        }
        AggregatorHttpResponse(
            statusCode = resp.code,
            bodyBytes = bytes,
            headers = headerMap,
        )
    }
}

@Serializable
private data class CachedRawPayload(
    val endpoint: AggregatorEndpoint,
    val cacheKey: String,
    val syncSource: AggregatorSyncSource,
    val stale: Boolean = false,
    val degradedReason: String? = null,
    val fetchedAtMs: Long,
    val expiresAtMs: Long,
    val cooldownUntilMs: Long,
    val etag: String? = null,
    val upstreamStatus: Int? = null,
    val windowKey: String = "",
    val dataJson: String,
)

private data class MemoryCacheEntry(
    val payload: CachedRawPayload,
    val fromDisk: Boolean,
)

private class BackoffTracker {
    var failures: Int = 0
    var untilMs: Long = 0L
    var lastStatus: Int = 503

    fun isActive(nowMs: Long): Boolean = untilMs > nowMs

    fun reset() {
        failures = 0
        untilMs = 0L
    }

    fun recordFailure(status: Int, retryAfterMs: Long, nowMs: Long): Long {
        if (isActive(nowMs)) {
            val candidate = nowMs + retryAfterMs.coerceAtLeast(0L)
            if (candidate > untilMs) {
                untilMs = candidate
                lastStatus = status
            }
            return (untilMs - nowMs).coerceAtLeast(0L)
        }
        val exp = 15_000L shl failures.coerceAtMost(3)
        val delay = maxOf(retryAfterMs.coerceAtLeast(0L), exp)
        failures = (failures + 1).coerceAtMost(4)
        untilMs = nowMs + delay
        lastStatus = status
        return delay
    }
}

private data class NormalizedFetch(
    val path: String,
    val endpoint: AggregatorEndpoint,
    val source: AggregatorSource,
    val query: Map<String, String>,
    val cacheKey: String,
    val page: Int,
    val limit: Int,
    val habitat: Boolean,
    val search: String,
    val ttlMs: Long,
)

private data class RawFetchOutcome(
    val payload: CachedRawPayload?,
    val error: AggregatorError? = null,
)

/**
 * 线上聚合站双源网络/缓存/多服核心客户端（1:1 对齐 PC `maapetit-aggregator` 契约）。
 *
 * 关键保护机制：
 * 1. **严格按需联网**：构造函数与静态初始化零网络、零后台定时器、零主线程磁盘 IO；
 * 2. **双源统一**：完整对接国服 11 端点 + 15 写操作，以及 Gameta 国际服 4 大区只读聚合；
 * 3. **稳定性防线**：单飞去重（Single-Flight）、8 秒冷却、16 MB 响应上限、有界并发（2 并发）、
 *    按源独立指数退避（尊重 `Retry-After`）、ETag `304` 复用、LRU 内存缓存 + [GuardedJsonStore] 原子磁盘快照过期兜底。
 */
class AggregatorClient(
    private val transport: AggregatorHttpTransport,
    private val cacheDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
    private val identityStore: AggregatorIdentityStore? = null,
    private val gametaItemNames: Map<Long, String> = emptyMap(),
    private val cnOrigin: String = CN_ORIGIN,
    private val gametaOrigin: String = GametaAdapter.GAMETA_ORIGIN,
) {
    constructor(
        httpClientHelper: HttpClientHelper,
        cacheDir: File? = null,
        clock: () -> Long = System::currentTimeMillis,
        identityStore: AggregatorIdentityStore? = null,
        gametaItemNames: Map<Long, String> = emptyMap(),
    ) : this(
        transport = HttpClientHelperAggregatorTransport(httpClientHelper),
        cacheDir = cacheDir,
        clock = clock,
        identityStore = identityStore,
        gametaItemNames = gametaItemNames,
    )

    private val stateMutex = Mutex()
    private val upstreamSemaphore = Semaphore(MAX_UPSTREAM_CONCURRENCY)
    private val activeRequests = AtomicInteger(0)

    private val memoryEntries = LinkedHashMap<String, MemoryCacheEntry>(64, 0.75f, true)
    private val inFlight = HashMap<String, Pair<Long, CompletableDeferred<RawFetchOutcome>>>()
    private val gametaRawCache = GametaRawCache()
    private val gametaRawFlights =
        HashMap<String, Triple<Long, GametaRawKind, CompletableDeferred<Result<GametaRawResult>>>>()

    private val cnBackoff = BackoffTracker()
    private val gametaBackoff = BackoffTracker()

    private var flightSeq: Long = 0L
    private var globalGeneration: Long = 0L
    private val endpointGenerations = HashMap<AggregatorEndpoint, Long>()
    private var totalUpstreamRequests: Long = 0L
    private var totalCacheHits: Long = 0L
    private var totalNotModifiedHits: Long = 0L
    private var diskEntriesCount: Int = 0
    private var snapshotLoaded: Boolean = false

    private val snapshotStore: GuardedJsonStore<List<CachedRawPayload>>? = cacheDir?.let { dir ->
        val snapshotFile = File(dir, SNAPSHOT_FILE_NAME)
        GuardedJsonStore(
            storeName = "AggregatorCacheSnapshot",
            fileProvider = { snapshotFile },
            decoder = { raw -> AppJson.Lenient.decodeFromString<List<CachedRawPayload>>(raw) },
            encoder = { list -> AppJson.DefaultEncoded.encodeToString(list) },
            clock = clock,
            maintainBackup = true,
            onWarn = { err, msg -> Timber.w(err, "%s", msg) },
            onError = { err, msg -> Timber.e(err, "%s", msg) },
        )
    }

    /** 拉取 5 大频道列表页（支持 CN 与 Gameta 4 服，自动处理缓存、单飞、冷却与过期兜底）。 */
    suspend fun fetchFeed(query: AggregatorFeedQuery): AggregatorFeedResult {
        val normalized = normalizeFeedQuery(query)
            .getOrElse { err ->
                return AggregatorFeedResult(
                    channel = query.channel,
                    source = query.source,
                    error = extractError(err),
                )
            }
        val outcome = fetchNormalized(normalized, query.forceRefresh)
        val payload = outcome.payload
        if (payload == null) {
            return AggregatorFeedResult(
                channel = query.channel,
                source = query.source,
                page = normalized.page,
                limit = normalized.limit,
                error = outcome.error ?: AggregatorError(
                    code = AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
                    message = "Aggregator upstream unavailable",
                ),
            )
        }
        return buildFeedResult(query, normalized, payload)
    }

    /** 反查指定格连商品的卖家星码分页列表（CN 走 `/star-codes`，Gameta 走目录+单品卖家查询）。 */
    suspend fun fetchShopSellers(
        itemName: String,
        offset: Int = 0,
        limit: Int = 20,
        source: AggregatorSource = AggregatorSource.CN,
        forceRefresh: Boolean = false,
    ): ShopSellerPageResult {
        val cleanName = boundText(itemName, 64)
        if (cleanName.isEmpty() || offset < 0 || offset >= MAX_PAGE * DEFAULT_MAX_LIMIT) {
            return ShopSellerPageResult(
                itemName = cleanName,
                error = AggregatorError(AggregatorErrorCode.INVALID_REQUEST, "Invalid seller lookup"),
            )
        }
        val safeLimit = limit.coerceIn(1, DEFAULT_MAX_LIMIT)
        if (source.isGameta) {
            val feed = fetchFeed(
                AggregatorFeedQuery(
                    channel = AggregatorChannel.SHOP,
                    source = source,
                    page = 1,
                    limit = 1000,
                    search = cleanName,
                    forceRefresh = forceRefresh,
                ),
            )
            if (feed.error != null) {
                return ShopSellerPageResult(itemName = cleanName, error = feed.error)
            }
            val openSellers = feed.items.filter { it.isStillOpen && it.starCode.isNotBlank() }
            val sliced = if (offset >= openSellers.size) {
                emptyList()
            } else {
                openSellers.subList(offset, (offset + safeLimit).coerceAtMost(openSellers.size))
            }
            val next = offset + sliced.size
            return ShopSellerPageResult(
                itemName = cleanName,
                sellers = sliced,
                offset = offset,
                total = openSellers.size,
                nextOffset = if (sliced.isNotEmpty() && next < openSellers.size) next else null,
            )
        }

        val queryMap = TreeMap<String, String>().apply {
            put("limit", safeLimit.toString())
            put("name", cleanName)
            put("offset", offset.toString())
        }
        val key = "${AggregatorEndpoint.SHOP_ITEMS.wireId}:${encodeQueryMap(queryMap)}"
        val normalized = NormalizedFetch(
            path = "/api/shop/shop/items/star-codes",
            endpoint = AggregatorEndpoint.SHOP_ITEMS,
            source = AggregatorSource.CN,
            query = queryMap,
            cacheKey = key,
            page = 1,
            limit = safeLimit,
            habitat = false,
            search = "",
            ttlMs = AggregatorEndpoint.SHOP_ITEMS.defaultTtlMs,
        )
        val outcome = fetchNormalized(normalized, forceRefresh)
        val payload = outcome.payload ?: return ShopSellerPageResult(
            itemName = cleanName,
            error = outcome.error,
        )
        val obj = parseJsonObject(payload.dataJson) ?: return ShopSellerPageResult(
            itemName = cleanName,
            error = AggregatorError(AggregatorErrorCode.PARSE_ERROR, "Malformed seller page payload"),
        )
        val codesArr = obj["codes"] as? JsonArray ?: JsonArray(emptyList())
        val sellers = codesArr.mapNotNull { el ->
            (el as? JsonObject)?.let { AggregatorListingParser.parseListingItem(AggregatorChannel.SHOP, it) }
        }
        val total = obj.numInt("total") ?: sellers.size
        val next = offset + sellers.size
        return ShopSellerPageResult(
            itemName = obj.str("item_name").ifEmpty { cleanName },
            sellers = sellers,
            offset = obj.numInt("offset") ?: offset,
            total = total,
            nextOffset = if (sellers.isNotEmpty() && next < total) next else null,
        )
    }

    /** 获取格连商店近期热搜词与热门复制排行（端点 `/api/shop/shop/items/hot`）。 */
    suspend fun fetchShopHot(
        days: Int = 7,
        limit: Int = 10,
        source: AggregatorSource = AggregatorSource.CN,
        forceRefresh: Boolean = false,
    ): ShopHotResult {
        if (source.isGameta) {
            return ShopHotResult(fromCache = true)
        }
        val safeDays = days.coerceIn(1, 30)
        val safeLimit = limit.coerceIn(1, 20)
        val queryMap = TreeMap<String, String>().apply {
            put("days", safeDays.toString())
            put("limit", safeLimit.toString())
        }
        val normalized = NormalizedFetch(
            path = AggregatorEndpoint.SHOP_HOT.cnPath,
            endpoint = AggregatorEndpoint.SHOP_HOT,
            source = source,
            query = queryMap,
            cacheKey = "${AggregatorEndpoint.SHOP_HOT.wireId}:${encodeQueryMap(queryMap)}",
            page = 1,
            limit = safeLimit,
            habitat = false,
            search = "",
            ttlMs = AggregatorEndpoint.SHOP_HOT.defaultTtlMs,
        )
        val outcome = fetchNormalized(normalized, forceRefresh)
        val payload = outcome.payload ?: return ShopHotResult(error = outcome.error)
        val obj = parseJsonObject(payload.dataJson) ?: return ShopHotResult(
            fromCache = isCacheSource(payload.syncSource),
        )
        val searched = (obj["searched"] as? JsonArray)?.mapNotNull { el ->
            val rec = el as? JsonObject ?: return@mapNotNull null
            val kw = rec.str("keyword")
            if (kw.isEmpty()) null else ShopHotKeyword(kw, (rec.numInt("count") ?: 0).coerceAtLeast(0))
        }.orEmpty()
        val copied = (obj["copied"] as? JsonArray)?.mapNotNull { el ->
            val rec = el as? JsonObject ?: return@mapNotNull null
            val itemName = rec.str("itemName").ifEmpty { rec.str("item_name") }
            val code = rec.str("starCode").ifEmpty { rec.str("star_code") }
            if (itemName.isEmpty()) null else ShopHotCopied(itemName, code, (rec.numInt("count") ?: 0).coerceAtLeast(0))
        }.orEmpty()
        return ShopHotResult(
            searched = searched,
            copied = copied,
            fromCache = isCacheSource(payload.syncSource),
        )
    }

    /** 搜索官方商品词库规范名（CN 走 `/api/shop/item-catalog/search`，Gameta 走本地 ID 映射表）。 */
    suspend fun searchShopItemCatalog(
        keyword: String,
        limit: Int = 8,
        source: AggregatorSource = AggregatorSource.CN,
    ): List<ShopCatalogSearchHit> {
        val clean = boundText(keyword, 64)
        if (clean.isEmpty()) return emptyList()
        val safeLimit = limit.coerceIn(1, 20)
        if (source.isGameta) {
            return GametaAdapter.searchItemCatalog(clean, safeLimit, gametaItemNames)
        }
        val queryMap = TreeMap<String, String>().apply {
            put("limit", safeLimit.toString())
            put("q", clean)
        }
        val normalized = NormalizedFetch(
            path = AggregatorEndpoint.SHOP_ITEM_CATALOG.cnPath,
            endpoint = AggregatorEndpoint.SHOP_ITEM_CATALOG,
            source = source,
            query = queryMap,
            cacheKey = "${AggregatorEndpoint.SHOP_ITEM_CATALOG.wireId}:${encodeQueryMap(queryMap)}",
            page = 1,
            limit = safeLimit,
            habitat = false,
            search = clean.lowercase(Locale.ROOT),
            ttlMs = AggregatorEndpoint.SHOP_ITEM_CATALOG.defaultTtlMs,
        )
        val outcome = fetchNormalized(normalized, forceRefresh = false)
        val payload = outcome.payload ?: return emptyList()
        val obj = parseJsonObject(payload.dataJson) ?: return emptyList()
        val items = obj["items"] as? JsonArray ?: return emptyList()
        return items.mapNotNull { el ->
            val rec = el as? JsonObject ?: return@mapNotNull null
            val name = rec.str("itemName").ifEmpty { rec.str("item_name") }
            if (name.isEmpty()) null else ShopCatalogSearchHit(
                id = rec.idString("id"),
                itemName = name,
                usageCount = (rec.numInt("usageCount") ?: rec.numInt("usage_count") ?: 0).coerceAtLeast(0),
            )
        }
    }

    /** 获取今日菜价允许的作物预设列表（端点 `/api/admin/vegetable-preset/public` 或 Gameta 市场反推）。 */
    suspend fun fetchVegetablePreset(
        source: AggregatorSource = AggregatorSource.CN,
        forceRefresh: Boolean = false,
    ): VegetablePresetResult {
        val prefix = if (source == AggregatorSource.CN) "" else "${source.wireId}:"
        val normalized = NormalizedFetch(
            path = AggregatorEndpoint.VEGETABLE_PRESET.cnPath,
            endpoint = AggregatorEndpoint.VEGETABLE_PRESET,
            source = source,
            query = emptyMap(),
            cacheKey = "$prefix${AggregatorEndpoint.VEGETABLE_PRESET.wireId}:{}",
            page = 1,
            limit = 24,
            habitat = false,
            search = "",
            ttlMs = AggregatorEndpoint.VEGETABLE_PRESET.defaultTtlMs,
        )
        val outcome = fetchNormalized(normalized, forceRefresh)
        val payload = outcome.payload ?: return VegetablePresetResult(error = outcome.error)
        val obj = parseJsonObject(payload.dataJson) ?: return VegetablePresetResult(
            fromCache = isCacheSource(payload.syncSource),
        )
        val crops = (obj["crops"] as? JsonArray)?.mapNotNull { el ->
            (el as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty)
        }.orEmpty()
        val locked = (obj["locked"] as? JsonPrimitive)?.booleanOrNull == true
        return VegetablePresetResult(
            crops = crops.ifEmpty { AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS },
            locked = locked,
            fromCache = isCacheSource(payload.syncSource),
        )
    }

    /** 导出今日菜价汇总文本（端点 `/api/tickets/vegetable-prices/export` 或 Gameta 文本格式化）。 */
    suspend fun fetchVegetableExport(
        crop: String = "",
        search: String = "",
        source: AggregatorSource = AggregatorSource.CN,
        forceRefresh: Boolean = false,
    ): VegetableExportResult {
        val queryMap = TreeMap<String, String>()
        val cleanCrop = boundText(crop, 32)
        val cleanSearch = boundText(search, 64)
        if (cleanCrop.isNotEmpty()) queryMap["crop"] = cleanCrop
        if (source.isGameta && cleanSearch.isNotEmpty()) queryMap["search"] = cleanSearch
        val prefix = if (source == AggregatorSource.CN) "" else "${source.wireId}:"
        val normalized = NormalizedFetch(
            path = AggregatorEndpoint.VEGETABLE_EXPORT.cnPath,
            endpoint = AggregatorEndpoint.VEGETABLE_EXPORT,
            source = source,
            query = queryMap,
            cacheKey = "$prefix${AggregatorEndpoint.VEGETABLE_EXPORT.wireId}:${encodeQueryMap(queryMap)}",
            page = 1,
            limit = 30,
            habitat = false,
            search = cleanSearch.lowercase(Locale.ROOT),
            ttlMs = AggregatorEndpoint.VEGETABLE_EXPORT.defaultTtlMs,
        )
        val outcome = fetchNormalized(normalized, forceRefresh)
        val payload = outcome.payload ?: return VegetableExportResult(error = outcome.error)
        val obj = parseJsonObject(payload.dataJson)
        return VegetableExportResult(
            text = obj?.str("text").orEmpty(),
            fromCache = isCacheSource(payload.syncSource),
        )
    }

    /** 查询指定求购单的响应报价列表（携带发布者 ownerToken，永不缓存或落盘）。 */
    suspend fun fetchWantedOffers(
        wantedId: String,
        ownerToken: String,
        source: AggregatorSource = AggregatorSource.CN,
    ): Result<List<JsonObject>> {
        if (source.isGameta) return Result.success(emptyList())
        val cleanId = wantedId.trim()
        val cleanToken = ownerToken.trim()
        if (!isSafeResourceId(cleanId) || cleanToken.isEmpty() || cleanToken.length > MAX_TOKEN_LENGTH) {
            return Result.failure(IllegalArgumentException("Invalid wanted offer query"))
        }
        return upstreamSemaphore.withPermit {
            stateMutex.withLock { totalUpstreamRequests += 1L }
            try {
                val resp = transport.execute(
                    AggregatorHttpRequest(
                        method = "GET",
                        url = "$cnOrigin/api/shop/wanted/items/$cleanId/offers",
                        query = mapOf("ownerToken" to cleanToken),
                    ),
                )
                if (resp.statusCode !in 200..299) {
                    return@withPermit Result.failure(IOException("Aggregator upstream unavailable (${resp.statusCode})"))
                }
                val parsed = parseJsonElement(resp.bodyText())
                    ?: return@withPermit Result.failure(IOException("Invalid JSON response"))
                val data = normalizeCnBody(AggregatorEndpoint.WANTED_OFFERS, parsed)
                    .getOrElse { return@withPermit Result.failure(IOException(it.message)) }
                val offers = ((data as? JsonObject)?.get("offers") as? JsonArray)
                    ?.mapNotNull { it as? JsonObject }
                    .orEmpty()
                Result.success(offers)
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                Result.failure(IOException(classifyTransportError(e).message))
            }
        }
    }

    /**
     * 查询本机持有的发布记录（端点 `POST /api/my-posts`）。
     * 严格不缓存、不落盘、不计入全局退避；无任何 Token 时零联网直接返回空列表。
     */
    suspend fun fetchMyPosts(
        ownerTokens: Map<AggregatorChannel, Map<String, String>>,
        source: AggregatorSource = AggregatorSource.CN,
    ): Result<List<AggregatorMyPost>> {
        if (source.isGameta) return Result.success(emptyList())
        val groups = buildMyPostsTokenGroups(ownerTokens)
        if (groups.values.all { it.isEmpty() }) {
            return Result.success(emptyList())
        }
        val body = buildJsonObject {
            put(
                "tokens",
                buildJsonObject {
                    for ((groupName, tokens) in groups) {
                        put(
                            groupName,
                            buildJsonArray {
                                for (t in tokens) add(JsonPrimitive(t))
                            },
                        )
                    }
                },
            )
        }.toString()

        return upstreamSemaphore.withPermit {
            stateMutex.withLock { totalUpstreamRequests += 1L }
            try {
                val resp = transport.execute(
                    AggregatorHttpRequest(
                        method = "POST",
                        url = "$cnOrigin${AggregatorEndpoint.MY_POSTS.cnPath}",
                        jsonBody = body,
                    ),
                )
                if (resp.statusCode !in 200..299) {
                    return@withPermit Result.failure(IOException("Aggregator upstream unavailable (${resp.statusCode})"))
                }
                val parsed = parseJsonElement(resp.bodyText())
                    ?: return@withPermit Result.failure(IOException("Invalid JSON response"))
                val data = normalizeCnBody(AggregatorEndpoint.MY_POSTS, parsed)
                    .getOrElse { return@withPermit Result.failure(IOException(it.message)) }
                val items = (data as? JsonObject)?.get("items") as? JsonArray
                Result.success(AggregatorListingParser.parseMyPosts(items, ownerTokens))
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                Result.failure(IOException(classifyTransportError(e).message))
            }
        }
    }

    /** 批量发布格连商店在售商品（需用户显式触发，绝不静默调用）。 */
    suspend fun publishShopItems(
        identity: AggregatorPublishIdentity,
        itemNames: List<String>,
        clientToken: String,
    ): AggregatorMutationResult {
        val star = validateStarCode(identity.starCode)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Invalid star code")
        val uid = validateOptionalUid(identity.authorUid)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Invalid game UID")
        val authorName = validateOptionalText(identity.authorName, 15)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Author name out of bounds")
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Client token required")
        val cleanNames = LinkedHashSet<String>()
        for (raw in itemNames) {
            val clean = raw.trim()
            if (clean.isEmpty() || clean.codePointCount(0, clean.length) > 15) {
                return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Item name out of bounds")
            }
            cleanNames.add(clean)
        }
        if (cleanNames.isEmpty() || cleanNames.size > 50) {
            return invalidMutation(AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH, "Batch must contain 1 to 50 items")
        }
        val body = buildJsonObject {
            put("starCode", star)
            put("authorName", authorName)
            put("authorUid", uid)
            put("itemNames", buildJsonArray { cleanNames.forEach { add(JsonPrimitive(it)) } })
            put("authorClientToken", token)
        }
        return executeMutation(
            action = AggregatorMutationAction.CREATE_SHOP_ITEMS_BATCH,
            method = "POST",
            path = "/api/shop/shop/items/batch",
            body = body,
            invalidate = listOf(AggregatorEndpoint.SHOP_ITEMS),
            allowOwnerToken = true,
            ownerChannel = AggregatorChannel.SHOP,
        )
    }

    /** 发布单条今日菜价。 */
    suspend fun publishVegetablePrice(
        input: VegetablePricePublishInput,
        clientToken: String,
    ): AggregatorMutationResult {
        val star = validateStarCode(input.starCode)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_VEGETABLE_PRICE, "Invalid star code")
        val uid = validateOptionalUid(input.gameUid)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_VEGETABLE_PRICE, "Invalid game UID")
        val authorName = validateOptionalText(input.authorName, 15)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_VEGETABLE_PRICE, "Author name out of bounds")
        val crop = input.cropName.trim()
        if (crop.isEmpty() || crop.codePointCount(0, crop.length) > 32 ||
            !AggregatorDataCatalog.isValidCropPrice(crop, input.price.toDouble())
        ) {
            return invalidMutation(AggregatorMutationAction.CREATE_VEGETABLE_PRICE, "Crop price out of range")
        }
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_VEGETABLE_PRICE, "Client token required")
        val title = AggregatorDataCatalog.buildVegetableTitle(crop, input.price)
        val content = AggregatorDataCatalog.buildVegetableContent(star, uid, input.note)
        val body = buildJsonObject {
            put("type", "vegetable_price")
            put("title", title)
            put("content", content)
            put("authorName", authorName)
            put("starCode", star)
            put("gameUid", uid)
            put(
                "additionalData",
                buildJsonObject {
                    put("cropName", crop)
                    put("price", input.price)
                    put("unit", AggregatorDataCatalog.CURRENCY_UNIT)
                },
            )
            put("authorClientToken", token)
        }
        return executeMutation(
            action = AggregatorMutationAction.CREATE_VEGETABLE_PRICE,
            method = "POST",
            path = "/api/tickets",
            body = body,
            invalidate = listOf(AggregatorEndpoint.VEGETABLE_PRICES, AggregatorEndpoint.VEGETABLE_EXPORT),
            allowOwnerToken = true,
            ownerChannel = AggregatorChannel.VEGETABLE_PRICE,
        )
    }

    /** 批量发布特色花卉。 */
    suspend fun publishFeaturedFlowers(
        items: List<FeaturedFlowerPublishInput>,
    ): AggregatorMutationResult {
        if (items.isEmpty() || items.size > 50) {
            return invalidMutation(AggregatorMutationAction.CREATE_FEATURED_FLOWERS, "Batch must contain 1 to 50 items")
        }
        val arr = buildJsonArray {
            for (item in items) {
                val flower = item.flower.trim()
                val star = validateStarCode(item.starCode)
                    ?: return invalidMutation(AggregatorMutationAction.CREATE_FEATURED_FLOWERS, "Invalid star code")
                if (flower.isEmpty() || flower.codePointCount(0, flower.length) > 32) {
                    return invalidMutation(AggregatorMutationAction.CREATE_FEATURED_FLOWERS, "Invalid flower type")
                }
                add(
                    buildJsonObject {
                        put("flower", flower)
                        put("starCode", star)
                    },
                )
            }
        }
        return executeMutation(
            action = AggregatorMutationAction.CREATE_FEATURED_FLOWERS,
            method = "POST",
            path = "/api/featured-flowers",
            body = buildJsonObject { put("items", arr) },
            invalidate = listOf(AggregatorEndpoint.FEATURED_FLOWERS),
            allowOwnerToken = true,
            ownerChannel = AggregatorChannel.FEATURED_FLOWER,
        )
    }

    /** 批量发布寄卖条目。 */
    suspend fun publishConsignmentItems(
        identity: AggregatorPublishIdentity,
        items: List<ConsignmentItemPublishInput>,
        clientToken: String,
    ): AggregatorMutationResult {
        val star = validateStarCode(identity.starCode)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Invalid star code")
        val uid = validateOptionalUid(identity.authorUid)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Invalid game UID")
        val authorName = validateOptionalText(identity.authorName, 15)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Author name out of bounds")
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Client token required")
        if (items.isEmpty() || items.size > 50) {
            return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Batch must contain 1 to 50 items")
        }
        val arr = buildJsonArray {
            for (item in items) {
                val name = item.itemName.trim()
                if (name.isEmpty() || name.codePointCount(0, name.length) > 15 || item.itemCount <= 0) {
                    return invalidMutation(AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH, "Invalid consignment item")
                }
                add(
                    buildJsonObject {
                        put("starCode", star)
                        put("authorUid", uid)
                        put("authorName", authorName)
                        put("itemName", name)
                        put("itemCount", item.itemCount)
                    },
                )
            }
        }
        val body = buildJsonObject {
            put("items", arr)
            put("authorClientToken", token)
        }
        return executeMutation(
            action = AggregatorMutationAction.CREATE_CONSIGNMENT_ITEMS_BATCH,
            method = "POST",
            path = "/api/shop/consignment/items/batch",
            body = body,
            invalidate = listOf(AggregatorEndpoint.CONSIGNMENT_ITEMS),
            allowOwnerToken = true,
            ownerChannel = AggregatorChannel.CONSIGNMENT,
        )
    }

    /** 发布求购单（响应中若含服务端即时匹配到的在售商品会自动解析至 `wantedMatches`）。 */
    suspend fun publishWantedItem(
        identity: AggregatorPublishIdentity,
        itemName: String,
        itemCount: Int,
        miyoushePost: String = "",
        clientToken: String,
    ): AggregatorMutationResult {
        val star = validateStarCode(identity.starCode)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Invalid star code")
        val uid = validateOptionalUid(identity.authorUid)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Invalid game UID")
        val authorName = validateOptionalText(identity.authorName, 15)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Author name out of bounds")
        val cleanName = itemName.trim()
        if (cleanName.isEmpty() || cleanName.codePointCount(0, cleanName.length) > 15 || itemCount <= 0) {
            return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Invalid wanted item")
        }
        val postUrl = validateOptionalText(miyoushePost, 2048)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Post URL out of bounds")
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.CREATE_WANTED_ITEM, "Client token required")
        val body = buildJsonObject {
            put("starCode", star)
            put("authorUid", uid)
            put("authorName", authorName)
            put("itemName", cleanName)
            put("itemCount", itemCount)
            put("miyoushePost", postUrl)
            put("clientToken", token)
            put("authorClientToken", token)
        }
        return executeMutation(
            action = AggregatorMutationAction.CREATE_WANTED_ITEM,
            method = "POST",
            path = "/api/shop/wanted/items",
            body = body,
            invalidate = listOf(AggregatorEndpoint.WANTED_ITEMS),
            allowOwnerToken = true,
            ownerChannel = AggregatorChannel.WANTED,
            extractWantedMatches = true,
        )
    }

    /** 下架/关闭自己发布的帖子（根据频道自动映射对应端点与 HTTP 方法）。 */
    suspend fun delistPost(
        channel: AggregatorChannel,
        postId: String,
        ownerToken: String,
    ): AggregatorMutationResult {
        val action = channel.delistAction()
            ?: return invalidMutation(AggregatorMutationAction.CLOSE_SHOP_ITEM, "Channel does not support delist")
        val cleanId = postId.trim()
        if (!isSafeResourceId(cleanId)) {
            return invalidMutation(action, "Invalid resource id")
        }
        val token = validateToken(ownerToken)
            ?: return invalidMutation(action, "Owner token required")
        val (method, path, invalidate) = when (channel) {
            AggregatorChannel.SHOP -> Triple(
                "POST",
                "/api/shop/shop/items/$cleanId/close",
                listOf(AggregatorEndpoint.SHOP_ITEMS),
            )
            AggregatorChannel.VEGETABLE_PRICE -> Triple(
                "DELETE",
                "/api/tickets/$cleanId",
                listOf(AggregatorEndpoint.VEGETABLE_PRICES, AggregatorEndpoint.VEGETABLE_EXPORT),
            )
            AggregatorChannel.CONSIGNMENT -> Triple(
                "POST",
                "/api/shop/consignment/items/$cleanId/delete",
                listOf(AggregatorEndpoint.CONSIGNMENT_ITEMS),
            )
            AggregatorChannel.WANTED -> Triple(
                "POST",
                "/api/shop/wanted/items/$cleanId/close",
                listOf(AggregatorEndpoint.WANTED_ITEMS),
            )
            AggregatorChannel.FEATURED_FLOWER ->
                return invalidMutation(action, "Channel does not support delist")
        }
        val res = executeMutation(
            action = action,
            method = method,
            path = path,
            body = buildJsonObject { put("ownerToken", token) },
            invalidate = invalidate,
            allowOwnerToken = false,
        )
        if (res.ok) {
            identityStore?.removeOwnerToken(channel, cleanId)
        }
        return res
    }

    /** 标记寄卖条目已售罄。 */
    suspend fun markConsignmentSoldOut(
        itemId: String,
        clientToken: String,
    ): AggregatorMutationResult {
        val cleanId = itemId.trim()
        if (!isSafeResourceId(cleanId)) {
            return invalidMutation(AggregatorMutationAction.MARK_CONSIGNMENT_SOLD_OUT, "Invalid resource id")
        }
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.MARK_CONSIGNMENT_SOLD_OUT, "Client token required")
        return executeMutation(
            action = AggregatorMutationAction.MARK_CONSIGNMENT_SOLD_OUT,
            method = "POST",
            path = "/api/shop/consignment/items/$cleanId/sold-out",
            body = buildJsonObject { put("clientToken", token) },
            invalidate = listOf(AggregatorEndpoint.CONSIGNMENT_ITEMS),
            allowOwnerToken = false,
        )
    }

    /** 为商店/寄卖/求购/菜价帖子点赞或取消点赞。 */
    suspend fun likeItem(
        channel: AggregatorChannel,
        itemId: String,
        likerToken: String,
    ): AggregatorMutationResult {
        if (!channel.supportsLike) {
            return invalidMutation(AggregatorMutationAction.LIKE_ITEM, "Invalid like target")
        }
        val cleanId = itemId.trim()
        if (!isSafeResourceId(cleanId)) {
            return invalidMutation(AggregatorMutationAction.LIKE_ITEM, "Invalid resource id")
        }
        val token = validateToken(likerToken)
            ?: return invalidMutation(AggregatorMutationAction.LIKE_ITEM, "Liker token required")
        val (path, invalidate) = when (channel) {
            AggregatorChannel.SHOP ->
                "/api/shop/items/shop/$cleanId/like" to listOf(AggregatorEndpoint.SHOP_ITEMS)
            AggregatorChannel.CONSIGNMENT ->
                "/api/shop/items/consignment/$cleanId/like" to listOf(AggregatorEndpoint.CONSIGNMENT_ITEMS)
            AggregatorChannel.WANTED ->
                "/api/shop/items/wanted/$cleanId/like" to listOf(AggregatorEndpoint.WANTED_ITEMS)
            AggregatorChannel.VEGETABLE_PRICE ->
                "/api/tickets/$cleanId/like" to listOf(
                    AggregatorEndpoint.VEGETABLE_PRICES,
                    AggregatorEndpoint.VEGETABLE_EXPORT,
                )
            AggregatorChannel.FEATURED_FLOWER ->
                return invalidMutation(AggregatorMutationAction.LIKE_ITEM, "Invalid like target")
        }
        return executeMutation(
            action = AggregatorMutationAction.LIKE_ITEM,
            method = "POST",
            path = path,
            body = buildJsonObject { put("likerToken", token) },
            invalidate = invalidate,
            allowOwnerToken = false,
        )
    }

    /** 响应求购单，提交互助星码。 */
    suspend fun offerWantedHelp(
        wantedId: String,
        starCode: String,
        uid: String = "",
        name: String = "",
        note: String = "",
        clientToken: String,
    ): AggregatorMutationResult {
        val cleanId = wantedId.trim()
        if (!isSafeResourceId(cleanId)) {
            return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Invalid resource id")
        }
        val star = validateStarCode(starCode)
            ?: return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Invalid star code")
        val cleanUid = validateOptionalUid(uid)
            ?: return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Invalid game UID")
        val cleanName = validateOptionalText(name, 15)
            ?: return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Name out of bounds")
        val cleanNote = validateOptionalText(note, 500)
            ?: return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Note out of bounds")
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.OFFER_WANTED_HELP, "Client token required")
        return executeMutation(
            action = AggregatorMutationAction.OFFER_WANTED_HELP,
            method = "POST",
            path = "/api/shop/wanted/items/$cleanId/offer",
            body = buildJsonObject {
                put("starCode", star)
                put("uid", cleanUid)
                put("name", cleanName)
                put("note", cleanNote)
                put("clientToken", token)
            },
            invalidate = listOf(AggregatorEndpoint.WANTED_ITEMS),
            allowOwnerToken = false,
        )
    }

    /** 撤回对求购单的互助响应。 */
    suspend fun withdrawWantedOffer(
        wantedId: String,
        clientToken: String,
    ): AggregatorMutationResult {
        val cleanId = wantedId.trim()
        if (!isSafeResourceId(cleanId)) {
            return invalidMutation(AggregatorMutationAction.WITHDRAW_WANTED_OFFER, "Invalid resource id")
        }
        val token = validateToken(clientToken)
            ?: return invalidMutation(AggregatorMutationAction.WITHDRAW_WANTED_OFFER, "Client token required")
        return executeMutation(
            action = AggregatorMutationAction.WITHDRAW_WANTED_OFFER,
            method = "POST",
            path = "/api/shop/wanted/items/$cleanId/offer/withdraw",
            body = buildJsonObject { put("clientToken", token) },
            invalidate = listOf(AggregatorEndpoint.WANTED_ITEMS),
            allowOwnerToken = false,
        )
    }

    /** 求购发布者采纳某条互助响应。 */
    suspend fun claimWantedOffer(
        wantedId: String,
        offerId: String,
        ownerToken: String,
    ): AggregatorMutationResult {
        val cleanId = wantedId.trim()
        val cleanOffer = offerId.trim()
        if (!isSafeResourceId(cleanId) || !isSafeResourceId(cleanOffer)) {
            return invalidMutation(AggregatorMutationAction.CLAIM_WANTED_OFFER, "Invalid resource id")
        }
        val token = validateToken(ownerToken)
            ?: return invalidMutation(AggregatorMutationAction.CLAIM_WANTED_OFFER, "Owner token required")
        return executeMutation(
            action = AggregatorMutationAction.CLAIM_WANTED_OFFER,
            method = "POST",
            path = "/api/shop/wanted/items/$cleanId/claim",
            body = buildJsonObject {
                put("ownerToken", token)
                put("offerId", cleanOffer)
            },
            invalidate = listOf(AggregatorEndpoint.WANTED_ITEMS),
            allowOwnerToken = false,
        )
    }

    /** 上报商店搜索热词（仅在用户主动搜索时按需触发）。 */
    suspend fun trackShopHotKeyword(keyword: String): AggregatorMutationResult {
        val clean = boundText(keyword, 64)
        if (clean.isEmpty()) {
            return invalidMutation(AggregatorMutationAction.TRACK_SHOP_HOT_KEYWORD, "Keyword required")
        }
        return executeMutation(
            action = AggregatorMutationAction.TRACK_SHOP_HOT_KEYWORD,
            method = "POST",
            path = "/api/shop/shop/items/hot/track",
            body = buildJsonObject {
                put("keyword", clean)
                put("type", "search")
            },
            invalidate = emptyList(),
            allowOwnerToken = false,
        )
    }

    suspend fun cacheStatus(): AggregatorCacheStatus {
        ensureSnapshotLoaded()
        val now = clock()
        var dirty = false
        val status = stateMutex.withLock {
            dirty = purgeExpiredWindowsLocked(now)
            val activeBackoff = maxOf(cnBackoff.untilMs, gametaBackoff.untilMs)
            AggregatorCacheStatus(
                memoryEntries = memoryEntries.size,
                diskEntries = diskEntriesCount,
                inFlightRequests = activeRequests.get(),
                backoffUntilMs = activeBackoff.takeIf { it > now },
                totalUpstreamRequests = totalUpstreamRequests,
                totalCacheHits = totalCacheHits,
                totalNotModifiedHits = totalNotModifiedHits,
            )
        }
        if (dirty) persistSnapshotNow()
        return status
    }

    suspend fun clearCache(endpoint: AggregatorEndpoint? = null): AggregatorCacheStatus {
        ensureSnapshotLoaded()
        clearEndpoints(if (endpoint == null) emptyList() else listOf(endpoint))
        return cacheStatus()
    }

    private suspend fun clearEndpoints(endpoints: List<AggregatorEndpoint>) {
        stateMutex.withLock {
            if (endpoints.isEmpty()) {
                globalGeneration += 1L
                memoryEntries.clear()
                inFlight.clear()
                gametaRawCache.clearAll()
                gametaRawFlights.clear()
            } else {
                for (ep in endpoints) {
                    endpointGenerations[ep] = (endpointGenerations[ep] ?: 0L) + 1L
                }
                val entryIter = memoryEntries.entries.iterator()
                while (entryIter.hasNext()) {
                    if (entryIter.next().value.payload.endpoint in endpoints) {
                        entryIter.remove()
                    }
                }
                val flightIter = inFlight.entries.iterator()
                while (flightIter.hasNext()) {
                    val key = flightIter.next().key
                    if (endpoints.any { cacheKeyMatchesEndpoint(key, it) }) {
                        flightIter.remove()
                    }
                }
                gametaRawCache.clearForEndpoints(endpoints)
                val rawIter = gametaRawFlights.entries.iterator()
                while (rawIter.hasNext()) {
                    val kind = rawIter.next().value.second
                    if (endpoints.any { kind.matchesEndpoint(it) }) {
                        rawIter.remove()
                    }
                }
            }
        }
        persistSnapshotNow()
    }

    private suspend fun executeMutation(
        action: AggregatorMutationAction,
        method: String,
        path: String,
        body: JsonObject,
        invalidate: List<AggregatorEndpoint>,
        allowOwnerToken: Boolean,
        ownerChannel: AggregatorChannel? = null,
        extractWantedMatches: Boolean = false,
    ): AggregatorMutationResult {
        return upstreamSemaphore.withPermit {
            try {
                // 写操作绝不自动重试，且不记录请求体/Token
                val resp = transport.execute(
                    AggregatorHttpRequest(
                        method = method,
                        url = "$cnOrigin$path",
                        jsonBody = body.toString(),
                    ),
                )
                val status = resp.statusCode
                if (status !in 200..299) {
                    return@withPermit AggregatorMutationResult(
                        ok = false,
                        action = action,
                        upstreamStatus = status,
                        error = rejectedError(status),
                    )
                }
                val text = resp.bodyText().trim()
                val rawJson: JsonElement = if (text.isEmpty()) {
                    buildJsonObject { put("success", true) }
                } else {
                    parseJsonElement(text) ?: return@withPermit AggregatorMutationResult(
                        ok = false,
                        action = action,
                        upstreamStatus = status,
                        error = AggregatorError(AggregatorErrorCode.PARSE_ERROR, "Invalid mutation response JSON", httpStatus = 502),
                    )
                }
                val rootObj = rawJson as? JsonObject
                if ((rootObj?.get("success") as? JsonPrimitive)?.booleanOrNull == false) {
                    return@withPermit AggregatorMutationResult(
                        ok = false,
                        action = action,
                        upstreamStatus = status,
                        error = rejectedError(400),
                    )
                }
                val sanitized = AggregatorListingParser.sanitizeWriteJson(rawJson, allowOwnerToken)
                val sanitizedObj = sanitized as? JsonObject
                val topOwnerToken = sanitizedObj?.str("ownerToken")?.ifEmpty { null }
                val dataEl = sanitizedObj?.get("data") ?: sanitized
                val ownerEntries = if (allowOwnerToken) {
                    AggregatorListingParser.extractOwnerEntries(dataEl, topOwnerToken)
                } else {
                    emptyList()
                }
                if (ownerChannel != null && ownerEntries.isNotEmpty()) {
                    identityStore?.recordOwnerTokens(ownerChannel, ownerEntries, clock())
                }
                val wantedMatches = if (extractWantedMatches) {
                    AggregatorListingParser.extractWantedMatches(dataEl)
                } else {
                    emptyList()
                }
                if (invalidate.isNotEmpty()) {
                    clearEndpoints(invalidate)
                }
                AggregatorMutationResult(
                    ok = true,
                    action = action,
                    upstreamStatus = status,
                    ownerToken = topOwnerToken,
                    createdIds = ownerEntries.map { it.id },
                    createdOwnerEntries = ownerEntries,
                    wantedMatches = wantedMatches,
                )
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                AggregatorMutationResult(
                    ok = false,
                    action = action,
                    error = classifyTransportError(e),
                )
            }
        }
    }

    private suspend fun fetchNormalized(
        n: NormalizedFetch,
        forceRefresh: Boolean,
    ): RawFetchOutcome {
        ensureSnapshotLoaded()
        val now = clock()
        var dirty = false
        var cached: MemoryCacheEntry? = null
        var immediateOutcome: RawFetchOutcome? = null
        var leaderDeferred: CompletableDeferred<RawFetchOutcome>? = null
        var followerDeferred: CompletableDeferred<RawFetchOutcome>? = null
        var flightKey = ""
        var flightId = 0L
        var generation = 0L to 0L

        stateMutex.withLock {
            dirty = purgeExpiredWindowsLocked(now)
            cached = memoryEntries[n.cacheKey]
            val backoff = backoffFor(n.source)
            if (backoff.isActive(now) && (n.source == AggregatorSource.CN || cached != null)) {
                val retryMs = (backoff.untilMs - now).coerceAtLeast(0L)
                if (cached != null) totalCacheHits += 1L
                immediateOutcome = fallbackOrError(cached, upstreamError(backoff.lastStatus, retryMs))
            } else {
                val hit = cached
                if (hit != null && ((!forceRefresh && now < hit.payload.expiresAtMs) || now < hit.payload.cooldownUntilMs)) {
                    totalCacheHits += 1L
                    val served = hit.payload.copy(
                        syncSource = if (hit.fromDisk) AggregatorSyncSource.DISK_CACHE else AggregatorSyncSource.MEMORY_CACHE,
                        stale = now >= hit.payload.expiresAtMs,
                    )
                    immediateOutcome = RawFetchOutcome(payload = served)
                } else {
                    flightKey = "${n.cacheKey}:${AggregatorClock.windowKey(n.endpoint, now, n.source)}"
                    val existing = inFlight[flightKey]
                    if (existing != null) {
                        followerDeferred = existing.second
                    } else {
                        flightSeq += 1L
                        flightId = flightSeq
                        generation = globalGeneration to (endpointGenerations[n.endpoint] ?: 0L)
                        val created = CompletableDeferred<RawFetchOutcome>()
                        inFlight[flightKey] = flightId to created
                        leaderDeferred = created
                    }
                }
            }
        }
        if (dirty) persistSnapshotNow()

        immediateOutcome?.let { return it }
        followerDeferred?.let { return awaitFlightAndCheckWindow(it, n) }

        val leader = leaderDeferred!!
        val result = try {
            val performed = performFetch(n, cached, generation, forceRefresh)
            leader.complete(performed)
            performed
        } catch (ce: CancellationException) {
            leader.cancel(ce)
            throw ce
        } catch (e: Exception) {
            val errOutcome = RawFetchOutcome(payload = null, error = classifyTransportError(e))
            leader.complete(errOutcome)
            errOutcome
        } finally {
            stateMutex.withLock {
                if (inFlight[flightKey]?.first == flightId) {
                    inFlight.remove(flightKey)
                }
            }
        }
        return verifyWindowOutcome(result, n)
    }

    private suspend fun awaitFlightAndCheckWindow(
        deferred: CompletableDeferred<RawFetchOutcome>,
        n: NormalizedFetch,
    ): RawFetchOutcome {
        val result = try {
            deferred.await()
        } catch (ce: CancellationException) {
            throw ce
        } catch (_: Exception) {
            RawFetchOutcome(
                payload = null,
                error = AggregatorError(AggregatorErrorCode.UPSTREAM_UNAVAILABLE, "In-flight request aborted", 15_000L, 503),
            )
        }
        return verifyWindowOutcome(result, n)
    }

    private fun verifyWindowOutcome(outcome: RawFetchOutcome, n: NormalizedFetch): RawFetchOutcome {
        val payload = outcome.payload ?: return outcome
        val expectedWindow = AggregatorClock.windowKey(n.endpoint, clock(), n.source)
        return if (payload.windowKey == expectedWindow) {
            outcome
        } else {
            RawFetchOutcome(
                payload = null,
                error = AggregatorError(
                    code = AggregatorErrorCode.WINDOW_RESET,
                    message = "Current window has no synchronized data; refresh required",
                    httpStatus = 503,
                ),
            )
        }
    }

    private suspend fun performFetch(
        n: NormalizedFetch,
        cached: MemoryCacheEntry?,
        generation: Pair<Long, Long>,
        forceRefresh: Boolean,
    ): RawFetchOutcome {
        val requestedWindow = AggregatorClock.windowKey(n.endpoint, clock(), n.source)
        val validCached = cached?.takeIf { it.payload.windowKey == requestedWindow }

        val gametaServer = n.source.gametaServer
        if (gametaServer != null) {
            val res = fetchGametaNormalized(n, gametaServer, forceRefresh, requestedWindow)
            val nowWindow = AggregatorClock.windowKey(n.endpoint, clock(), n.source)
            if (requestedWindow != nowWindow) {
                return RawFetchOutcome(
                    payload = null,
                    error = AggregatorError(AggregatorErrorCode.WINDOW_RESET, "Window reset during fetch", httpStatus = 503),
                )
            }
            var shouldPersist = false
            val finalOutcome = stateMutex.withLock {
                if (res.payload != null) {
                    val sameGen = (globalGeneration to (endpointGenerations[n.endpoint] ?: 0L)) == generation
                    if (!res.payload.stale && sameGen) {
                        shouldPersist = storeMemoryEntryLocked(n, res.payload)
                    }
                    res
                } else {
                    fallbackOrError(validCached, res.error ?: upstreamError(503, 0L))
                }
            }
            if (shouldPersist) persistSnapshotNow()
            return finalOutcome
        }

        val respOutcome = upstreamSemaphore.withPermit {
            activeRequests.incrementAndGet()
            stateMutex.withLock { totalUpstreamRequests += 1L }
            try {
                performCnHttp(n, validCached)
            } finally {
                activeRequests.decrementAndGet()
            }
        }

        if (requestedWindow != AggregatorClock.windowKey(n.endpoint, clock(), n.source)) {
            return RawFetchOutcome(
                payload = null,
                error = AggregatorError(AggregatorErrorCode.WINDOW_RESET, "Window reset during fetch", httpStatus = 503),
            )
        }

        var shouldPersist = false
        val finalOutcome = stateMutex.withLock {
            if (respOutcome.payload != null) {
                cnBackoff.reset()
                if (respOutcome.payload.syncSource == AggregatorSyncSource.NETWORK_304) {
                    totalNotModifiedHits += 1L
                }
                val sameGen = (globalGeneration to (endpointGenerations[n.endpoint] ?: 0L)) == generation
                if (sameGen) {
                    shouldPersist = storeMemoryEntryLocked(n, respOutcome.payload)
                }
                respOutcome
            } else {
                var err = respOutcome.error ?: upstreamError(503, 0L)
                val status = err.httpStatus ?: 503
                if (status == 429 || (status >= 500 && n.endpoint != AggregatorEndpoint.SHOP_ITEM_CATALOG)) {
                    val delay = cnBackoff.recordFailure(status, err.retryAfterMs, clock())
                    err = err.copy(retryAfterMs = delay)
                }
                fallbackOrError(validCached, err)
            }
        }
        if (shouldPersist) persistSnapshotNow()
        return finalOutcome
    }

    private suspend fun performCnHttp(
        n: NormalizedFetch,
        cached: MemoryCacheEntry?,
    ): RawFetchOutcome {
        val headers = LinkedHashMap<String, String>()
        cached?.payload?.etag?.takeIf(String::isNotBlank)?.let {
            headers["If-None-Match"] = it
        }
        val resp = try {
            transport.execute(
                AggregatorHttpRequest(
                    method = "GET",
                    url = "$cnOrigin${n.path}",
                    query = n.query,
                    headers = headers,
                ),
            )
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            return RawFetchOutcome(payload = null, error = classifyTransportError(e))
        }

        val now = clock()
        val status = resp.statusCode
        val etag = resp.header("ETag")

        if (status == 304) {
            val base = cached?.payload ?: return RawFetchOutcome(
                payload = null,
                error = upstreamError(502, 0L),
            )
            return RawFetchOutcome(
                payload = base.copy(
                    syncSource = AggregatorSyncSource.NETWORK_304,
                    stale = false,
                    degradedReason = null,
                    upstreamStatus = 304,
                    fetchedAtMs = now,
                    expiresAtMs = now + n.ttlMs,
                    cooldownUntilMs = now + COOLDOWN_MS,
                    windowKey = AggregatorClock.windowKey(n.endpoint, now, n.source),
                    etag = etag ?: base.etag,
                ),
            )
        }

        if (status !in 200..299) {
            val retryMs = parseRetryAfterMs(resp.header("Retry-After"), now)
            return RawFetchOutcome(payload = null, error = upstreamError(status, retryMs))
        }

        val rawText = resp.bodyText()
        val normalizedElement = if (n.endpoint == AggregatorEndpoint.VEGETABLE_EXPORT) {
            parseExportBody(rawText).getOrElse { return RawFetchOutcome(payload = null, error = extractError(it)) }
        } else {
            val parsed = parseJsonElement(rawText) ?: return RawFetchOutcome(
                payload = null,
                error = AggregatorError(AggregatorErrorCode.PARSE_ERROR, "Invalid upstream JSON", httpStatus = 502),
            )
            normalizeCnBody(n.endpoint, parsed).getOrElse { return RawFetchOutcome(payload = null, error = extractError(it)) }
        }

        val windowFiltered = filterCnWindowItems(n.endpoint, normalizedElement, now)
        return RawFetchOutcome(
            payload = CachedRawPayload(
                endpoint = n.endpoint,
                cacheKey = n.cacheKey,
                syncSource = AggregatorSyncSource.NETWORK_FRESH,
                stale = false,
                degradedReason = null,
                fetchedAtMs = now,
                expiresAtMs = now + n.ttlMs,
                cooldownUntilMs = now + COOLDOWN_MS,
                etag = etag,
                upstreamStatus = status,
                windowKey = AggregatorClock.windowKey(n.endpoint, now, n.source),
                dataJson = windowFiltered.toString(),
            ),
        )
    }

    private suspend fun fetchGametaRaw(
        path: String,
        kind: GametaRawKind,
        ttlMs: Long,
        forceRefresh: Boolean,
        windowKey: String,
    ): Result<GametaRawResult> {
        val now = clock()
        val flightKey = "$path:$windowKey"
        var immediate: Result<GametaRawResult>? = null
        var follower: CompletableDeferred<Result<GametaRawResult>>? = null
        var leader: CompletableDeferred<Result<GametaRawResult>>? = null
        var flightId = 0L
        var staleBackup: GametaRawEntry? = null
        var generation = 0L to 0L

        stateMutex.withLock {
            if (gametaBackoff.isActive(now)) {
                val retryMs = (gametaBackoff.untilMs - now).coerceAtLeast(0L)
                val stale = gametaRawCache.getStale(flightKey)
                val err = upstreamError(gametaBackoff.lastStatus, retryMs)
                immediate = if (stale != null) {
                    totalCacheHits += 1L
                    Result.success(
                        GametaRawResult(
                            entry = stale,
                            fromCache = true,
                            stale = true,
                            degradedReason = err.message,
                            upstreamStatus = err.httpStatus,
                        ),
                    )
                } else {
                    Result.failure(AggregatorException(err))
                }
            } else if (!forceRefresh) {
                val fresh = gametaRawCache.getFresh(flightKey, now)
                if (fresh != null) {
                    totalCacheHits += 1L
                    immediate = Result.success(
                        GametaRawResult(entry = fresh, fromCache = true, stale = false, upstreamStatus = 200),
                    )
                }
            } else {
                val existing = gametaRawCache.getStale(flightKey)
                if (existing != null && now < existing.cooldownUntilMs) {
                    totalCacheHits += 1L
                    immediate = Result.success(
                        GametaRawResult(
                            entry = existing,
                            fromCache = true,
                            stale = now >= existing.expiresAtMs,
                            upstreamStatus = 200,
                        ),
                    )
                }
            }

            if (immediate == null) {
                staleBackup = gametaRawCache.getStale(flightKey)
                val existingFlight = gametaRawFlights[flightKey]
                if (existingFlight != null) {
                    follower = existingFlight.third
                } else {
                    flightSeq += 1L
                    flightId = flightSeq
                    generation = gametaKindGenerationLocked(kind)
                    val created = CompletableDeferred<Result<GametaRawResult>>()
                    gametaRawFlights[flightKey] = Triple(flightId, kind, created)
                    leader = created
                }
            }
        }

        immediate?.let { return it }
        follower?.let { return it.await() }

        val activeLeader = leader!!
        return try {
            val res = performGametaRaw(path, kind, ttlMs, flightKey, staleBackup, generation)
            activeLeader.complete(res)
            res
        } catch (ce: CancellationException) {
            activeLeader.cancel(ce)
            throw ce
        } catch (e: Exception) {
            val fail = Result.failure<GametaRawResult>(AggregatorException(classifyTransportError(e)))
            activeLeader.complete(fail)
            fail
        } finally {
            stateMutex.withLock {
                if (gametaRawFlights[flightKey]?.first == flightId) {
                    gametaRawFlights.remove(flightKey)
                }
            }
        }
    }

    private suspend fun performGametaRaw(
        path: String,
        kind: GametaRawKind,
        ttlMs: Long,
        cacheKey: String,
        staleBackup: GametaRawEntry?,
        generation: Pair<Long, Long>,
    ): Result<GametaRawResult> = upstreamSemaphore.withPermit {
        val preCheck: Result<GametaRawResult>? = stateMutex.withLock {
            val now = clock()
            if (gametaBackoff.isActive(now)) {
                val err = upstreamError(gametaBackoff.lastStatus, (gametaBackoff.untilMs - now).coerceAtLeast(0L))
                if (staleBackup != null) {
                    totalCacheHits += 1L
                    Result.success(
                        GametaRawResult(
                            entry = staleBackup,
                            fromCache = true,
                            stale = true,
                            degradedReason = err.message,
                            upstreamStatus = err.httpStatus,
                        ),
                    )
                } else {
                    Result.failure(AggregatorException(err))
                }
            } else {
                totalUpstreamRequests += 1L
                null
            }
        }
        if (preCheck != null) return@withPermit preCheck

        activeRequests.incrementAndGet()
        val fetched: Result<Triple<Int, Long, JsonObject>> = try {
            val resp = transport.execute(
                AggregatorHttpRequest(
                    method = "GET",
                    url = "$gametaOrigin$path",
                    headers = mapOf("User-Agent" to "Mozilla/5.0"),
                ),
            )
            val now = clock()
            if (resp.statusCode !in 200..299) {
                val retry = parseRetryAfterMs(resp.header("Retry-After"), now)
                Result.failure(AggregatorException(upstreamError(resp.statusCode, retry)))
            } else {
                val parsed = parseJsonObject(resp.bodyText())
                if (parsed == null) {
                    Result.failure(
                        AggregatorException(
                            AggregatorError(AggregatorErrorCode.PARSE_ERROR, "Invalid Gameta JSON", httpStatus = 502),
                        ),
                    )
                } else {
                    Result.success(Triple(resp.statusCode, now, parsed))
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Result.failure(AggregatorException(classifyTransportError(e)))
        } finally {
            activeRequests.decrementAndGet()
        }

        stateMutex.withLock {
            val ok = fetched.getOrNull()
            if (ok != null) {
                val (status, now, value) = ok
                gametaBackoff.reset()
                val entry = GametaRawEntry(
                    kind = kind,
                    fetchedAtMs = now,
                    expiresAtMs = now + ttlMs,
                    cooldownUntilMs = now + COOLDOWN_MS,
                    value = value,
                )
                if (gametaKindGenerationLocked(kind) == generation) {
                    gametaRawCache.put(cacheKey, entry, now)
                }
                Result.success(
                    GametaRawResult(
                        entry = entry,
                        fromCache = false,
                        stale = false,
                        upstreamStatus = status,
                    ),
                )
            } else {
                var err = (fetched.exceptionOrNull() as? AggregatorException)?.error
                    ?: upstreamError(503, 0L)
                val status = err.httpStatus ?: 503
                if (status == 429 || status >= 500) {
                    val delay = gametaBackoff.recordFailure(status, err.retryAfterMs, clock())
                    err = err.copy(retryAfterMs = delay)
                }
                if (staleBackup != null) {
                    Result.success(
                        GametaRawResult(
                            entry = staleBackup,
                            fromCache = true,
                            stale = true,
                            degradedReason = err.message,
                            upstreamStatus = err.httpStatus,
                        ),
                    )
                } else {
                    Result.failure(AggregatorException(err))
                }
            }
        }
    }

    private suspend fun fetchGametaNormalized(
        n: NormalizedFetch,
        server: String,
        forceRefresh: Boolean,
        windowKey: String,
    ): RawFetchOutcome {
        val now = clock()
        return when (n.endpoint) {
            AggregatorEndpoint.VEGETABLE_PRESET -> {
                val raw = fetchGametaRaw(
                    path = GametaAdapter.marketPath(server),
                    kind = GametaRawKind.MARKET,
                    ttlMs = 90_000L,
                    forceRefresh = forceRefresh,
                    windowKey = windowKey,
                ).getOrElse { return RawFetchOutcome(null, extractError(it)) }
                val (crops, _) = GametaAdapter.extractMarketRows(raw.entry.value, itemNames = gametaItemNames)
                val json = buildJsonObject {
                    put("crops", buildJsonArray { crops.forEach { add(JsonPrimitive(it)) } })
                    put("locked", false)
                }
                gametaOutcome(n, raw, json, windowKey)
            }

            AggregatorEndpoint.VEGETABLE_PRICES -> {
                val raw = fetchGametaRaw(
                    path = GametaAdapter.marketPath(server),
                    kind = GametaRawKind.MARKET,
                    ttlMs = 90_000L,
                    forceRefresh = forceRefresh,
                    windowKey = windowKey,
                ).getOrElse { return RawFetchOutcome(null, extractError(it)) }
                val cropFilter = n.query["crop"].orEmpty()
                val sortAsc = n.query["order"] == "asc"
                val (_, items) = GametaAdapter.extractMarketRows(
                    marketJson = raw.entry.value,
                    cropFilter = cropFilter,
                    search = n.search,
                    sortAsc = sortAsc,
                    itemNames = gametaItemNames,
                )
                val page = GametaAdapter.paginateItems(items, n.page, n.limit)
                gametaOutcome(n, raw, encodePaginatedItems(page), windowKey)
            }

            AggregatorEndpoint.VEGETABLE_EXPORT -> {
                val raw = fetchGametaRaw(
                    path = GametaAdapter.marketPath(server),
                    kind = GametaRawKind.MARKET,
                    ttlMs = 90_000L,
                    forceRefresh = forceRefresh,
                    windowKey = windowKey,
                ).getOrElse { return RawFetchOutcome(null, extractError(it)) }
                val cropFilter = n.query["crop"].orEmpty()
                val (_, items) = GametaAdapter.extractMarketRows(
                    marketJson = raw.entry.value,
                    cropFilter = cropFilter,
                    search = n.search,
                    sortAsc = false,
                    itemNames = gametaItemNames,
                )
                val text = GametaAdapter.formatMarketExportText(items)
                val outcome = gametaOutcome(n, raw, buildJsonObject { put("text", text) }, windowKey)
                val p = outcome.payload ?: return outcome
                outcome.copy(payload = p.copy(expiresAtMs = minOf(p.expiresAtMs, p.fetchedAtMs + 30_000L)))
            }

            AggregatorEndpoint.SHOP_ITEMS -> fetchGametaShop(n, server, forceRefresh, windowKey)

            AggregatorEndpoint.CONSIGNMENT_ITEMS -> {
                val raw = fetchGametaRaw(
                    path = GametaAdapter.listingsPath(server),
                    kind = GametaRawKind.LISTINGS,
                    ttlMs = 90_000L,
                    forceRefresh = forceRefresh,
                    windowKey = windowKey,
                ).getOrElse { return RawFetchOutcome(null, extractError(it)) }
                val items = GametaAdapter.extractConsignmentRows(raw.entry.value, n.search, gametaItemNames)
                val page = GametaAdapter.paginateItems(items, n.page, n.limit)
                gametaOutcome(n, raw, encodePaginatedItems(page), windowKey)
            }

            AggregatorEndpoint.WANTED_ITEMS -> {
                val raw = fetchGametaRaw(
                    path = GametaAdapter.requestsPath(server),
                    kind = GametaRawKind.REQUESTS,
                    ttlMs = 90_000L,
                    forceRefresh = forceRefresh,
                    windowKey = windowKey,
                ).getOrElse { return RawFetchOutcome(null, extractError(it)) }
                val items = GametaAdapter.extractWantedRows(raw.entry.value, n.search, gametaItemNames)
                val page = GametaAdapter.paginateItems(items, n.page, n.limit)
                gametaOutcome(n, raw, encodePaginatedItems(page), windowKey)
            }

            AggregatorEndpoint.FEATURED_FLOWERS -> {
                val empty = encodePaginatedItems(GametaAdapter.paginateItems(emptyList(), n.page, n.limit))
                RawFetchOutcome(
                    payload = CachedRawPayload(
                        endpoint = n.endpoint,
                        cacheKey = n.cacheKey,
                        syncSource = AggregatorSyncSource.MEMORY_CACHE,
                        fetchedAtMs = now,
                        expiresAtMs = now + 120_000L,
                        cooldownUntilMs = now,
                        upstreamStatus = 200,
                        windowKey = windowKey,
                        dataJson = empty.toString(),
                    ),
                )
            }

            else -> RawFetchOutcome(
                payload = CachedRawPayload(
                    endpoint = n.endpoint,
                    cacheKey = n.cacheKey,
                    syncSource = AggregatorSyncSource.MEMORY_CACHE,
                    fetchedAtMs = now,
                    expiresAtMs = now + n.ttlMs,
                    cooldownUntilMs = now,
                    upstreamStatus = 200,
                    windowKey = windowKey,
                    dataJson = "{}",
                ),
            )
        }
    }

    private suspend fun fetchGametaShop(
        n: NormalizedFetch,
        server: String,
        forceRefresh: Boolean,
        windowKey: String,
    ): RawFetchOutcome {
        val catalogRaw = fetchGametaRaw(
            path = GametaAdapter.glennCatalogPath(server),
            kind = GametaRawKind.GLENN_CATALOG,
            ttlMs = 120_000L,
            forceRefresh = forceRefresh,
            windowKey = windowKey,
        ).getOrElse { return RawFetchOutcome(null, extractError(it)) }

        if (n.search.isEmpty()) {
            val catalogRows = GametaAdapter.extractGlennCatalogRows(catalogRaw.entry.value, server, gametaItemNames)
            val page = GametaAdapter.paginateItems(catalogRows, n.page, n.limit)
            return gametaOutcome(n, catalogRaw, encodePaginatedItems(page), windowKey)
        }

        val matched = GametaAdapter.matchGlennCatalogItems(catalogRaw.entry.value, n.search, gametaItemNames)
            .let { list ->
                val exactId = n.search.removePrefix("#").takeIf { n.search.startsWith("#") }?.toLongOrNull()
                if (exactId != null) list.filter { it.id == exactId } else list
            }
            .take(4)

        val exactIdMode = n.search.startsWith("#") && n.search.removePrefix("#").toLongOrNull() != null
        val sellerResults = coroutineScope {
            matched.map { item ->
                async {
                    item to fetchGametaRaw(
                        path = GametaAdapter.glennItemPath(server, item.id),
                        kind = GametaRawKind.GLENN_ITEM,
                        ttlMs = 120_000L,
                        forceRefresh = forceRefresh,
                        windowKey = windowKey,
                    )
                }
            }.awaitAll()
        }

        val sellerCards = ArrayList<AggregatorListingItem>()
        var allFromCache = catalogRaw.fromCache
        var anyStale = catalogRaw.stale
        var degradedReason = catalogRaw.degradedReason
        var upstreamStatus = catalogRaw.upstreamStatus
        var fetchedAtMs = catalogRaw.entry.fetchedAtMs
        var expiresAtMs = catalogRaw.entry.expiresAtMs
        var cooldownUntilMs = catalogRaw.entry.cooldownUntilMs
        var succeeded = 0
        var lastError: AggregatorError? = null

        for ((item, sellerRes) in sellerResults) {
            val ok = sellerRes.getOrNull()
            if (ok != null) {
                succeeded += 1
                allFromCache = allFromCache && ok.fromCache
                if (ok.stale) {
                    anyStale = true
                    if (degradedReason == null) degradedReason = ok.degradedReason
                    upstreamStatus = ok.upstreamStatus
                }
                if (!ok.fromCache) {
                    fetchedAtMs = maxOf(fetchedAtMs, ok.entry.fetchedAtMs)
                }
                cooldownUntilMs = maxOf(cooldownUntilMs, ok.entry.cooldownUntilMs)
                expiresAtMs = minOf(expiresAtMs, ok.entry.expiresAtMs)
                val limit = if (exactIdMode) Int.MAX_VALUE else 30
                sellerCards.addAll(
                    GametaAdapter.extractGlennSellerRows(
                        itemId = item.id,
                        itemName = item.name,
                        defaultPrice = item.defaultPrice,
                        sellerJson = ok.entry.value,
                        server = server,
                        limit = limit,
                    ),
                )
            } else {
                lastError = extractError(sellerRes.exceptionOrNull())
            }
        }

        if (matched.isNotEmpty() && succeeded == 0) {
            return RawFetchOutcome(null, lastError ?: upstreamError(503, 0L))
        }

        val syncSource = when {
            anyStale -> AggregatorSyncSource.STALE_FALLBACK
            allFromCache -> AggregatorSyncSource.MEMORY_CACHE
            else -> AggregatorSyncSource.NETWORK_FRESH
        }
        val page = GametaAdapter.paginateItems(sellerCards, n.page, n.limit)
        return RawFetchOutcome(
            payload = CachedRawPayload(
                endpoint = n.endpoint,
                cacheKey = n.cacheKey,
                syncSource = syncSource,
                stale = anyStale,
                degradedReason = degradedReason,
                fetchedAtMs = fetchedAtMs,
                expiresAtMs = expiresAtMs,
                cooldownUntilMs = cooldownUntilMs,
                upstreamStatus = upstreamStatus,
                windowKey = windowKey,
                dataJson = encodePaginatedItems(page).toString(),
            ),
        )
    }

    private fun gametaOutcome(
        n: NormalizedFetch,
        raw: GametaRawResult,
        data: JsonObject,
        windowKey: String,
    ): RawFetchOutcome {
        val syncSource = when {
            raw.stale -> AggregatorSyncSource.STALE_FALLBACK
            raw.fromCache -> AggregatorSyncSource.MEMORY_CACHE
            else -> AggregatorSyncSource.NETWORK_FRESH
        }
        return RawFetchOutcome(
            payload = CachedRawPayload(
                endpoint = n.endpoint,
                cacheKey = n.cacheKey,
                syncSource = syncSource,
                stale = raw.stale,
                degradedReason = raw.degradedReason,
                fetchedAtMs = raw.entry.fetchedAtMs,
                expiresAtMs = raw.entry.expiresAtMs,
                cooldownUntilMs = raw.entry.cooldownUntilMs,
                upstreamStatus = raw.upstreamStatus,
                windowKey = windowKey,
                dataJson = data.toString(),
            ),
        )
    }

    private fun buildFeedResult(
        query: AggregatorFeedQuery,
        n: NormalizedFetch,
        payload: CachedRawPayload,
    ): AggregatorFeedResult {
        val obj = parseJsonObject(payload.dataJson)
            ?: return AggregatorFeedResult(
                channel = query.channel,
                source = query.source,
                error = AggregatorError(AggregatorErrorCode.PARSE_ERROR, "Malformed feed JSON"),
            )

        val rawItemsArr = obj["items"] as? JsonArray ?: JsonArray(emptyList())
        val isPreNormalizedGameta = (obj["_normalized"] as? JsonPrimitive)?.booleanOrNull == true
        var parsedItems = if (isPreNormalizedGameta) {
            rawItemsArr.mapNotNull { el ->
                runCatching { AppJson.Lenient.decodeFromString<AggregatorListingItem>(el.toString()) }.getOrNull()
            }
        } else {
            rawItemsArr.mapNotNull { el ->
                (el as? JsonObject)?.let { AggregatorListingParser.parseListingItem(query.channel, it) }
            }
        }

        val paginationObj = obj["pagination"] as? JsonObject
        var total = paginationObj?.numInt("total") ?: parsedItems.size
        var page = paginationObj?.numInt("page") ?: n.page
        var limit = paginationObj?.numInt("limit") ?: n.limit
        var totalPages = paginationObj?.numInt("totalPages")
            ?: if (total == 0) 0 else (total + limit.coerceAtLeast(1) - 1) / limit.coerceAtLeast(1)

        // 栖居地模式（habitat=true）在本地用 PinyinSearch 过滤并重分页（与 PC present() 一致）
        if (n.habitat) {
            val filtered = if (n.search.isEmpty()) {
                parsedItems
            } else {
                parsedItems.filter { item ->
                    PinyinSearch.matchesAny(
                        n.search,
                        item.itemName,
                        item.authorName,
                        item.starCode,
                        item.authorUid,
                        item.catalogCategory,
                        item.notes,
                    )
                }
            }
            total = filtered.size
            page = n.page
            limit = n.limit
            totalPages = if (total == 0) 0 else (total + limit - 1) / limit
            val start = ((page - 1) * limit).coerceAtMost(total)
            parsedItems = filtered.subList(start, (start + limit).coerceAtMost(total))
        }

        val grouped = (obj["grouped"] as? JsonPrimitive)?.booleanOrNull
            ?: (query.source == AggregatorSource.CN && query.shopQuery is ShopQueryMode.Products)
        val nextCursor = obj.str("nextCursor").ifEmpty { null }
        val explicitHasMore = (obj["hasMore"] as? JsonPrimitive)?.booleanOrNull
        val hasMore = explicitHasMore ?: (page < totalPages || nextCursor != null)

        return AggregatorFeedResult(
            channel = query.channel,
            source = query.source,
            items = parsedItems,
            page = page,
            limit = limit,
            total = total,
            totalPages = totalPages,
            hasMore = hasMore,
            nextCursor = nextCursor,
            grouped = grouped,
            syncSource = payload.syncSource,
            fromCache = isCacheSource(payload.syncSource),
            stale = payload.stale,
            degradedReason = payload.degradedReason,
            fetchedAtMs = payload.fetchedAtMs,
            expiresAtMs = payload.expiresAtMs,
            cooldownUntilMs = payload.cooldownUntilMs,
            windowKey = payload.windowKey,
            upstreamStatus = payload.upstreamStatus,
            error = null,
        )
    }

    private fun normalizeFeedQuery(query: AggregatorFeedQuery): Result<NormalizedFetch> {
        val endpoint = query.channel.endpoint
        val source = query.source
        val page = query.page.coerceIn(1, MAX_PAGE)
        val isCnProducts = source == AggregatorSource.CN &&
            endpoint == AggregatorEndpoint.SHOP_ITEMS &&
            query.shopQuery is ShopQueryMode.Products
        val defaultLimit = when (endpoint) {
            AggregatorEndpoint.VEGETABLE_PRICES, AggregatorEndpoint.FEATURED_FLOWERS -> 30
            else -> 24
        }
        val maxLimit = when {
            isCnProducts || (source == AggregatorSource.CN && endpoint == AggregatorEndpoint.VEGETABLE_PRICES) -> 100
            source.isGameta && (endpoint == AggregatorEndpoint.SHOP_ITEMS || endpoint == AggregatorEndpoint.VEGETABLE_PRICES) -> 1000
            else -> DEFAULT_MAX_LIMIT
        }
        val limit = (query.limit ?: defaultLimit).coerceIn(1, maxLimit)
        val habitat = endpoint == AggregatorEndpoint.SHOP_ITEMS && query.habitat && source == AggregatorSource.CN
        val searchClean = boundText(query.search, 64)
        val q = TreeMap<String, String>()
        q["page"] = if (habitat) "1" else page.toString()
        q["limit"] = when {
            habitat && isCnProducts -> "100"
            habitat -> "50"
            else -> limit.toString()
        }
        when (endpoint) {
            AggregatorEndpoint.SHOP_ITEMS -> if (!habitat && searchClean.isNotEmpty()) q["search"] = searchClean
            AggregatorEndpoint.WANTED_ITEMS -> if (searchClean.isNotEmpty()) q["search"] = searchClean
            AggregatorEndpoint.CONSIGNMENT_ITEMS -> {
                if (searchClean.isNotEmpty()) q["search"] = searchClean
                val cursor = boundText(query.cursor.orEmpty(), 128)
                if (cursor.isNotEmpty()) q["cursor"] = cursor
            }
            AggregatorEndpoint.FEATURED_FLOWERS -> {
                val flower = boundText(query.flower, 32)
                if (flower.isNotEmpty()) q["flower"] = flower
            }
            AggregatorEndpoint.VEGETABLE_PRICES -> {
                val crop = boundText(query.crop, 32)
                if (crop.isNotEmpty()) q["crop"] = crop
                if (source.isGameta && searchClean.isNotEmpty()) q["search"] = searchClean
                val sort = query.sort.trim().ifEmpty { "price" }
                val order = query.order.trim().ifEmpty { "desc" }
                if (sort !in ALLOWED_VEG_SORTS || order !in ALLOWED_ORDERS) {
                    return Result.failure(
                        AggregatorException(AggregatorError(AggregatorErrorCode.INVALID_REQUEST, "Invalid sort/order")),
                    )
                }
                q["type"] = "vegetable_price"
                q["sort"] = sort
                q["order"] = order
            }
            else -> Unit
        }
        if (habitat) q["habitat"] = "1"
        var path = endpoint.cnPath
        if (isCnProducts) {
            val products = query.shopQuery as ShopQueryMode.Products
            q["groupBy"] = "item"
            for ((k, v) in products.filters) {
                val trimmed = v.trim()
                if (k !in ALLOWED_SHOP_FILTERS || trimmed.isEmpty() || trimmed.codePointCount(0, trimmed.length) > 64) {
                    return Result.failure(
                        AggregatorException(AggregatorError(AggregatorErrorCode.INVALID_REQUEST, "Invalid shop filter")),
                    )
                }
                q[k] = trimmed
            }
        } else if (source == AggregatorSource.CN && endpoint == AggregatorEndpoint.SHOP_ITEMS && query.shopQuery is ShopQueryMode.Sellers) {
            val sellers = query.shopQuery
            val name = sellers.itemName.trim()
            if (habitat || name.isEmpty() || name.codePointCount(0, name.length) > 64 ||
                sellers.offset < 0 || sellers.offset >= MAX_PAGE * DEFAULT_MAX_LIMIT
            ) {
                return Result.failure(
                    AggregatorException(AggregatorError(AggregatorErrorCode.INVALID_REQUEST, "Invalid seller lookup")),
                )
            }
            path = "/api/shop/shop/items/star-codes"
            q.clear()
            q["name"] = name
            q["offset"] = sellers.offset.toString()
            q["limit"] = limit.toString()
        }

        val ttlMs = if (endpoint == AggregatorEndpoint.SHOP_ITEMS && habitat) 300_000L else endpoint.defaultTtlMs
        val prefix = if (source == AggregatorSource.CN) "" else "${source.wireId}:"
        val key = "$prefix${endpoint.wireId}:${encodeQueryMap(q)}"
        return Result.success(
            NormalizedFetch(
                path = path,
                endpoint = endpoint,
                source = source,
                query = q,
                cacheKey = key,
                page = page,
                limit = limit,
                habitat = habitat,
                search = searchClean.lowercase(Locale.ROOT),
                ttlMs = ttlMs,
            ),
        )
    }

    private suspend fun ensureSnapshotLoaded() {
        if (snapshotLoaded || snapshotStore == null) return
        val loaded = withContext(MaaDispatchers.IO) {
            snapshotStore.load(nowMs = clock())
        }
        var dirty = false
        stateMutex.withLock {
            if (snapshotLoaded) return
            snapshotLoaded = true
            if (loaded != null) {
                diskEntriesCount = loaded.size
                dirty = loaded.size > SNAPSHOT_ENTRIES
                for (entry in loaded.takeLast(SNAPSHOT_ENTRIES)) {
                    if (!isPersistable(entry)) {
                        dirty = true
                        continue
                    }
                    val parsed = parseJsonElement(entry.dataJson)
                    val sanitized = parsed?.let(AggregatorListingParser::sanitizeReadJson)?.toString() ?: entry.dataJson
                    if (sanitized != entry.dataJson) dirty = true
                    val normalized = entry.copy(dataJson = sanitized)
                    memoryEntries[normalized.cacheKey] = MemoryCacheEntry(normalized, fromDisk = true)
                }
            }
            dirty = purgeExpiredWindowsLocked(clock()) || dirty
        }
        if (dirty) persistSnapshotNow()
    }

    private suspend fun persistSnapshotNow() {
        val store = snapshotStore ?: return
        val candidates = stateMutex.withLock {
            memoryEntries.values
                .asSequence()
                .map { it.payload }
                .filter(::isPersistable)
                .toList()
                .takeLast(SNAPSHOT_ENTRIES)
        }
        val bounded = ArrayList<CachedRawPayload>(candidates.size)
        var approxBytes = 2
        for (entry in candidates.asReversed()) {
            val encodedSize = entry.dataJson.toByteArray(Charsets.UTF_8).size +
                entry.cacheKey.toByteArray(Charsets.UTF_8).size + 256
            if (approxBytes + encodedSize > SNAPSHOT_MAX_BYTES) continue
            bounded.add(entry)
            approxBytes += encodedSize
        }
        bounded.reverse()
        val saved = withContext(MaaDispatchers.IO) {
            store.save(bounded, nowMs = clock())
        }
        if (saved) {
            stateMutex.withLock { diskEntriesCount = bounded.size }
        }
    }

    private fun storeMemoryEntryLocked(n: NormalizedFetch, payload: CachedRawPayload): Boolean {
        memoryEntries[n.cacheKey] = MemoryCacheEntry(payload, fromDisk = false)
        if (n.endpoint == AggregatorEndpoint.SHOP_ITEM_CATALOG) {
            val catalogKeys = memoryEntries.entries
                .filter { it.value.payload.endpoint == AggregatorEndpoint.SHOP_ITEM_CATALOG }
                .map { it.key }
            var excess = catalogKeys.size - CATALOG_CAPACITY
            var idx = 0
            while (excess > 0 && idx < catalogKeys.size) {
                memoryEntries.remove(catalogKeys[idx++])
                excess -= 1
            }
        }
        while (memoryEntries.size > MEMORY_CAPACITY) {
            val eldest = memoryEntries.keys.firstOrNull() ?: break
            memoryEntries.remove(eldest)
        }
        return payload.syncSource != AggregatorSyncSource.NETWORK_304 && isPersistable(payload)
    }

    private fun purgeExpiredWindowsLocked(nowMs: Long): Boolean {
        var dirty = false
        val windowedEndpoints = listOf(
            AggregatorEndpoint.SHOP_ITEMS,
            AggregatorEndpoint.VEGETABLE_PRICES,
            AggregatorEndpoint.VEGETABLE_PRESET,
            AggregatorEndpoint.VEGETABLE_EXPORT,
        )
        val iter = memoryEntries.entries.iterator()
        while (iter.hasNext()) {
            val (key, entry) = iter.next()
            val ep = entry.payload.endpoint
            if (ep == AggregatorEndpoint.WANTED_OFFERS || ep == AggregatorEndpoint.MY_POSTS) {
                iter.remove()
                dirty = true
                continue
            }
            if (ep in windowedEndpoints) {
                val src = when {
                    key.startsWith("gameta_us:") -> AggregatorSource.GAMETA_US
                    key.startsWith("gameta_eu:") -> AggregatorSource.GAMETA_EU
                    key.startsWith("gameta_asia:") -> AggregatorSource.GAMETA_ASIA
                    key.startsWith("gameta_cht:") -> AggregatorSource.GAMETA_CHT
                    else -> AggregatorSource.CN
                }
                val expected = AggregatorClock.windowKey(ep, nowMs, src)
                if (entry.payload.windowKey != expected) {
                    iter.remove()
                    dirty = true
                }
            }
        }
        return dirty
    }

    private fun isPersistable(payload: CachedRawPayload): Boolean {
        if (payload.endpoint == AggregatorEndpoint.WANTED_OFFERS ||
            payload.endpoint == AggregatorEndpoint.MY_POSTS ||
            payload.endpoint == AggregatorEndpoint.SHOP_ITEM_CATALOG
        ) {
            return false
        }
        val sep = payload.cacheKey.indexOf(':')
        if (sep <= 0) return false
        val head = payload.cacheKey.substring(0, sep)
        if (head != payload.endpoint.wireId) return false
        val queryJson = payload.cacheKey.substring(sep + 1)
        val queryObj = parseJsonObject(queryJson) ?: return false
        if (queryObj.containsKey("search") || queryObj.containsKey("cursor") || queryObj.containsKey("offset")) {
            return false
        }
        val page = queryObj.numInt("page")
        return page == null || page <= 2
    }

    private fun gametaKindGenerationLocked(kind: GametaRawKind): Pair<Long, Long> {
        val epGen = when (kind) {
            GametaRawKind.MARKET ->
                (endpointGenerations[AggregatorEndpoint.VEGETABLE_PRESET] ?: 0L) +
                    (endpointGenerations[AggregatorEndpoint.VEGETABLE_PRICES] ?: 0L) +
                    (endpointGenerations[AggregatorEndpoint.VEGETABLE_EXPORT] ?: 0L)
            GametaRawKind.GLENN_CATALOG, GametaRawKind.GLENN_ITEM ->
                endpointGenerations[AggregatorEndpoint.SHOP_ITEMS] ?: 0L
            GametaRawKind.LISTINGS ->
                endpointGenerations[AggregatorEndpoint.CONSIGNMENT_ITEMS] ?: 0L
            GametaRawKind.REQUESTS ->
                endpointGenerations[AggregatorEndpoint.WANTED_ITEMS] ?: 0L
        }
        return globalGeneration to epGen
    }

    private fun backoffFor(source: AggregatorSource): BackoffTracker =
        if (source == AggregatorSource.CN) cnBackoff else gametaBackoff

    private fun fallbackOrError(cached: MemoryCacheEntry?, error: AggregatorError): RawFetchOutcome {
        return if (cached != null) {
            RawFetchOutcome(
                payload = cached.payload.copy(
                    syncSource = AggregatorSyncSource.STALE_FALLBACK,
                    stale = true,
                    degradedReason = error.message,
                    upstreamStatus = error.httpStatus,
                ),
            )
        } else {
            RawFetchOutcome(payload = null, error = error)
        }
    }

    private fun encodePaginatedItems(page: PaginatedListings): JsonObject = buildJsonObject {
        put("_normalized", true)
        put(
            "items",
            buildJsonArray {
                for (item in page.items) {
                    val encoded = AppJson.DefaultEncoded.encodeToString(item)
                    add(AppJson.Lenient.parseToJsonElement(encoded))
                }
            },
        )
        put(
            "pagination",
            buildJsonObject {
                put("page", page.page)
                put("limit", page.limit)
                put("total", page.total)
                put("totalPages", page.totalPages)
            },
        )
    }

    private fun buildMyPostsTokenGroups(
        owned: Map<AggregatorChannel, Map<String, String>>,
    ): Map<String, List<String>> {
        val groups = linkedMapOf(
            "tickets" to ArrayList<String>(),
            "shop" to ArrayList<String>(),
            "wanted" to ArrayList<String>(),
            "consignment" to ArrayList<String>(),
            "featuredFlowers" to ArrayList<String>(),
        )
        for (channel in AggregatorChannel.entries) {
            val list = groups.getValue(channel.tokenGroup)
            for (raw in owned[channel].orEmpty().values) {
                val clean = raw.trim()
                if (clean.isEmpty() || clean.length > MAX_TOKEN_LENGTH) continue
                if (clean !in list) list.add(clean)
            }
        }
        return groups.mapValues { (_, list) ->
            if (list.size > MY_POSTS_TOKENS_PER_GROUP) list.takeLast(MY_POSTS_TOKENS_PER_GROUP) else list
        }
    }

    private fun normalizeCnBody(
        endpoint: AggregatorEndpoint,
        raw: JsonElement,
    ): Result<JsonElement> {
        val rootObj = raw as? JsonObject
        if ((rootObj?.get("success") as? JsonPrimitive)?.booleanOrNull == false) {
            return Result.failure(AggregatorException(upstreamError(502, 15_000L)))
        }
        val sanitized = AggregatorListingParser.sanitizeReadJson(raw)
        val sanitizedObj = sanitized as? JsonObject
        if (endpoint == AggregatorEndpoint.VEGETABLE_PRESET) {
            val dataEl = sanitizedObj?.get("data")
            val crops = when {
                dataEl is JsonArray -> dataEl
                dataEl is JsonObject && dataEl["crops"] is JsonArray -> dataEl["crops"]!!
                else -> JsonArray(emptyList())
            }
            val locked = (sanitizedObj?.get("locked") as? JsonPrimitive)?.booleanOrNull
                ?: ((dataEl as? JsonObject)?.get("locked") as? JsonPrimitive)?.booleanOrNull
                ?: false
            return Result.success(
                buildJsonObject {
                    put("crops", crops)
                    put("locked", locked)
                },
            )
        }
        val data = sanitizedObj?.get("data") ?: sanitized
        if (endpoint == AggregatorEndpoint.VEGETABLE_PRICES && data is JsonObject) {
            val copy = LinkedHashMap(data)
            if (!copy.containsKey("items") && copy.containsKey("tickets")) {
                copy["items"] = copy.getValue("tickets")
            }
            copy.remove("tickets")
            return Result.success(JsonObject(copy))
        }
        return Result.success(data)
    }

    private fun filterCnWindowItems(
        endpoint: AggregatorEndpoint,
        data: JsonElement,
        nowMs: Long,
    ): JsonElement {
        if (endpoint != AggregatorEndpoint.SHOP_ITEMS && endpoint != AggregatorEndpoint.VEGETABLE_PRICES) {
            return data
        }
        val obj = data as? JsonObject ?: return data
        val itemsArr = obj["items"] as? JsonArray ?: return data
        val startMs = AggregatorClock.windowStartMs(endpoint, nowMs, AggregatorSource.CN)
        val filtered = itemsArr.filter { el ->
            val itemObj = el as? JsonObject ?: return@filter true
            val ts = AggregatorListingParser.parseSiteTimeMs(itemObj.str("published_at"))
                ?: AggregatorListingParser.parseSiteTimeMs(itemObj.str("created_at"))
            ts == null || ts >= startMs
        }
        val removed = itemsArr.size - filtered.size
        if (removed <= 0) return data
        val next = LinkedHashMap(obj)
        next["items"] = JsonArray(filtered)
        val pagination = obj["pagination"] as? JsonObject
        if (pagination != null) {
            val nextPage = LinkedHashMap(pagination)
            val total = ((pagination.numInt("total") ?: itemsArr.size) - removed).coerceAtLeast(0)
            nextPage["total"] = JsonPrimitive(total)
            val limit = pagination.numInt("limit") ?: 0
            if (limit > 0) {
                nextPage["totalPages"] = JsonPrimitive((total + limit - 1) / limit)
            }
            next["pagination"] = JsonObject(nextPage)
        }
        return JsonObject(next)
    }

    private fun parseExportBody(rawText: String): Result<JsonElement> {
        val parsed = parseJsonElement(rawText) as? JsonObject
            ?: return Result.success(buildJsonObject { put("text", rawText) })
        if ((parsed["success"] as? JsonPrimitive)?.booleanOrNull == false) {
            return Result.failure(AggregatorException(upstreamError(502, 0L)))
        }
        val dataEl = parsed["data"]
        val text = ((dataEl as? JsonObject)?.str("text")?.takeIf(String::isNotEmpty))
            ?: parsed.str("text").takeIf(String::isNotEmpty)
            ?: ((dataEl as? JsonPrimitive)?.takeIf { it.isString }?.content)
            ?: return Result.failure(AggregatorException(upstreamError(502, 0L)))
        return Result.success(buildJsonObject { put("text", text) })
    }

    private fun invalidMutation(action: AggregatorMutationAction, message: String): AggregatorMutationResult =
        AggregatorMutationResult(
            ok = false,
            action = action,
            error = AggregatorError(AggregatorErrorCode.INVALID_REQUEST, message, httpStatus = 400),
        )

    private fun validateStarCode(raw: String): String? {
        val norm = normalizeStarCode(raw)
        return norm.takeIf(::isValidStarCode)
    }

    private fun validateOptionalUid(raw: String): String? {
        val clean = raw.trim()
        return if (isValidGameUid(clean)) clean else null
    }

    private fun validateOptionalText(raw: String, maxCodePoints: Int): String? {
        val clean = raw.trim()
        return if (clean.codePointCount(0, clean.length) <= maxCodePoints) clean else null
    }

    private fun validateToken(raw: String): String? {
        val clean = raw.trim()
        return clean.takeIf { it.isNotEmpty() && it.length <= MAX_TOKEN_LENGTH }
    }

    private fun classifyTransportError(e: Throwable): AggregatorError {
        if (e is AggregatorException) return e.error
        if (e is ResponseTooLargeException) {
            return AggregatorError(AggregatorErrorCode.RESPONSE_TOO_LARGE, "Response exceeded size limit", httpStatus = 502)
        }
        var cur: Throwable? = e
        while (cur != null) {
            when (cur) {
                is SocketTimeoutException -> return AggregatorError(AggregatorErrorCode.NETWORK_TIMEOUT, "NETWORK_TIMEOUT", httpStatus = 503)
                is UnknownHostException -> return AggregatorError(AggregatorErrorCode.NETWORK_DNS, "NETWORK_DNS", httpStatus = 503)
                is SSLException -> return AggregatorError(AggregatorErrorCode.NETWORK_TLS, "NETWORK_TLS", httpStatus = 503)
                is ConnectException -> {
                    val detail = cur.message.orEmpty().lowercase(Locale.ROOT)
                    val code = if ("refused" in detail) AggregatorErrorCode.NETWORK_REFUSED else AggregatorErrorCode.NETWORK_CONNECT
                    return AggregatorError(code, code.name, httpStatus = 503)
                }
            }
            cur = cur.cause
        }
        return AggregatorError(AggregatorErrorCode.NETWORK_INTERRUPTED, "NETWORK_INTERRUPTED", httpStatus = 503)
    }

    private fun extractError(e: Throwable?): AggregatorError = when (e) {
        is AggregatorException -> e.error
        null -> upstreamError(503, 0L)
        else -> classifyTransportError(e)
    }

    private fun upstreamError(status: Int, retryAfterMs: Long): AggregatorError = AggregatorError(
        code = if (status == 429) AggregatorErrorCode.RATE_LIMITED else AggregatorErrorCode.UPSTREAM_UNAVAILABLE,
        message = "Aggregator upstream unavailable ($status)",
        retryAfterMs = retryAfterMs,
        httpStatus = if (status == 429) 429 else 502,
    )

    private fun rejectedError(status: Int): AggregatorError {
        if (status == 429 || status >= 500) return upstreamError(status, 0L)
        return AggregatorError(
            code = AggregatorErrorCode.MUTATION_REJECTED,
            message = "Operation rejected ($status)",
            httpStatus = if (status in 400..499) status else 502,
        )
    }

    internal fun parseRetryAfterMs(raw: String?, nowMs: Long): Long {
        val text = raw?.trim().orEmpty()
        if (text.isEmpty()) return 0L
        text.toLongOrNull()?.let { secs ->
            return secs.coerceIn(0L, MAX_RETRY_AFTER_MS / 1000L) * 1000L
        }
        return runCatching {
            val dt = ZonedDateTime.parse(text, DateTimeFormatter.RFC_1123_DATE_TIME)
            (dt.toInstant().toEpochMilli() - nowMs).coerceIn(0L, MAX_RETRY_AFTER_MS)
        }.getOrDefault(0L)
    }

    private fun cacheKeyMatchesEndpoint(key: String, endpoint: AggregatorEndpoint): Boolean {
        val prefix = "${endpoint.wireId}:"
        if (key.startsWith(prefix)) return true
        val sep = key.indexOf(':')
        return sep > 0 && key.substring(sep + 1).startsWith(prefix)
    }

    private fun isCacheSource(source: AggregatorSyncSource): Boolean =
        source == AggregatorSyncSource.MEMORY_CACHE || source == AggregatorSyncSource.DISK_CACHE

    private fun encodeQueryMap(map: Map<String, String>): String = buildJsonObject {
        for ((k, v) in map) put(k, v)
    }.toString()

    private fun parseJsonElement(raw: String): JsonElement? =
        runCatching { AppJson.Lenient.parseToJsonElement(raw) }.getOrNull()

    private fun parseJsonObject(raw: String): JsonObject? =
        parseJsonElement(raw) as? JsonObject

    private fun boundText(raw: String, maxCodePoints: Int): String {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return ""
        val count = trimmed.codePointCount(0, trimmed.length)
        if (count <= maxCodePoints) return trimmed
        val endIdx = trimmed.offsetByCodePoints(0, maxCodePoints)
        return trimmed.substring(0, endIdx)
    }

    private class AggregatorException(val error: AggregatorError) : Exception(error.message)

    companion object {
        const val CN_ORIGIN: String = "https://xbgd.sanha2333.cn"
        const val COOLDOWN_MS: Long = 8_000L
        const val MAX_RETRY_AFTER_MS: Long = 5 * 60_000L
        const val MAX_RESPONSE_BYTES: Int = 16 * 1024 * 1024
        const val MEMORY_CAPACITY: Int = 120
        const val CATALOG_CAPACITY: Int = 32
        const val SNAPSHOT_ENTRIES: Int = 32
        const val SNAPSHOT_MAX_BYTES: Int = 1536 * 1024
        const val MAX_UPSTREAM_CONCURRENCY: Int = 2
        const val MAX_PAGE: Int = 1000
        const val DEFAULT_MAX_LIMIT: Int = 50
        const val MAX_TOKEN_LENGTH: Int = 512
        const val MY_POSTS_TOKENS_PER_GROUP: Int = 200
        const val SNAPSHOT_FILE_NAME: String = "aggregator_snapshot.json"

        private val ALLOWED_VEG_SORTS: Set<String> = setOf("price", "created_at")
        private val ALLOWED_ORDERS: Set<String> = setOf("desc", "asc")
        private val ALLOWED_SHOP_FILTERS: Set<String> = setOf(
            "cat", "sub", "type", "color", "material", "style", "quality",
        )
    }
}
