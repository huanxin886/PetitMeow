package com.aliothmoon.maafw.bazaar

import java.util.Locale
import kotlin.math.floor
import kotlin.math.roundToInt
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put

/**
 * 市集分享数据导入内核（schema v1），对齐上游 MaaPetit PR #1758：
 * `marketImport.ts`、`uid.ts`、`shopItemNames.ts`、`starCode.ts` 与 `useMarketImportFill.tsx` 纯逻辑层。
 */

const val MARKET_IMPORT_SOURCE: String = "hyg_wet_market"
const val MARKET_IMPORT_VERSION: Int = 1
const val MARKET_IMPORT_CN_REGION: String = "prod_gf_cn"
const val MARKET_IMPORT_MAX_RAW_LENGTH: Int = 200_000
const val MARKET_IMPORT_MAX_ITEMS: Int = MAX_ITEMS
const val MARKET_IMPORT_MAX_NAME_LENGTH: Int = MAX_NAME_LENGTH

private val UID_9_DIGITS_REGEX = Regex("""^\d{9}$""")
private val STAR_CODE_REGEX = Regex("""^[A-Z0-9]{8}$""")
private val NON_ALNUM_REGEX = Regex("""[^A-Z0-9]""")
private val SHOP_SPLIT_REGEX = Regex("""[\n,，]+""")

private val marketImportJson = Json {
    ignoreUnknownKeys = true
}

data class MarketImportIdentity(
    val starCode: String = "",
    val uid: String = "",
    val nickname: String = "",
)

data class MarketImportShopItem(
    val id: String = "",
    val name: String,
    val categoryL1: Int? = null,
)

data class MarketImportVegItem(
    val id: String = "",
    val crop: String,
    val price: Int,
    val pct: Double? = null,
)

data class MarketImportSection<T>(
    val refreshEndAt: Long = 0L,
    val nextRefreshAt: Long = 0L,
    val items: List<T> = emptyList(),
)

data class MarketImportPayload(
    val source: String = MARKET_IMPORT_SOURCE,
    val version: Int = MARKET_IMPORT_VERSION,
    val capturedAt: Long = 0L,
    val region: String = MARKET_IMPORT_CN_REGION,
    val timezone: Int = 8,
    val identity: MarketImportIdentity = MarketImportIdentity(),
    val shop: MarketImportSection<MarketImportShopItem> = MarketImportSection(),
    val vegetables: MarketImportSection<MarketImportVegItem> = MarketImportSection(),
)

data class MarketImportParseResult(
    val payload: MarketImportPayload?,
    val issues: List<MarketImageIssue>,
)

data class ShopNameMergeResult(
    val next: String,
    val added: Int,
    val duplicates: Int,
)

data class ShopNamesExtraction(
    val names: List<String>,
    val rejected: List<String>,
)

enum class VegRejectReason {
    UNKNOWN_CROP,
    PRICE_OUT_OF_RANGE,
}

data class RejectedVegItem(
    val crop: String,
    val reason: VegRejectReason,
)

data class MarketImportVegRow(
    val cropName: String,
    val price: String,
    val pct: Double? = null,
)

data class VegetableRowsExtraction(
    val rows: List<MarketImportVegRow>,
    val rejected: List<RejectedVegItem>,
)

data class ShopFillPlan(
    val next: String,
    val added: Int,
    val duplicates: Int,
    val dropped: Int,
    val rejected: Int,
    val capacityFull: Boolean,
)

data class MarketFormIdentity(
    val starCode: String = "",
    val authorName: String = "",
    val authorUid: String = "",
)

data class IdentityFillResult(
    val next: MarketFormIdentity,
    val changed: Boolean,
    val conflict: Boolean,
)

data class MarketVegetableOwner(
    val starCode: String = "",
    val authorName: String = "",
    val gameUid: String = "",
)

/** 严格 9 位数字，或留空（对齐上游 `client/src/utils/uid.ts::isValidGameUid`）。 */
fun isValidGameUid(raw: String): Boolean = raw.isEmpty() || UID_9_DIGITS_REGEX.matches(raw)

/**
 * 仅完整保留合法 9 位 UID：超长（如 10 位）或含非法字符时整值置空，严禁静默截断伪造 9 位号。
 */
fun keepValidUid(raw: String?): String {
    val text = raw?.trim().orEmpty()
    return if (isValidGameUid(text)) text else ""
}

/** 规范化国服星空码：转大写、去除非字母数字字符并截长 8 位。 */
fun normalizeStarCode(raw: String): String =
    raw.uppercase(Locale.ROOT).replace(NON_ALNUM_REGEX, "").take(8)

