package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.config.GameServerPackageResolver
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.time.Instant
import java.time.LocalDateTime
import java.time.OffsetDateTime
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull

/**
 * 聚合站数据源：国服独立聚合站（可读写）与 Gameta 国际服 4 大区（只读聚合）。
 */
@Serializable
enum class AggregatorSource(
    val wireId: String,
    val gametaServer: String?,
    val utcOffsetHours: Int,
    val isWritable: Boolean,
) {
    CN("cn", null, 8, true),
    GAMETA_ASIA("gameta_asia", "asia", 8, false),
    GAMETA_US("gameta_us", "us", -5, false),
    GAMETA_EU("gameta_eu", "eu", 1, false),
    GAMETA_CHT("gameta_cht", "cht", 8, false),
    ;

    val isGameta: Boolean get() = gametaServer != null

    val supportedChannels: List<AggregatorChannel>
        get() = if (isGameta) {
            listOf(
                AggregatorChannel.SHOP,
                AggregatorChannel.VEGETABLE_PRICE,
                AggregatorChannel.CONSIGNMENT,
                AggregatorChannel.WANTED,
            )
        } else {
            AggregatorChannel.entries
        }

    fun supportsChannel(channel: AggregatorChannel): Boolean = channel in supportedChannels

    companion object {
        fun fromWireId(raw: String?): AggregatorSource {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wireId == normalized } ?: CN
        }

        /** 根据游戏客户端包名推导默认聚合站数据源（官服/B服 -> 国服，国际服 -> 指定 Gameta 区服）。 */
        fun fromGamePackage(
            packageName: String?,
            preferredGlobalSource: AggregatorSource = GAMETA_ASIA,
        ): AggregatorSource {
            val pkg = GameServerPackageResolver.normalizePackageName(packageName) ?: return CN
            return when (pkg) {
                GameServerPackageResolver.GLOBAL_GAME_PACKAGE ->
                    if (preferredGlobalSource.isGameta) preferredGlobalSource else GAMETA_ASIA
                GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
                GameServerPackageResolver.BILIBILI_GAME_PACKAGE,
                -> CN
                else -> if (pkg.contains("hoyoverse", ignoreCase = true)) {
                    if (preferredGlobalSource.isGameta) preferredGlobalSource else GAMETA_ASIA
                } else {
                    CN
                }
            }
        }

        /** 根据全局 `Game_ClientServer` 选项值解析数据源。 */
        fun fromServerCase(
            serverCase: String?,
            customPackage: String? = null,
            preferredGlobalSource: AggregatorSource = GAMETA_ASIA,
        ): AggregatorSource {
            val pkg = GameServerPackageResolver.resolveServerCase(serverCase, customPackage)
            return fromGamePackage(pkg, preferredGlobalSource)
        }
    }
}

/** 聚合站全部 11 个后端端点契约（与 PC Rust `maapetit-aggregator` 1:1 对齐）。 */
@Serializable
enum class AggregatorEndpoint(
    val wireId: String,
    val cnPath: String,
    val defaultTtlMs: Long,
) {
    SHOP_ITEMS("shop_items", "/api/shop/shop/items", 120_000L),
    SHOP_HOT("shop_hot", "/api/shop/shop/items/hot", 600_000L),
    SHOP_ITEM_CATALOG("shop_item_catalog", "/api/shop/item-catalog/search", 300_000L),
    VEGETABLE_PRESET("vegetable_preset", "/api/admin/vegetable-preset/public", 900_000L),
    VEGETABLE_PRICES("vegetable_prices", "/api/tickets", 90_000L),
    VEGETABLE_EXPORT("vegetable_export", "/api/tickets/vegetable-prices/export", 30_000L),
    FEATURED_FLOWERS("featured_flowers", "/api/featured-flowers", 180_000L),
    CONSIGNMENT_ITEMS("consignment_items", "/api/shop/consignment/items", 180_000L),
    WANTED_ITEMS("wanted_items", "/api/shop/wanted/items", 180_000L),
    WANTED_OFFERS("wanted_offers", "/api/shop/wanted/items", 0L),
    MY_POSTS("my_posts", "/api/my-posts", 0L),
    ;

    companion object {
        fun fromWireId(raw: String?): AggregatorEndpoint? {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.wireId == normalized }
        }
    }
}

