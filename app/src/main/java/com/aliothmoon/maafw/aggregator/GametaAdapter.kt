package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.aggregator.AggregatorListingParser.parseSiteTimeMs
import java.util.Locale
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.longOrNull

/** Gameta 国际服原始缓存分类（用于按端点精准失效）。 */
internal enum class GametaRawKind {
    MARKET,
    GLENN_CATALOG,
    GLENN_ITEM,
    LISTINGS,
    REQUESTS,
    ;

    fun matchesEndpoint(endpoint: AggregatorEndpoint): Boolean = when (this) {
        MARKET -> endpoint == AggregatorEndpoint.VEGETABLE_PRESET ||
            endpoint == AggregatorEndpoint.VEGETABLE_PRICES ||
            endpoint == AggregatorEndpoint.VEGETABLE_EXPORT
        GLENN_CATALOG, GLENN_ITEM -> endpoint == AggregatorEndpoint.SHOP_ITEMS
        LISTINGS -> endpoint == AggregatorEndpoint.CONSIGNMENT_ITEMS
        REQUESTS -> endpoint == AggregatorEndpoint.WANTED_ITEMS
    }
}

internal data class GametaRawEntry(
    val kind: GametaRawKind,
    val fetchedAtMs: Long,
    val expiresAtMs: Long,
    val cooldownUntilMs: Long,
    val value: JsonObject,
)

internal data class GametaRawResult(
    val entry: GametaRawEntry,
    val fromCache: Boolean,
    val stale: Boolean,
    val degradedReason: String? = null,
    val upstreamStatus: Int? = null,
)

/** 有界 LRU 缓存（容量 32），缓存 Gameta 整区原始 JSON 快照供本地过滤与分页复用。 */
internal class GametaRawCache(
    private val capacity: Int = RAW_CACHE_CAPACITY,
) {
    private val entries = LinkedHashMap<String, GametaRawEntry>(capacity, 0.75f, true)

    fun getFresh(key: String, nowMs: Long): GametaRawEntry? {
        val existing = entries[key] ?: return null
        return if (nowMs < existing.expiresAtMs) existing else null
    }

    fun getStale(key: String): GametaRawEntry? = entries[key]

    fun put(key: String, entry: GametaRawEntry, nowMs: Long) {
        entries[key] = entry
        if (entries.size > capacity) {
            val iter = entries.entries.iterator()
            while (iter.hasNext()) {
                if (iter.next().value.expiresAtMs <= nowMs) {
                    iter.remove()
                }
            }
        }
        while (entries.size > capacity) {
            val eldest = entries.keys.firstOrNull() ?: break
            entries.remove(eldest)
        }
    }

    fun clearAll() {
        entries.clear()
    }

    fun clearForEndpoints(endpoints: Collection<AggregatorEndpoint>) {
        val iter = entries.entries.iterator()
        while (iter.hasNext()) {
            val kind = iter.next().value.kind
            if (endpoints.any { kind.matchesEndpoint(it) }) {
                iter.remove()
            }
        }
    }

    companion object {
        const val RAW_CACHE_CAPACITY: Int = 32
    }
}

/** Gameta 格连商店目录检索命中项（供前 4 项并发拉取卖家星码）。 */
data class GametaGlennCatalogMatch(
    val id: Long,
    val name: String,
    val defaultPrice: Long,
    val planetCount: Long,
    val rank: Int,
)

/** 本地分页切片结果。 */
data class PaginatedListings(
    val items: List<AggregatorListingItem>,
    val page: Int,
    val limit: Int,
    val total: Int,
    val totalPages: Int,
)

/**
 * Gameta 国际服（Asia / US / EU / CHT）数据归一化适配器（1:1 移植自 PC `gameta.rs`）。
 *
 * 将 `https://gameta.gg/petit-planet/api/` 下各端点响应归一化到统一 [AggregatorListingItem]
 * 与分页契约，支持本地关键词搜索、排序与分页切片。
 */
object GametaAdapter {