/** 校验国服星空码：8 位大写字母/数字，且至少含 1 个字母（防止纯数字 UID 误判为星空码）。 */
fun isValidStarCode(raw: String): Boolean =
    STAR_CODE_REGEX.matches(raw) && raw.any { it in 'A'..'Z' }

/** 按换行或中英文逗号拆分商品名并保序去重（与发布口径一致）。 */
fun splitShopItemNames(value: String): List<String> {
    val seen = LinkedHashSet<String>()
    for (part in value.split(SHOP_SPLIT_REGEX)) {
        val trimmed = part.trim()
        if (trimmed.isNotEmpty()) {
            seen.add(trimmed)
        }
    }
    return seen.toList()
}

/** 将候选商品名保序合入既有草稿，统计新增与重复条数。 */
fun mergeShopNames(existingRaw: String, incoming: List<String>): ShopNameMergeResult {
    val merged = ArrayList(splitShopItemNames(existingRaw))
    val seen = LinkedHashSet(merged)
    var added = 0
    var duplicates = 0
    for (name in incoming) {
        if (!seen.add(name)) {
            duplicates += 1
            continue
        }
        merged.add(name)
        added += 1
    }
    return ShopNameMergeResult(
        next = merged.joinToString("\n"),
        added = added,
        duplicates = duplicates,
    )
}

/** 将 schema-v1 [MarketImportPayload] 编码为标准 JSON 字符串。 */
fun encodeMarketImportPayload(payload: MarketImportPayload): String = buildJsonObject {
    put("source", payload.source)
    put("version", payload.version)
    put("captured_at", payload.capturedAt)
    put("region", payload.region)
    put("timezone", payload.timezone)
    put(
        "identity",
        buildJsonObject {
            put("starCode", payload.identity.starCode)
            put("uid", payload.identity.uid)
            put("nickname", payload.identity.nickname)
        },
    )
    put(
        "shop",
        buildJsonObject {
            put("refresh_end_at", payload.shop.refreshEndAt)
            put("next_refresh_at", payload.shop.nextRefreshAt)
            put(
                "items",
                buildJsonArray {
                    for (item in payload.shop.items) {
                        add(
                            buildJsonObject {
                                put("id", item.id)
                                put("name", item.name)
                                item.categoryL1?.let { put("categoryL1", it) }
                            },
                        )
                    }
                },
            )
        },
    )
    put(
        "vegetables",
        buildJsonObject {
            put("refresh_end_at", payload.vegetables.refreshEndAt)
            put("next_refresh_at", payload.vegetables.nextRefreshAt)
            put(
                "items",
                buildJsonArray {
                    for (item in payload.vegetables.items) {
                        add(
                            buildJsonObject {
                                put("id", item.id)
                                put("crop", item.crop)
                                put("price", item.price)
                                item.pct?.takeIf { it.isFinite() }?.let { put("pct", it) }
                            },
                        )
                    }
                },
            )
        },
    )
}.toString()