/** 聚合站 5 大频道枚举（顺序与页面页签保持一致）。 */
@Serializable
enum class AggregatorChannel(
    val wireId: String,
    val endpoint: AggregatorEndpoint,
    val tokenGroup: String,
) {
    SHOP("shop", AggregatorEndpoint.SHOP_ITEMS, "shop"),
    VEGETABLE_PRICE("vegetable_price", AggregatorEndpoint.VEGETABLE_PRICES, "tickets"),
    FEATURED_FLOWER("featured_flower", AggregatorEndpoint.FEATURED_FLOWERS, "featuredFlowers"),
    CONSIGNMENT("consignment", AggregatorEndpoint.CONSIGNMENT_ITEMS, "consignment"),
    WANTED("wanted", AggregatorEndpoint.WANTED_ITEMS, "wanted"),
    ;

    val supportsLike: Boolean
        get() = this != FEATURED_FLOWER

    val supportsDelist: Boolean
        get() = this != FEATURED_FLOWER

    val hasWindowReset: Boolean
        get() = this == SHOP || this == VEGETABLE_PRICE

    fun delistAction(): AggregatorMutationAction? = when (this) {
        SHOP -> AggregatorMutationAction.CLOSE_SHOP_ITEM
        VEGETABLE_PRICE -> AggregatorMutationAction.DELETE_VEGETABLE_PRICE
        FEATURED_FLOWER -> null
        CONSIGNMENT -> AggregatorMutationAction.DELETE_CONSIGNMENT_ITEM
        WANTED -> AggregatorMutationAction.CLOSE_WANTED_ITEM
    }

    fun windowKey(
        nowMs: Long = System.currentTimeMillis(),
        source: AggregatorSource = AggregatorSource.CN,
    ): String = AggregatorClock.windowKey(endpoint, nowMs, source)

    fun nextResetAtMs(
        nowMs: Long = System.currentTimeMillis(),
        source: AggregatorSource = AggregatorSource.CN,
    ): Long? = AggregatorClock.nextResetAtMs(endpoint, nowMs, source)

    companion object {
        fun fromWireId(raw: String?): AggregatorChannel? = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "shop", "gelian_shop" -> SHOP
            "vegetable_price" -> VEGETABLE_PRICE
            "featured_flower", "featured_flowers", "flower" -> FEATURED_FLOWER
            "consignment" -> CONSIGNMENT
            "wanted" -> WANTED
            else -> null
        }
    }
}

/** 聚合站全部 15 项写操作白名单（与 PC Rust `AggregatorAction` 一一对应）。 */
@Serializable
enum class AggregatorMutationAction(val wireId: String) {
    CREATE_SHOP_ITEMS_BATCH("create_shop_items_batch"),
    CLOSE_SHOP_ITEM("close_shop_item"),
    CREATE_VEGETABLE_PRICE("create_vegetable_price"),
    DELETE_VEGETABLE_PRICE("delete_vegetable_price"),
    CREATE_FEATURED_FLOWERS("create_featured_flowers"),
    CREATE_CONSIGNMENT_ITEMS_BATCH("create_consignment_items_batch"),
    DELETE_CONSIGNMENT_ITEM("delete_consignment_item"),
    MARK_CONSIGNMENT_SOLD_OUT("mark_consignment_sold_out"),
    CREATE_WANTED_ITEM("create_wanted_item"),
    CLOSE_WANTED_ITEM("close_wanted_item"),
    OFFER_WANTED_HELP("offer_wanted_help"),
    WITHDRAW_WANTED_OFFER("withdraw_wanted_offer"),
    CLAIM_WANTED_OFFER("claim_wanted_offer"),
    LIKE_ITEM("like_item"),
    TRACK_SHOP_HOT_KEYWORD("track_shop_hot_keyword"),
}

/** 数据来源标识（内存缓存 / 磁盘快照 / 实时网络 / 304 复用 / 过期兜底）。 */
@Serializable
enum class AggregatorSyncSource(val wireId: String) {
    MEMORY_CACHE("memory_cache"),
    DISK_CACHE("disk_cache"),
    NETWORK_FRESH("network_fresh"),
    NETWORK_304("network_304"),
    STALE_FALLBACK("stale_fallback"),
}

/** 结构化错误码（禁止向 UI 或日志透出原始 URL、请求参数或上游任意正文）。 */
@Serializable
enum class AggregatorErrorCode {
    INVALID_REQUEST,
    RATE_LIMITED,
    UPSTREAM_UNAVAILABLE,
    MUTATION_REJECTED,
    WINDOW_RESET,
    NETWORK_TIMEOUT,
    NETWORK_CONNECT,
    NETWORK_DNS,
    NETWORK_TLS,
    NETWORK_REFUSED,
    NETWORK_INTERRUPTED,
    RESPONSE_TOO_LARGE,
    PARSE_ERROR,
    UNSUPPORTED_SOURCE,
    NO_CLIENT_TOKEN,
}

@Serializable
data class AggregatorError(
    val code: AggregatorErrorCode,
    val message: String,
    val retryAfterMs: Long = 0L,
    val httpStatus: Int? = null,
)

/** 单条作物收购价记录（可选携带 Gameta 溢价百分比 `pct`）。 */
@Serializable
data class CropPriceEntry(
    val crop: String,
    val price: Double,
    val pct: Double? = null,
) {
    val priceInt: Int get() = price.toInt()

    /** 相对于图鉴基础收购价的溢价倍率（例如 48 / 24 = 2.0）。 */
    val premiumMultiplier: Double
        get() = if (pct != null && pct.isFinite() && pct > 0.0) {
            pct / 100.0
        } else {
            val base = AggregatorDataCatalog.cropBasePrice(crop).toDouble()
            if (base > 0.0) price / base else 1.0
        }
}