    const val GAMETA_ORIGIN: String = "https://gameta.gg"

    fun marketPath(server: String): String = "/petit-planet/api/planets/market?server=$server"

    fun glennCatalogPath(server: String): String = "/petit-planet/api/planets/glenn?server=$server"

    fun glennItemPath(server: String, itemId: Long): String =
        "/petit-planet/api/planets/glenn/item?server=$server&id=$itemId"

    fun listingsPath(server: String): String = "/petit-planet/api/trading/listings?server=$server"

    fun requestsPath(server: String): String = "/petit-planet/api/trading/requests?server=$server"

    fun resolveItemName(id: Long, itemNames: Map<Long, String> = emptyMap()): String =
        itemNames[id]?.takeIf(String::isNotBlank) ?: "#$id"

    fun splitSearchTerms(search: String): List<String> = search.trim()
        .split('|')
        .map { it.trim().lowercase(Locale.ROOT) }
        .filter(String::isNotEmpty)

    fun matchesSearchTerms(haystack: String, search: String): Boolean {
        val terms = splitSearchTerms(search)
        if (terms.isEmpty()) return true
        val lower = haystack.lowercase(Locale.ROOT)
        return terms.any { lower.contains(it) }
    }

    /**
     * 计算 Gameta 格连物品匹配优先级：
     * `0` = 精确匹配名称或 `#id`/`id`，`1` = 前缀匹配，`2` = 子串匹配，`null` = 未命中。
     */
    fun glennSearchRank(id: Long, name: String, terms: List<String>): Int? {
        if (terms.isEmpty()) return 2
        val lower = name.lowercase(Locale.ROOT)
        val idHash = "#$id"
        val idPlain = id.toString()
        if (terms.any { lower == it || idHash == it || idPlain == it }) return 0
        if (terms.any { lower.startsWith(it) }) return 1
        if (terms.any { lower.contains(it) || idHash.contains(it) }) return 2
        return null
    }

    /** 本地搜索物品 ID 名称表，供 `shop_item_catalog` 在 Gameta 源下离线返回候选。 */
    fun searchItemCatalog(
        search: String,
        limit: Int,
        itemNames: Map<Long, String>,
    ): List<ShopCatalogSearchHit> {
        val terms = splitSearchTerms(search)
        if (terms.isEmpty() || limit <= 0) return emptyList()
        return itemNames.entries
            .mapNotNull { (id, name) ->
                val rank = glennSearchRank(id, name, terms) ?: return@mapNotNull null
                Triple(rank, id, name)
            }
            .sortedWith(compareBy<Triple<Int, Long, String>> { it.first }.thenBy { it.second })
            .take(limit)
            .map { (_, id, name) -> ShopCatalogSearchHit(id = id.toString(), itemName = name) }
    }

    /** 对归一化后的条目执行 1-based 本地分页切片。 */
    fun paginateItems(
        items: List<AggregatorListingItem>,
        page: Int,
        limit: Int,
    ): PaginatedListings {
        val safePage = page.coerceAtLeast(1)
        val safeLimit = limit.coerceAtLeast(1)
        val total = items.size
        val totalPages = if (total == 0) 0 else (total + safeLimit - 1) / safeLimit
        val start = ((safePage - 1).toLong() * safeLimit.toLong()).coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
        val sliced = if (start >= total) {
            emptyList()
        } else {
            items.subList(start, (start + safeLimit).coerceAtMost(total))
        }
        return PaginatedListings(
            items = sliced,
            page = safePage,
            limit = safeLimit,
            total = total,
            totalPages = totalPages,
        )
    }