/** 校验并解析 schema-v1 导入 JSON；单类超过 50 条时截断并附非致命 `TRUNCATED`。 */
fun parseMarketImportPayload(raw: String): MarketImportParseResult {
    if (raw.length > MARKET_IMPORT_MAX_RAW_LENGTH) {
        return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.TOO_LARGE)))
    }
    val parsed = runCatching { marketImportJson.parseToJsonElement(raw) }.getOrNull()
        ?: return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.INVALID_JSON)))
    val root = parsed as? JsonObject
        ?: return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.INVALID_JSON)))
    if (asJsonString(root["source"]) != MARKET_IMPORT_SOURCE) {
        return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.UNSUPPORTED_SOURCE)))
    }
    if (asFiniteIntOrNull(root["version"]) != MARKET_IMPORT_VERSION) {
        return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.UNSUPPORTED_VERSION)))
    }
    val region = asJsonString(root["region"])
    if (region != MARKET_IMPORT_CN_REGION) {
        return MarketImportParseResult(null, listOf(MarketImageIssue(MarketIssueCode.UNSUPPORTED_REGION)))
    }

    val issues = ArrayList<MarketImageIssue>()
    fun <T> readSection(key: String, mapItem: (JsonObject) -> T?): MarketImportSection<T> {
        val sec = root[key] as? JsonObject
        val arr = (sec?.get("items") as? JsonArray) ?: JsonArray(emptyList())
        if (arr.size > MARKET_IMPORT_MAX_ITEMS) {
            issues.add(MarketImageIssue(MarketIssueCode.TRUNCATED, detail = key))
        }
        val items = arr.take(MARKET_IMPORT_MAX_ITEMS)
            .mapNotNull { it as? JsonObject }
            .mapNotNull(mapItem)
        return MarketImportSection(
            refreshEndAt = asFiniteLong(sec?.get("refresh_end_at")),
            nextRefreshAt = asFiniteLong(sec?.get("next_refresh_at")),
            items = items,
        )
    }

    val shop = readSection("shop") { obj ->
        val name = asJsonString(obj["name"]).trim()
        if (name.isEmpty()) return@readSection null
        MarketImportShopItem(
            id = asJsonString(obj["id"]),
            name = name,
            categoryL1 = asFiniteIntOrNull(obj["categoryL1"]),
        )
    }
    val vegetables = readSection("vegetables") { obj ->
        val crop = asJsonString(obj["crop"]).trim()
        val priceDouble = asFiniteDouble(obj["price"])
        if (crop.isEmpty() || priceDouble <= 0.0) return@readSection null
        val priceInt = priceDouble.roundToInt()
        if (priceInt <= 0) return@readSection null
        MarketImportVegItem(
            id = asJsonString(obj["id"]),
            crop = crop,
            price = priceInt,
            pct = asFiniteDoubleOrNull(obj["pct"]),
        )
    }
    if (shop.items.isEmpty() && vegetables.items.isEmpty()) {
        return MarketImportParseResult(null, issues + MarketImageIssue(MarketIssueCode.EMPTY_DATA))
    }
    val idObj = root["identity"] as? JsonObject
    val payload = MarketImportPayload(
        source = MARKET_IMPORT_SOURCE,
        version = MARKET_IMPORT_VERSION,
        capturedAt = asFiniteLong(root["captured_at"]),
        region = region,
        timezone = asFiniteIntOrNull(root["timezone"]) ?: 0,
        identity = MarketImportIdentity(
            starCode = asJsonString(idObj?.get("starCode")),
            uid = asJsonString(idObj?.get("uid")),
            nickname = asJsonString(idObj?.get("nickname")),
        ),
        shop = shop,
        vegetables = vegetables,
    )
    return MarketImportParseResult(payload = payload, issues = issues)
}

/** 提取合法商品名：超过 15 个 Unicode codepoint 的条目拒收，其余保序去重。 */
fun shopNamesFromPayload(payload: MarketImportPayload): ShopNamesExtraction {
    val names = ArrayList<String>()
    val seen = HashSet<String>()
    val rejected = ArrayList<String>()
    for (item in payload.shop.items) {
        if (codePointLength(item.name) > MARKET_IMPORT_MAX_NAME_LENGTH) {
            rejected.add(item.name)
            continue
        }
        if (seen.add(item.name)) {
            names.add(item.name)
        }
    }
    return ShopNamesExtraction(names = names, rejected = rejected)
}

fun isValidCropPrice(
    crop: String,
    price: Int,
    cropPriceRanges: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES,
): Boolean {
    val range = cropPriceRanges[crop] ?: return false
    return price in range
}

/** 提取合法菜价行：未知作物或超出官方价格区间的条目分别记录拒收原因，不影响其余有效行。 */
fun vegetableRowsFromPayload(
    payload: MarketImportPayload,
    cropPriceRanges: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES,
): VegetableRowsExtraction {
    val rows = ArrayList<MarketImportVegRow>()
    val rejected = ArrayList<RejectedVegItem>()
    for (item in payload.vegetables.items) {
        val range = cropPriceRanges[item.crop]
        if (range == null) {
            rejected.add(RejectedVegItem(crop = item.crop, reason = VegRejectReason.UNKNOWN_CROP))
            continue
        }
        if (item.price !in range) {
            rejected.add(RejectedVegItem(crop = item.crop, reason = VegRejectReason.PRICE_OUT_OF_RANGE))
            continue
        }
        rows.add(MarketImportVegRow(cropName = item.crop, price = item.price.toString(), pct = item.pct))
    }
    return VegetableRowsExtraction(rows = rows, rejected = rejected)
}

/**
 * 商店 50 条容量合并计划：按发布拆分口径拆候选 → 剔除超 15 codepoint 项（计入 `rejected`）→ 合并去重；
 * 若原草稿已达或超过 50 条，绝不裁剪用户草稿，原样返回并置 `capacityFull = true`。
 */