/**
 * 统一跨源（CN + Gameta 4 服）的聚合站条目模型。
 *
 * 屏蔽上游 snake_case / camelCase 差异，确保 UI、购物清单反查与价格提醒共享单一读口径。
 */
@Serializable
data class AggregatorListingItem(
    val id: String,
    val channel: AggregatorChannel,
    val itemName: String = "",
    val itemCount: Int = 1,
    val price: Double? = null,
    val catalogPrice: Double? = null,
    val starCode: String = "",
    val authorName: String = "",
    val authorUid: String = "",
    val flower: String = "",
    val title: String = "",
    val notes: String = "",
    val status: String = "active",
    val likes: Int = 0,
    val offerCount: Int = 0,
    val sellerCount: Int? = null,
    val sellerPreviews: List<AggregatorListingItem> = emptyList(),
    val cropPrices: List<CropPriceEntry> = emptyList(),
    val createdAt: String = "",
    val publishedAt: String = "",
    val listedAtMs: Long? = null,
    val catalogCategory: String = "",
    val catalogSubcategory: String = "",
    val catalogItemType: String = "",
    val catalogColors: List<String> = emptyList(),
    val catalogMaterials: List<String> = emptyList(),
    val catalogStyles: List<String> = emptyList(),
    val catalogQuality: String = "",
    val catalogSet: String = "",
    val isGametaCatalogSummary: Boolean = false,
    val sourceType: String? = null,
) {
    val isStillOpen: Boolean
        get() = AggregatorListingParser.isStillOpenStatus(status)

    val displayPrice: Double?
        get() = price ?: catalogPrice

    val primaryCropPrice: CropPriceEntry?
        get() = cropPrices.maxByOrNull { it.price }

    val likeKey: String
        get() = "${channel.wireId}:${id.take(128)}"

    val effectiveSellerCount: Int
        get() = sellerCount ?: when {
            sellerPreviews.isNotEmpty() -> sellerPreviews.size
            starCode.isNotBlank() -> 1
            else -> 0
        }
}

/** 单次频道拉取结果（含分页、缓存/过期标记、8 秒冷却与可选结构化错误）。 */
data class AggregatorFeedResult(
    val channel: AggregatorChannel,
    val source: AggregatorSource,
    val items: List<AggregatorListingItem> = emptyList(),
    val page: Int = 1,
    val limit: Int = 24,
    val total: Int = items.size,
    val totalPages: Int = if (total == 0) 0 else (total + limit.coerceAtLeast(1) - 1) / limit.coerceAtLeast(1),
    val hasMore: Boolean = page < totalPages,
    val nextCursor: String? = null,
    val grouped: Boolean = false,
    val syncSource: AggregatorSyncSource = AggregatorSyncSource.NETWORK_FRESH,
    val fromCache: Boolean = syncSource == AggregatorSyncSource.MEMORY_CACHE ||
        syncSource == AggregatorSyncSource.DISK_CACHE,
    val stale: Boolean = false,
    val degradedReason: String? = null,
    val fetchedAtMs: Long = 0L,
    val expiresAtMs: Long = 0L,
    val cooldownUntilMs: Long = 0L,
    val windowKey: String = "",
    val upstreamStatus: Int? = null,
    val error: AggregatorError? = null,
) {
    val isSuccess: Boolean get() = error == null

    fun cooldownRemainingMs(nowMs: Long = System.currentTimeMillis()): Long =
        (cooldownUntilMs - nowMs).coerceAtLeast(0L)
}

/** 格连商店查询模式（逐条帖子 / 按商品分组聚合 / 按商品分页反查卖家星码）。 */
sealed interface ShopQueryMode {
    data object Listings : ShopQueryMode

    data class Products(
        val filters: Map<String, String> = emptyMap(),
    ) : ShopQueryMode

    data class Sellers(
        val itemName: String,
        val offset: Int = 0,
    ) : ShopQueryMode
}

/** 频道分页拉取参数。 */
data class AggregatorFeedQuery(
    val channel: AggregatorChannel,
    val source: AggregatorSource = AggregatorSource.CN,
    val page: Int = 1,
    val limit: Int? = null,
    val search: String = "",
    val crop: String = "",
    val flower: String = "",
    val sort: String = "price",
    val order: String = "desc",
    val habitat: Boolean = false,
    val cursor: String? = null,
    val shopQuery: ShopQueryMode = ShopQueryMode.Listings,
    val forceRefresh: Boolean = false,
)

@Serializable
data class AggregatorPublishIdentity(
    val starCode: String = "",
    val authorName: String = "",
    val authorUid: String = "",
)

data class VegetablePricePublishInput(
    val starCode: String,
    val authorName: String = "",
    val gameUid: String = "",
    val cropName: String,
    val price: Int,
    val note: String = "",
)