    /**
     * 解析 Gameta `/planets/market` 菜价 JSON：
     * 仅保留 `current == true` 且 `greenmarket.open != false` 的星球，返回 `(全量作物列表, 排序后菜价条目)`。
     */
    fun extractMarketRows(
        marketJson: JsonObject,
        cropFilter: String = "",
        search: String = "",
        sortAsc: Boolean = false,
        itemNames: Map<Long, String> = emptyMap(),
    ): Pair<List<String>, List<AggregatorListingItem>> {
        val planets = marketJson["planets"] as? JsonArray ?: return emptyList<String>() to emptyList()
        val allCrops = sortedSetOf<String>()
        val rows = ArrayList<Pair<Long, AggregatorListingItem>>()

        for (planetEl in planets) {
            val planet = planetEl as? JsonObject ?: continue
            val isCurrent = (planet["current"] as? JsonPrimitive)?.booleanOrNull == true
            if (!isCurrent) continue
            val gm = planet["greenmarket"] as? JsonObject ?: continue
            if ((gm["open"] as? JsonPrimitive)?.booleanOrNull == false) continue
            val cropsArr = gm["crops"] as? JsonArray ?: continue

            val code = planet.str("code")
            val pid = planet.idString("id").ifEmpty { code }
            val planetName = planet.str("planet").ifEmpty { planet.str("name") }.ifEmpty { code }

            val entries = ArrayList<CropPriceEntry>()
            for (cEl in cropsArr) {
                val cObj = cEl as? JsonObject ?: continue
                val cid = cObj.numLong("item_id") ?: continue
                val coin = cObj.numLong("coin") ?: 0L
                if (coin <= 0L) continue
                val pct = cObj.numLong("pct")?.toDouble()
                val cropName = resolveItemName(cid, itemNames)
                allCrops.add(cropName)
                entries.add(CropPriceEntry(crop = cropName, price = coin.toDouble(), pct = pct))
            }
            if (entries.isEmpty()) continue

            val filtered = if (cropFilter.isEmpty()) {
                entries
            } else {
                entries.filter { it.crop == cropFilter }
            }
            if (filtered.isEmpty()) continue

            val best = filtered.maxBy { it.price }
            val searchBlob = buildString {
                append(code).append(' ').append(planetName)
                for (entry in filtered) {
                    append(' ').append(entry.crop)
                }
            }
            if (!matchesSearchTerms(searchBlob, search)) continue

            rows.add(
                best.price.toLong() to AggregatorListingItem(
                    id = "gm-$pid",
                    channel = AggregatorChannel.VEGETABLE_PRICE,
                    itemName = best.crop,
                    price = best.price,
                    starCode = code,
                    authorName = planetName,
                    cropPrices = filtered,
                    status = "active",
                ),
            )
        }

        val sorted = if (sortAsc) {
            rows.sortedBy { it.first }
        } else {
            rows.sortedByDescending { it.first }
        }
        return allCrops.toList() to sorted.map { it.second }
    }

    /** 将 Gameta 菜价导出为紧凑纯文本（前 20 条，对齐 `gameta.rs::fetch_vegetable_export`）。 */
    fun formatMarketExportText(items: List<AggregatorListingItem>): String =
        items.take(20).joinToString("\n") { item ->
            val crop = item.primaryCropPrice?.crop ?: item.itemName
            val price = item.primaryCropPrice?.priceInt ?: item.price?.toInt() ?: 0
            "$crop: $price | ${item.starCode}"
        }

    /** 解析 Gameta `/planets/glenn` 商店汇总目录（按在售星球数升序，稀有物品优先）。 */
    fun extractGlennCatalogRows(
        glennJson: JsonObject,
        server: String,
        itemNames: Map<Long, String> = emptyMap(),
    ): List<AggregatorListingItem> {
        val rawItems = glennJson["items"] as? JsonArray ?: return emptyList()
        val serverUpper = server.uppercase(Locale.ROOT)
        val rows = ArrayList<Pair<Long, AggregatorListingItem>>()
        for (el in rawItems) {
            val obj = el as? JsonObject ?: continue
            val id = obj.numLong("id") ?: continue
            val price = obj.numLong("price") ?: 0L
            val planetCount = obj.numLong("n") ?: 0L
            val name = resolveItemName(id, itemNames)
            rows.add(
                planetCount to AggregatorListingItem(
                    id = "glenn-cat-$id",
                    channel = AggregatorChannel.SHOP,
                    itemName = name,
                    price = price.toDouble(),
                    itemCount = planetCount.coerceAtLeast(0L).toInt(),
                    sellerCount = planetCount.coerceAtLeast(0L).toInt(),
                    authorName = "$serverUpper ($planetCount)",
                    isGametaCatalogSummary = true,
                    status = "active",
                ),
            )
        }
        return rows.sortedBy { it.first }.map { it.second }
    }