fun planShopFill(existingRaw: String, incoming: List<String>): ShopFillPlan {
    val parts = splitShopItemNames(incoming.joinToString("\n"))
    val rejected = parts.count { codePointLength(it) > MARKET_IMPORT_MAX_NAME_LENGTH }
    val candidates = parts.filter { codePointLength(it) <= MARKET_IMPORT_MAX_NAME_LENGTH }
    val res = mergeShopNames(existingRaw, candidates)
    val lines = if (res.next.isEmpty()) emptyList() else res.next.split('\n')
    val beforeCount = lines.size - res.added
    if (beforeCount >= MARKET_IMPORT_MAX_ITEMS) {
        return ShopFillPlan(
            next = existingRaw,
            added = 0,
            duplicates = res.duplicates,
            dropped = 0,
            rejected = rejected,
            capacityFull = true,
        )
    }
    val added = minOf(res.added, MARKET_IMPORT_MAX_ITEMS - beforeCount)
    return ShopFillPlan(
        next = lines.take(beforeCount + added).joinToString("\n"),
        added = added,
        duplicates = res.duplicates,
        dropped = res.added - added,
        rejected = rejected,
        capacityFull = false,
    )
}

/**
 * 菜价行归属身份整体构造：星空码合法时三字段整体取 payload 值（昵称按 15 codepoint 截断），
 * 星空码非法时全空，严禁跨玩家混拼。
 */
fun buildVegetableOwner(identity: MarketImportIdentity): MarketVegetableOwner {
    val starCode = normalizeStarCode(identity.starCode)
    if (!isValidStarCode(starCode)) return MarketVegetableOwner()
    return MarketVegetableOwner(
        starCode = starCode,
        authorName = takeCodePoints(identity.nickname.trim(), MARKET_IMPORT_MAX_NAME_LENGTH),
        gameUid = keepValidUid(identity.uid),
    )
}

/**
 * 身份卡整体回填：
 * - payload 星空码非法时不改动原身份；
 * - 表单已有不同星空码时保留原身份并置 `conflict = true`（调用方仍可继续回填商品/菜价）；
 * - 空位补全时昵称按 15 个 Unicode codepoint 截断，UID 走严格 9 位校验防截断。
 */
fun resolveIdentityFill(
    current: MarketFormIdentity,
    incoming: MarketImportIdentity,
): IdentityFillResult {
    val star = normalizeStarCode(incoming.starCode)
    if (!isValidStarCode(star)) {
        return IdentityFillResult(next = current, changed = false, conflict = false)
    }
    val mine = normalizeStarCode(current.starCode)
    if (mine.isNotEmpty() && mine != star) {
        return IdentityFillResult(next = current, changed = false, conflict = true)
    }
    val nickname = takeCodePoints(incoming.nickname.trim(), MARKET_IMPORT_MAX_NAME_LENGTH)
    val uid = keepValidUid(incoming.uid)
    val next = MarketFormIdentity(
        starCode = current.starCode.ifEmpty { star },
        authorName = current.authorName.ifEmpty { nickname },
        authorUid = current.authorUid.ifEmpty { uid },
    )
    return IdentityFillResult(
        next = next,
        changed = next != current,
        conflict = false,
    )
}

private fun asJsonString(el: JsonElement?): String {
    val prim = el as? JsonPrimitive ?: return ""
    return if (prim.isString) prim.content else ""
}

private fun asFiniteDouble(el: JsonElement?): Double = asFiniteDoubleOrNull(el) ?: 0.0

private fun asFiniteDoubleOrNull(el: JsonElement?): Double? {
    val prim = el as? JsonPrimitive ?: return null
    if (prim.isString) return null
    val value = prim.doubleOrNull ?: return null
    return if (value.isFinite()) value else null
}

private fun asFiniteLong(el: JsonElement?): Long {
    val prim = el as? JsonPrimitive ?: return 0L
    if (prim.isString) return 0L
    prim.longOrNull?.let { return it }
    val value = prim.doubleOrNull ?: return 0L
    return if (value.isFinite()) value.toLong() else 0L
}

private fun asFiniteIntOrNull(el: JsonElement?): Int? {
    val prim = el as? JsonPrimitive ?: return null
    if (prim.isString) return null
    prim.intOrNull?.let { return it }
    val value = prim.doubleOrNull ?: return null
    return if (value.isFinite() && value == floor(value) && value >= Int.MIN_VALUE && value <= Int.MAX_VALUE) {
        value.toInt()
    } else {
        null
    }
}