data class FeaturedFlowerPublishInput(
    val flower: String,
    val starCode: String,
)

data class ConsignmentItemPublishInput(
    val itemName: String,
    val itemCount: Int = 1,
)

data class ShopHotKeyword(
    val keyword: String,
    val count: Int,
)

data class ShopHotCopied(
    val itemName: String,
    val starCode: String,
    val count: Int,
)

data class ShopHotResult(
    val searched: List<ShopHotKeyword> = emptyList(),
    val copied: List<ShopHotCopied> = emptyList(),
    val fromCache: Boolean = false,
    val error: AggregatorError? = null,
)

data class ShopCatalogSearchHit(
    val id: String,
    val itemName: String,
    val usageCount: Int = 0,
)

data class VegetablePresetResult(
    val crops: List<String> = AggregatorDataCatalog.DEFAULT_VEGETABLE_CROPS,
    val locked: Boolean = false,
    val fromCache: Boolean = false,
    val error: AggregatorError? = null,
)

data class VegetableExportResult(
    val text: String = "",
    val fromCache: Boolean = false,
    val error: AggregatorError? = null,
)

data class ShopSellerPageResult(
    val itemName: String,
    val sellers: List<AggregatorListingItem> = emptyList(),
    val offset: Int = 0,
    val total: Int = 0,
    val nextOffset: Int? = null,
    val error: AggregatorError? = null,
)

data class OwnedPostTokenEntry(
    val id: String,
    val ownerToken: String,
)

data class AggregatorMyPost(
    val key: String,
    val channel: AggregatorChannel,
    val id: String,
    val name: String,
    val crops: List<String> = emptyList(),
    val count: Int? = null,
    val status: String = "active",
    val ended: Boolean = false,
    val pending: Boolean = false,
    val createdAt: String = "",
    val starCode: String = "",
    val ownerToken: String? = null,
)

data class AggregatorMutationResult(
    val ok: Boolean,
    val action: AggregatorMutationAction,
    val upstreamStatus: Int? = null,
    val ownerToken: String? = null,
    val createdIds: List<String> = emptyList(),
    val createdOwnerEntries: List<OwnedPostTokenEntry> = emptyList(),
    val wantedMatches: List<AggregatorListingItem> = emptyList(),
    val error: AggregatorError? = null,
)

data class AggregatorCacheStatus(
    val memoryEntries: Int,
    val diskEntries: Int,
    val inFlightRequests: Int,
    val backoffUntilMs: Long?,
    val totalUpstreamRequests: Long,
    val totalCacheHits: Long,
    val totalNotModifiedHits: Long,
)

/**
 * 服务器刷新窗口时钟（纯整数欧几里得除法，精确对齐 PC `lib.rs::market_window` 与 `gameClock.ts`）。
 *
 * - 格连商店：按服务器当地时区每日 `06:00` 刷新，窗口键格式 `YYYY-MM-DD`；
 * - 今日菜价：按服务器当地时区每日 `12:00` / `20:00` 刷新，窗口键格式 `YYYY-MM-DD#12` 或 `YYYY-MM-DD#20`；
 * - 其余频道不按固定时段清空，返回空串。
 */
object AggregatorClock {
    private const val HOUR_MS: Long = 3_600_000L
    private const val DAY_MS: Long = 86_400_000L
    private val DAY_FORMATTER: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd", Locale.US)
    private val HOUR_FORMATTER: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd'#'HH", Locale.US)

    fun windowStartMs(
        endpoint: AggregatorEndpoint,
        nowMs: Long = System.currentTimeMillis(),
        source: AggregatorSource = AggregatorSource.CN,
    ): Long {
        val offsetMs = source.utcOffsetHours.toLong() * HOUR_MS
        val local = nowMs + offsetMs
        val day = Math.floorDiv(local, DAY_MS) * DAY_MS
        val hour = Math.floorMod(local, DAY_MS) / HOUR_MS
        val localStart = when (endpoint) {
            AggregatorEndpoint.SHOP_ITEMS ->
                day + 6L * HOUR_MS - if (hour < 6L) DAY_MS else 0L
            AggregatorEndpoint.VEGETABLE_PRICES,
            AggregatorEndpoint.VEGETABLE_PRESET,
            AggregatorEndpoint.VEGETABLE_EXPORT,
            -> when {
                hour >= 20L -> day + 20L * HOUR_MS
                hour >= 12L -> day + 12L * HOUR_MS
                else -> day - DAY_MS + 20L * HOUR_MS
            }
            else -> return 0L
        }
        return localStart - offsetMs
    }

    fun windowKey(
        endpoint: AggregatorEndpoint,
        nowMs: Long = System.currentTimeMillis(),
        source: AggregatorSource = AggregatorSource.CN,
    ): String {
        val start = windowStartMs(endpoint, nowMs, source)
        if (start == 0L) return ""
        val serverZone = ZoneOffset.ofHours(source.utcOffsetHours)
        val dt = Instant.ofEpochMilli(start).atOffset(serverZone)
        return if (endpoint == AggregatorEndpoint.SHOP_ITEMS) {
            DAY_FORMATTER.format(dt)
        } else {
            HOUR_FORMATTER.format(dt)
        }
    }