    /** 在 Gameta 商店目录中匹配搜索关键词并按 `(rank, planetCount, id)` 排序。 */
    fun matchGlennCatalogItems(
        glennJson: JsonObject,
        search: String,
        itemNames: Map<Long, String> = emptyMap(),
    ): List<GametaGlennCatalogMatch> {
        val rawItems = glennJson["items"] as? JsonArray ?: return emptyList()
        val terms = splitSearchTerms(search)
        val matched = ArrayList<GametaGlennCatalogMatch>()
        for (el in rawItems) {
            val obj = el as? JsonObject ?: continue
            val id = obj.numLong("id") ?: continue
            val name = resolveItemName(id, itemNames)
            val rank = glennSearchRank(id, name, terms) ?: continue
            val price = obj.numLong("price") ?: 0L
            val count = obj.numLong("n") ?: 0L
            matched.add(
                GametaGlennCatalogMatch(
                    id = id,
                    name = name,
                    defaultPrice = price,
                    planetCount = count,
                    rank = rank,
                ),
            )
        }
        return matched.sortedWith(
            compareBy<GametaGlennCatalogMatch> { it.rank }
                .thenBy { it.planetCount }
                .thenBy { it.id },
        )
    }

    /** 解析 Gameta `/planets/glenn/item` 单品卖家列表。 */
    fun extractGlennSellerRows(
        itemId: Long,
        itemName: String,
        defaultPrice: Long,
        sellerJson: JsonObject,
        server: String,
        limit: Int = 30,
    ): List<AggregatorListingItem> {
        val sellers = sellerJson["sellers"] as? JsonArray ?: return emptyList()
        val serverUpper = server.uppercase(Locale.ROOT)
        val out = ArrayList<AggregatorListingItem>()
        for ((idx, el) in sellers.take(limit.coerceAtLeast(0)).withIndex()) {
            val seller = el as? JsonObject ?: continue
            val code = seller.str("code")
            val sid = seller.idString("id").ifEmpty { code }.ifEmpty { idx.toString() }
            val price = seller.numLong("price") ?: defaultPrice
            out.add(
                AggregatorListingItem(
                    id = "glenn-$itemId-$sid",
                    channel = AggregatorChannel.SHOP,
                    itemName = itemName,
                    price = price.toDouble(),
                    itemCount = 1,
                    starCode = code,
                    authorName = "gameta - $serverUpper",
                    status = "active",
                ),
            )
        }
        return out
    }