    fun nextResetAtMs(
        endpoint: AggregatorEndpoint,
        nowMs: Long = System.currentTimeMillis(),
        source: AggregatorSource = AggregatorSource.CN,
    ): Long? {
        val offsetMs = source.utcOffsetHours.toLong() * HOUR_MS
        val local = nowMs + offsetMs
        val day = Math.floorDiv(local, DAY_MS) * DAY_MS
        val hour = Math.floorMod(local, DAY_MS) / HOUR_MS
        val nextLocal = when (endpoint) {
            AggregatorEndpoint.SHOP_ITEMS ->
                if (hour < 6L) day + 6L * HOUR_MS else day + DAY_MS + 6L * HOUR_MS
            AggregatorEndpoint.VEGETABLE_PRICES,
            AggregatorEndpoint.VEGETABLE_PRESET,
            AggregatorEndpoint.VEGETABLE_EXPORT,
            -> when {
                hour < 12L -> day + 12L * HOUR_MS
                hour < 20L -> day + 20L * HOUR_MS
                else -> day + DAY_MS + 12L * HOUR_MS
            }
            else -> return null
        }
        return nextLocal - offsetMs
    }
}

/**
 * 聚合站响应 JSON 解析与安全净化工具（零中文字面量，中文词典统一委托 [AggregatorDataCatalog]）。
 */
object AggregatorListingParser {

    private val OVER_STATUSES: Set<String> = setOf(
        "closed",
        "fulfilled",
        "sold_out",
        "sold",
        "completed",
        "rejected",
        "deleted",
        "expired",
    )

    private val STATUS_SEP_REGEX: Regex = Regex("[\\s-]+")
    private val SAFE_ID_REGEX: Regex = Regex("^[A-Za-z0-9_-]{1,64}$")
    private val HAS_ZONE_REGEX: Regex = Regex("(?:Z|[+-]\\d{2}:?\\d{2})$", RegexOption.IGNORE_CASE)
    private val CN_OFFSET: ZoneOffset = ZoneOffset.ofHours(8)
    private val LOCAL_FMT_SPACE: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss", Locale.US)
    private val LOCAL_FMT_ISO: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd'T'HH:mm:ss", Locale.US)

    fun isSafeResourceId(id: String): Boolean = SAFE_ID_REGEX.matches(id)

    fun isStillOpenStatus(status: String?): Boolean {
        val norm = status?.trim()?.lowercase(Locale.ROOT)?.replace(STATUS_SEP_REGEX, "_").orEmpty()
        if (norm.isEmpty()) return true
        return norm !in OVER_STATUSES
    }

    /** 解析站点时间字符串（RFC 3339 或缺省 UTC+8 本地格式）为 epoch 毫秒。 */
    fun parseSiteTimeMs(raw: String?): Long? {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return null
        if (HAS_ZONE_REGEX.containsMatchIn(trimmed)) {
            runCatching { OffsetDateTime.parse(trimmed.replace(' ', 'T')).toInstant().toEpochMilli() }
                .getOrNull()?.let { return it }
            runCatching { Instant.parse(trimmed.replace(' ', 'T')).toEpochMilli() }
                .getOrNull()?.let { return it }
        }
        val withoutFraction = trimmed.substringBefore('.')
        runCatching { LocalDateTime.parse(withoutFraction, LOCAL_FMT_SPACE).toInstant(CN_OFFSET).toEpochMilli() }
            .getOrNull()?.let { return it }
        runCatching { LocalDateTime.parse(withoutFraction, LOCAL_FMT_ISO).toInstant(CN_OFFSET).toEpochMilli() }
            .getOrNull()?.let { return it }
        return null
    }

    /** 递归剥离 GET 响应中任意 `*token` 字段，防止服务端异常回传凭据污染缓存与状态。 */
    fun sanitizeReadJson(element: JsonElement): JsonElement = when (element) {
        is JsonObject -> {
            val out = LinkedHashMap<String, JsonElement>(element.size)
            for ((k, v) in element) {
                val lower = k.lowercase(Locale.ROOT)
                if (lower == "ownertoken" || lower.endsWith("_token") || lower.endsWith("token")) {
                    continue
                }
                out[k] = sanitizeReadJson(v)
            }
            JsonObject(out)
        }
        is JsonArray -> JsonArray(element.map(::sanitizeReadJson))
        else -> element
    }

    /** 写操作响应脱敏：仅在创建类操作允许保留 `ownerToken`，其余 `*token` 一律剔除。 */
    fun sanitizeWriteJson(element: JsonElement, allowOwnerToken: Boolean): JsonElement = when (element) {
        is JsonObject -> {
            val out = LinkedHashMap<String, JsonElement>(element.size)
            for ((k, v) in element) {
                val isToken = k.lowercase(Locale.ROOT).endsWith("token")
                if (isToken && !(allowOwnerToken && k == "ownerToken")) continue
                out[k] = sanitizeWriteJson(v, allowOwnerToken)
            }
            JsonObject(out)
        }
        is JsonArray -> JsonArray(element.map { sanitizeWriteJson(it, allowOwnerToken) })
        else -> element
    }

    /** 解析多值商品标签串（例如 `"|白色|橙色|"` 或 `"木制、布艺"`），保序去重。 */
    fun parseMultiTags(primary: String?, fallback: String? = null): List<String> {
        val seen = LinkedHashSet<String>()
        fun ingest(raw: String?) {
            if (raw.isNullOrBlank()) return
            for (part in raw.split(AggregatorDataCatalog.MULTI_TAG_SPLIT_REGEX)) {
                val clean = part.trim()
                if (clean.isNotEmpty()) seen.add(clean)
            }
        }
        ingest(primary)
        ingest(fallback)
        return seen.toList()
    }

    /** 解析菜价 `crops_data`（支持 JSON 字符串、数组、对象及紧凑 `作物:价格` 文本）。 */
    fun parseCropsData(element: JsonElement?): List<CropPriceEntry> {
        if (element == null || element is JsonNull) return emptyList()
        return when (element) {
            is JsonPrimitive -> {
                if (!element.isString) return emptyList()
                val text = element.content.trim()
                if (text.isEmpty()) return emptyList()
                val parsedJson = runCatching { AppJson.Lenient.parseToJsonElement(text) }.getOrNull()
                if (parsedJson != null && parsedJson !is JsonPrimitive) {
                    return parseCropsData(parsedJson)
                }
                text.split(AggregatorDataCatalog.CROP_TEXT_SPLIT_REGEX).mapNotNull { part ->
                    val match = AggregatorDataCatalog.CROP_PAIR_REGEX.matchEntire(part.trim()) ?: return@mapNotNull null
                    val crop = match.groupValues[1].trim()
                    val price = match.groupValues[2].toDoubleOrNull() ?: return@mapNotNull null
                    if (crop.isEmpty() || !price.isFinite() || price < 0.0) null else CropPriceEntry(crop, price)
                }
            }
            is JsonArray -> element.flatMap(::parseCropsData)
            is JsonObject -> {
                val directCrop = element.str("crop")
                val directPrice = element.numDouble("price")
                if (directCrop.isNotEmpty() && directPrice != null && directPrice.isFinite()) {
                    val pct = element.numDouble("pct")?.takeIf { it.isFinite() }
                    return listOf(CropPriceEntry(crop = directCrop, price = directPrice, pct = pct))
                }
                element.entries.mapNotNull { (k, v) ->
                    val price = (v as? JsonPrimitive)?.doubleOrNull ?: return@mapNotNull null
                    if (k.isNotBlank() && price.isFinite() && price >= 0.0) {
                        CropPriceEntry(crop = k.trim(), price = price)
                    } else {
                        null
                    }
                }
            }
        }
    }