    /** 解析 Gameta `/trading/listings` 寄卖列表（自动过滤已售出条目并消除重复槽位 ID）。 */
    fun extractConsignmentRows(
        rawJson: JsonObject,
        search: String = "",
        itemNames: Map<Long, String> = emptyMap(),
    ): List<AggregatorListingItem> {
        val listings = rawJson["listings"] as? JsonArray ?: return emptyList()
        val items = ArrayList<AggregatorListingItem>()
        val seenIds = HashMap<String, Int>()

        for ((idx, el) in listings.withIndex()) {
            val entry = el as? JsonObject ?: continue
            val soldEl = entry["sold"]
            val isSold = soldEl != null &&
                soldEl !is JsonNull &&
                (soldEl as? JsonPrimitive)?.booleanOrNull != false
            if (isSold) continue

            val itemId = entry.numLong("item") ?: continue
            val name = resolveItemName(itemId, itemNames)
            val code = entry.str("code")
            val author = entry.str("name").ifEmpty { entry.str("planet") }.ifEmpty { code }
            val haystack = "$name $code $author #$itemId"
            if (!matchesSearchTerms(haystack, search)) continue

            val rawId = entry.idString("id").ifEmpty { code }.ifEmpty { idx.toString() }
            val slot = entry.numLong("slot")
            val baseId = if (slot != null) "rack-$rawId-s$slot" else "rack-$rawId"
            val seenCount = (seenIds[baseId] ?: 0) + 1
            seenIds[baseId] = seenCount
            val uniqueId = if (seenCount == 1) baseId else "$baseId-$seenCount"

            val count = (entry.numLong("n") ?: 1L).coerceAtLeast(1L).toInt()
            val price = entry.numLong("price")?.toDouble()
            val added = entry.str("added").ifEmpty { entry.str("checked") }

            items.add(
                AggregatorListingItem(
                    id = uniqueId,
                    channel = AggregatorChannel.CONSIGNMENT,
                    itemName = name,
                    itemCount = count,
                    price = price,
                    starCode = code,
                    authorName = author,
                    createdAt = added,
                    listedAtMs = parseSiteTimeMs(added),
                    status = "active",
                ),
            )
        }
        return items
    }

    /** 解析 Gameta `/trading/requests` 求购列表（合并多件附加需求至 notes）。 */
    fun extractWantedRows(
        rawJson: JsonObject,
        search: String = "",
        itemNames: Map<Long, String> = emptyMap(),
    ): List<AggregatorListingItem> {
        val requests = rawJson["requests"] as? JsonArray ?: return emptyList()
        val items = ArrayList<AggregatorListingItem>()
        val seenIds = HashMap<String, Int>()

        for ((idx, el) in requests.withIndex()) {
            val entry = el as? JsonObject ?: continue
            val want = entry["want"] as? JsonArray ?: continue
            val firstPair = want.firstOrNull() as? JsonArray ?: continue
            val firstId = (firstPair.getOrNull(0) as? JsonPrimitive)?.longOrNull ?: continue
            val firstQty = ((firstPair.getOrNull(1) as? JsonPrimitive)?.longOrNull ?: 1L).coerceAtLeast(1L).toInt()
            val firstName = resolveItemName(firstId, itemNames)

            val extraParts = ArrayList<String>()
            for (i in 1 until want.size) {
                val pair = want[i] as? JsonArray ?: continue
                val iid = (pair.getOrNull(0) as? JsonPrimitive)?.longOrNull ?: continue
                val qty = ((pair.getOrNull(1) as? JsonPrimitive)?.longOrNull ?: 1L).coerceAtLeast(1L)
                extraParts.add("${resolveItemName(iid, itemNames)} x$qty")
            }

            val uid = entry.str("uid")
            val author = entry.str("name").ifEmpty { uid }
            val haystack = "$firstName #$firstId ${extraParts.joinToString(" ")} $uid $author"
            if (!matchesSearchTerms(haystack, search)) continue

            val give = entry["give"] as? JsonObject
            val giveKind = give?.str("kind").orEmpty()
            val price = if (giveKind == "dough") give?.numLong("n")?.toDouble() else null

            val rawId = entry.idString("id").ifEmpty { uid }.ifEmpty { idx.toString() }
            val baseId = "req-$rawId"
            val seenCount = (seenIds[baseId] ?: 0) + 1
            seenIds[baseId] = seenCount
            val uniqueId = if (seenCount == 1) baseId else "$baseId-$seenCount"
            val at = entry.str("at")

            items.add(
                AggregatorListingItem(
                    id = uniqueId,
                    channel = AggregatorChannel.WANTED,
                    itemName = firstName,
                    itemCount = firstQty,
                    price = price,
                    authorUid = uid,
                    authorName = author,
                    notes = extraParts.joinToString(", "),
                    createdAt = at,
                    listedAtMs = parseSiteTimeMs(at),
                    status = "active",
                ),
            )
        }
        return items
    }
}