    /** 将上游单条列表 JSON 对象解析为统一的 [AggregatorListingItem]。 */
    fun parseListingItem(channel: AggregatorChannel, obj: JsonObject): AggregatorListingItem {
        val id = obj.idString("id").ifEmpty { obj.str("item_name") }
        val itemName = obj.str("item_name").ifEmpty { obj.str("itemName") }
        val starCode = obj.str("star_code").ifEmpty { obj.str("starCode") }
        val authorName = obj.str("author_name").ifEmpty { obj.str("authorName") }
        val authorUid = obj.idString("author_uid")
            .ifEmpty { obj.idString("game_uid") }
            .ifEmpty { obj.idString("uid") }
        val title = obj.str("title")
        val publishedAt = obj.str("published_at").ifEmpty { obj.str("publishedAt") }
        val createdAt = obj.str("created_at").ifEmpty { obj.str("createdAt") }
        val listedAtMs = parseSiteTimeMs(publishedAt) ?: parseSiteTimeMs(createdAt)
        val price = obj.numDouble("price")?.takeIf { it.isFinite() && it >= 0.0 }
        val catalogPrice = obj.numDouble("catalog_price")?.takeIf { it.isFinite() && it >= 0.0 }
        val itemCount = (obj.numInt("item_count") ?: obj.numInt("itemCount") ?: 1).coerceAtLeast(1)
        val likes = (obj.numInt("likes") ?: obj.numInt("like_count") ?: 0).coerceAtLeast(0)
        val offerCount = (obj.numInt("offer_count") ?: obj.numInt("offers_count") ?: 0).coerceAtLeast(0)
        val sellerCount = obj.numInt("seller_count")?.takeIf { it >= 0 }
        val codesArr = obj["codes"] as? JsonArray
        val sellerPreviews = codesArr?.mapNotNull { el ->
            (el as? JsonObject)?.let { parseListingItem(channel, it) }
        }.orEmpty()

        val cropPrices = if (channel == AggregatorChannel.VEGETABLE_PRICE) {
            extractVegetablePrices(obj, title)
        } else {
            emptyList()
        }

        val flower = obj.str("flower")
        val notes = obj.str("notes").ifEmpty { obj.str("description") }
        val status = obj.str("status").ifEmpty { "active" }
        val sourceTypeRaw = obj.str("sourceType").ifEmpty { obj.str("source_type") }.lowercase(Locale.ROOT)
        val normalizedSourceType = when {
            sourceTypeRaw.isEmpty() -> null
            sourceTypeRaw == "shop" || sourceTypeRaw == "gelian_shop" -> "shop"
            else -> "consignment"
        }
        val isGametaSummary = (obj["gameta_catalog_item"] as? JsonPrimitive)?.booleanOrNull == true

        return AggregatorListingItem(
            id = id,
            channel = channel,
            itemName = itemName,
            itemCount = itemCount,
            price = price,
            catalogPrice = catalogPrice,
            starCode = starCode,
            authorName = authorName,
            authorUid = authorUid,
            flower = flower,
            title = title,
            notes = notes,
            status = status,
            likes = likes,
            offerCount = offerCount,
            sellerCount = sellerCount,
            sellerPreviews = sellerPreviews,
            cropPrices = cropPrices,
            createdAt = createdAt,
            publishedAt = publishedAt,
            listedAtMs = listedAtMs,
            catalogCategory = obj.str("catalog_category"),
            catalogSubcategory = obj.str("catalog_subcategory"),
            catalogItemType = obj.str("catalog_item_type"),
            catalogColors = parseMultiTags(obj.str("catalog_colors"), obj.str("catalog_color")),
            catalogMaterials = parseMultiTags(obj.str("catalog_materials"), obj.str("catalog_material")),
            catalogStyles = parseMultiTags(obj.str("catalog_style")),
            catalogQuality = obj.str("catalog_quality"),
            catalogSet = obj.str("catalog_set"),
            isGametaCatalogSummary = isGametaSummary,
            sourceType = normalizedSourceType,
        )
    }

    private fun extractVegetablePrices(obj: JsonObject, title: String): List<CropPriceEntry> {
        val fromData = parseCropsData(obj["crops_data"] ?: obj["cropsData"])
        if (fromData.isNotEmpty()) return fromData
        val relatedName = obj.str("related_name").ifEmpty { obj.str("relatedName") }
        val relatedVal = obj.numDouble("related_value") ?: obj.numDouble("relatedValue")
        if (relatedName.isNotEmpty() && relatedVal != null && relatedVal.isFinite() && relatedVal > 0.0) {
            return listOf(CropPriceEntry(crop = relatedName, price = relatedVal))
        }
        val fromTitle = AggregatorDataCatalog.parseTitleCropPrice(title)
        return if (fromTitle != null) listOf(fromTitle) else emptyList()
    }

    /** 解析 `/api/my-posts` 响应，按频道顺序 -> 未结束优先 -> 最新优先排序。 */
    fun parseMyPosts(
        itemsArray: JsonArray?,
        ownedTokens: Map<AggregatorChannel, Map<String, String>>,
    ): List<AggregatorMyPost> {
        if (itemsArray == null) return emptyList()
        val seen = HashSet<String>()
        val result = ArrayList<AggregatorMyPost>()
        for (el in itemsArray) {
            val obj = el as? JsonObject ?: continue
            val id = obj.idString("id")
            if (!isSafeResourceId(id)) continue
            val channel = resolveMyPostChannel(obj.str("type"), id, ownedTokens) ?: continue
            val key = "${channel.wireId}:$id"
            if (!seen.add(key)) continue
            val name = obj.str("item_name")
                .ifEmpty { obj.str("itemName") }
                .ifEmpty { obj.str("title") }
                .ifEmpty { obj.str("flower") }
            val status = obj.str("status").lowercase(Locale.ROOT).ifEmpty { "active" }
            val count = (obj.numInt("item_count") ?: obj.numInt("itemCount"))?.takeIf { it > 0 }
            val createdAt = obj.str("published_at")
                .ifEmpty { obj.str("publishedAt") }
                .ifEmpty { obj.str("created_at") }
                .ifEmpty { obj.str("createdAt") }
            val starCode = obj.str("star_code").ifEmpty { obj.str("starCode") }
            val ownerToken = ownedTokens[channel]?.get(id)
            val crops = if (channel == AggregatorChannel.VEGETABLE_PRICE) {
                extractMyPostVegetableCrops(obj, name)
            } else {
                emptyList()
            }
            result.add(
                AggregatorMyPost(
                    key = key,
                    channel = channel,
                    id = id,
                    name = name,
                    crops = crops,
                    count = count,
                    status = status,
                    ended = !isStillOpenStatus(status),
                    pending = status == "pending",
                    createdAt = createdAt,
                    starCode = starCode,
                    ownerToken = ownerToken,
                ),
            )
        }
        return result.sortedWith(
            compareBy<AggregatorMyPost> { it.channel.ordinal }
                .thenBy { if (it.ended) 1 else 0 }
                .thenByDescending { parseSiteTimeMs(it.createdAt) ?: 0L },
        )
    }

    private fun resolveMyPostChannel(
        rawType: String,
        id: String,
        ownedTokens: Map<AggregatorChannel, Map<String, String>>,
    ): AggregatorChannel? {
        AggregatorChannel.fromWireId(rawType)?.let { return it }
        val matches = AggregatorChannel.entries.filter { ch -> ownedTokens[ch]?.containsKey(id) == true }
        return if (matches.size == 1) matches[0] else null
    }

    private fun extractMyPostVegetableCrops(obj: JsonObject, name: String): List<String> {
        val fromData = parseCropsData(obj["crops_data"] ?: obj["cropsData"])
            .map { it.crop.trim() }
            .filter(String::isNotEmpty)
            .distinct()
        if (fromData.isNotEmpty()) return fromData
        val additional = (obj["additional_data"] ?: obj["additionalData"]) as? JsonObject
        val direct = obj.str("related_name")
            .ifEmpty { obj.str("relatedName") }
            .ifEmpty { obj.str("crop_name") }
            .ifEmpty { obj.str("cropName") }
            .ifEmpty { additional?.str("cropName").orEmpty() }
            .ifEmpty { additional?.str("crop_name").orEmpty() }
        if (direct.isNotEmpty()) return listOf(direct)
        val stripped = name.replace(AggregatorDataCatalog.VEGETABLE_PRICE_SUFFIX_REGEX, "").trim()
        if (stripped.isEmpty()) return emptyList()
        return stripped.split(AggregatorDataCatalog.VEGETABLE_CROP_SPLIT_REGEX)
            .map(String::trim)
            .filter(String::isNotEmpty)
            .distinct()
    }

    /** 从任意形状的创建响应体中安全提取 `(id, ownerToken)` 对列表。 */
    fun extractOwnerEntries(data: JsonElement?, topLevelToken: String?): List<OwnedPostTokenEntry> {
        val out = ArrayList<OwnedPostTokenEntry>()
        val seen = HashSet<String>()
        val fallbackToken = topLevelToken?.takeIf { it.isNotEmpty() && it.length <= 512 }

        fun pushEntry(rawId: String, rawToken: String?) {
            val id = rawId.trim()
            val token = rawToken?.takeIf { it.isNotEmpty() && it.length <= 512 } ?: fallbackToken
            if (id.isEmpty() || token == null || !isSafeResourceId(id) || !seen.add(id)) return
            out.add(OwnedPostTokenEntry(id = id, ownerToken = token))
        }

        fun visit(node: JsonElement?) {
            when (node) {
                is JsonArray -> node.forEach(::visit)
                is JsonObject -> {
                    val id = node.idString("id")
                    if (id.isNotEmpty()) {
                        pushEntry(id, node.str("ownerToken").ifEmpty { null })
                    }
                    visit(node["item"])
                    visit(node["items"])
                    visit(node["created"])
                    visit(node["ticket"])
                }
                else -> Unit
            }
        }
        visit(data)
        return out
    }

    /** 从求购发布响应中提取服务端即时匹配到的在售商品列表。 */
    fun extractWantedMatches(data: JsonElement?): List<AggregatorListingItem> {
        val root = data as? JsonObject ?: return emptyList()
        val matchesArr = (root["matches"] as? JsonArray)
            ?: ((root["data"] as? JsonObject)?.get("matches") as? JsonArray)
            ?: return emptyList()
        return matchesArr.mapNotNull { el ->
            (el as? JsonObject)?.let { parseListingItem(AggregatorChannel.SHOP, it) }
        }
    }
}

internal fun JsonObject.str(key: String): String =
    (this[key] as? JsonPrimitive)?.takeIf { it.isString }?.content?.trim().orEmpty()

internal fun JsonObject.idString(key: String): String {
    val prim = this[key] as? JsonPrimitive ?: return ""
    return prim.contentOrNull?.trim().orEmpty()
}

internal fun JsonObject.numDouble(key: String): Double? {
    val prim = this[key] as? JsonPrimitive ?: return null
    return prim.doubleOrNull ?: prim.contentOrNull?.trim()?.toDoubleOrNull()
}

internal fun JsonObject.numInt(key: String): Int? {
    val prim = this[key] as? JsonPrimitive ?: return null
    return prim.intOrNull ?: prim.contentOrNull?.trim()?.toIntOrNull()
}

internal fun JsonObject.numLong(key: String): Long? {
    val prim = this[key] as? JsonPrimitive ?: return null
    return prim.longOrNull ?: prim.contentOrNull?.trim()?.toLongOrNull()
}
