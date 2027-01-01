package com.aliothmoon.maafw.living

import android.content.res.AssetManager
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString

/** 家具与服饰双图鉴标识。 */
@Serializable
enum class LivingCatalogId(val wireId: String) {
    @SerialName("furniture")
    FURNITURE("furniture"),

    @SerialName("clothing")
    CLOTHING("clothing"),
    ;

    companion object {
        fun fromWireId(value: String): LivingCatalogId = when (value) {
            FURNITURE.wireId -> FURNITURE
            CLOTHING.wireId -> CLOTHING
            else -> throw IllegalArgumentException("Unknown LivingCatalogId: $value")
        }
    }
}

/** 图鉴细分类元数据（对应 `kinds` 字典项）。 */
@Serializable
data class LivingKindMeta(
    val name: String,
    val group: String? = null,
)

/**
 * 家具或服饰图鉴条目（对应 `furniture.json` 与 `clothing.json` 的 `items` 元素）。
 *
 * [sources] 保留图鉴原始来源（家具中的「凉草」「裁荷」套在解析时保证带有 3 档创想礼盒来源），
 * [ways] 按上游规则依次汇总 `craft`、`glenn` 与去重后的 [sources]，全为空时回落为 `unknown`。
 */
@Serializable
data class LivingItem(
    val id: Int,
    val name: String,
    val catalogId: LivingCatalogId,
    val kind: String,
    val sub: String? = null,
    val quality: Int = 1,
    val size: List<Double>? = null,
    val styles: List<String> = emptyList(),
    val colors: List<String> = emptyList(),
    val materials: List<String> = emptyList(),
    val set: String? = null,
    val dye: Boolean = false,
    val sell: Int? = null,
    val glenn: Int? = null,
    val price: Int? = null,
    val currency: String? = null,
    val craft: Map<String, Int>? = null,
    val sources: List<String> = emptyList(),
    val neighbor: Boolean = false,
    val neighborPrice: Int? = null,
) {
    /** 跨愿望单/制作队列使用的字符串主键。 */
    val itemId: String
        get() = id.toString()

    /** 该条目全部获取途径（`craft` / `glenn` / 原始 `sources`，均无时返回 `[unknown]`）。 */
    val ways: List<String>
        get() = LivingCatalog.livingWays(this)

    val canCraft: Boolean
        get() = !craft.isNullOrEmpty()
}

/** 单个具体获取途径及其去重前条目计数。 */
data class LivingWayCount(
    val way: String,
    val count: Int,
)

/**
 * 获取途径分组统计（上游 MaaPetit PR #1882）。
 *
 * [count] 对同组多途径的物品只计一次（例如同时含 3 档创想礼盒的凉草/裁荷家具在 `boxes` 组内仅计 1 件）；
 * [ways] 保留组内每个原始细分途径的各自计数，[hasSubWays] 标识是否需展示二级细分筛选。
 */
data class LivingWayOption(
    val group: String,
    val count: Int,
    val ways: List<LivingWayCount>,
) {
    val hasSubWays: Boolean
        get() = ways.size > 1
}

@Serializable
private data class RawLivingItem(
    val id: Int,
    val name: String,
    val kind: String,
    val sub: String? = null,
    val quality: Int = 1,
    val size: List<Double>? = null,
    val styles: List<String> = emptyList(),
    val colors: List<String> = emptyList(),
    val materials: List<String> = emptyList(),
    val set: String? = null,
    val dye: Boolean = false,
    val sell: Int? = null,
    val glenn: Int? = null,
    val price: Int? = null,
    val currency: String? = null,
    val craft: Map<String, Int>? = null,
    val sources: List<String> = emptyList(),
    val neighbor: Boolean = false,
    val neighborPrice: Int? = null,
)

@Serializable
private data class RawLivingCatalog(
    val kinds: Map<String, LivingKindMeta> = emptyMap(),
    val sets: List<String> = emptyList(),
    val materials: Map<String, String> = emptyMap(),
    val items: List<RawLivingItem> = emptyList(),
)

/**
 * 家具与服饰生活图鉴解析与获取途径分组引擎（上游 MaaPetit PR #1872 + #1882）。
 */
class LivingCatalog(
    val id: LivingCatalogId,
    val kinds: Map<String, LivingKindMeta>,
    val sets: List<String>,
    val materials: Map<String, String>,
    val items: List<LivingItem>,
) {
    val byId: Map<String, LivingItem> = items.associateBy { it.itemId }

    fun kindName(kindId: String): String = kinds[kindId]?.name ?: kindId

    fun materialName(materialId: String): String = materials[materialId] ?: materialId

    fun wayOptions(): List<LivingWayOption> = livingWayOptions(id, items)

    companion object {
        const val FURNITURE_ASSET_PATH = "data/furniture.json"
        const val CLOTHING_ASSET_PATH = "data/clothing.json"
        const val CRAFT_WAY = "craft"
        const val GLENN_WAY = "glenn"
        const val UNKNOWN_WAY = "unknown"
        const val OTHER_WAY_GROUP = "other"

        /** PR #1872：玩家整理的塔法/禾夏三档创想礼盒来源校验正则。 */
        val GIFT_BOX_WAY = Regex("^(?:塔法|禾夏)创想礼盒·[一二三]$")

        /** PR #1872：凉草套与裁荷套对应补充的 3 档创想礼盒来源。 */
        val SET_GIFT_BOXES: Map<String, List<String>> = mapOf(
            "凉草" to listOf("塔法创想礼盒·一", "塔法创想礼盒·二", "塔法创想礼盒·三"),
            "裁荷" to listOf("禾夏创想礼盒·一", "禾夏创想礼盒·二", "禾夏创想礼盒·三"),
        )

        private val CLOTHING_DIRECT_WAYS = setOf("初始拥有", "奖励", "季卡", "奇物商城礼包")
        private val EVENT_WAY_REGEX = Regex("生日|西薇|节奏挑战")

        fun empty(catalogId: LivingCatalogId): LivingCatalog = LivingCatalog(
            id = catalogId,
            kinds = emptyMap(),
            sets = emptyList(),
            materials = emptyMap(),
            items = emptyList(),
        )

        fun isGiftBoxWay(way: String): Boolean = GIFT_BOX_WAY.matches(way)

        fun parseFurniture(rawJson: String): LivingCatalog = parse(LivingCatalogId.FURNITURE, rawJson)

        fun parseClothing(rawJson: String): LivingCatalog = parse(LivingCatalogId.CLOTHING, rawJson)

        fun fromFile(catalogId: LivingCatalogId, file: File): LivingCatalog =
            parse(catalogId, file.readText(Charsets.UTF_8))

        fun fromAssets(assets: AssetManager, catalogId: LivingCatalogId): LivingCatalog {
            val path = when (catalogId) {
                LivingCatalogId.FURNITURE -> FURNITURE_ASSET_PATH
                LivingCatalogId.CLOTHING -> CLOTHING_ASSET_PATH
            }
            val raw = assets.open(path).bufferedReader(Charsets.UTF_8).use { it.readText() }
            return parse(catalogId, raw)
        }

        fun parse(catalogId: LivingCatalogId, rawJson: String): LivingCatalog {
            val decoded = AppJson.Lenient.decodeFromString<RawLivingCatalog>(rawJson)
            val normalizedItems = decoded.items.map { raw ->
                val enrichedSources = enrichSetGiftBoxes(
                    catalogId = catalogId,
                    setName = raw.set,
                    sources = raw.sources,
                )
                LivingItem(
                    id = raw.id,
                    name = raw.name,
                    catalogId = catalogId,
                    kind = raw.kind,
                    sub = raw.sub,
                    quality = raw.quality,
                    size = raw.size,
                    styles = raw.styles,
                    colors = raw.colors,
                    materials = raw.materials,
                    set = raw.set,
                    dye = raw.dye,
                    sell = raw.sell,
                    glenn = raw.glenn,
                    price = raw.price,
                    currency = raw.currency,
                    craft = raw.craft?.takeIf { it.isNotEmpty() },
                    sources = enrichedSources,
                    neighbor = raw.neighbor,
                    neighborPrice = raw.neighborPrice,
                )
            }
            return LivingCatalog(
                id = catalogId,
                kinds = decoded.kinds,
                sets = decoded.sets,
                materials = decoded.materials,
                items = normalizedItems,
            )
        }

        /**
         * 确保家具图鉴中的「凉草」「裁荷」套条目始终包含对应 3 档创想礼盒来源，且不重复追加。
         */
        private fun enrichSetGiftBoxes(
            catalogId: LivingCatalogId,
            setName: String?,
            sources: List<String>,
        ): List<String> {
            val base = sources.filter { it.isNotBlank() }.distinct()
            if (catalogId != LivingCatalogId.FURNITURE || setName == null) return base
            val extras = SET_GIFT_BOXES[setName] ?: return base
            val result = ArrayList<String>(base.size + extras.size)
            result.addAll(base)
            for (box in extras) {
                if (box !in result) {
                    result.add(box)
                }
            }
            return result
        }

        /** 汇总单件物品的全部获取途径，保持 `craft -> glenn -> sources` 顺序，空时返回 `[unknown]`。 */
        fun livingWays(item: LivingItem): List<String> {
            val ways = ArrayList<String>(item.sources.size + 2)
            if (!item.craft.isNullOrEmpty()) ways.add(CRAFT_WAY)
            if (item.glenn != null) ways.add(GLENN_WAY)
            for (source in item.sources) {
                if (source.isNotBlank() && source !in ways) {
                    ways.add(source)
                }
            }
            if (ways.isEmpty()) ways.add(UNKNOWN_WAY)
            return ways
        }

        /**
         * 将原始获取途径映射到筛选分组（上游 MaaPetit PR #1882）。
         * 匹配顺序与上游严格一致：例如 `友邻游戏` 必须在 `友邻` 之前归入 `games`。
         */
        fun livingWayGroup(catalogId: LivingCatalogId, way: String): String {
            if (way == CRAFT_WAY || way == GLENN_WAY) return way
            if (way.startsWith("络米电视购")) return "络米电视购"
            if (way.startsWith("星空街市")) return "星空街市"
            if (way.startsWith("星海唤舟")) return "summon"
            if (way.startsWith("新春")) return "newYear"
            if (catalogId == LivingCatalogId.CLOTHING) {
                return if (way in CLOTHING_DIRECT_WAYS) way else OTHER_WAY_GROUP
            }
            if (way == "万象收藏奖励" || way == "万礼馆兑换") return way
            if ("礼盒" in way) return "boxes"
            if ("旅行惊喜箱" in way) return "travel"
            if ("备忘" in way) return "memo"
            if ("赠礼" in way) return "gifts"
            if ("特别玩法" in way || "友邻游戏" in way) return "games"
            if ("友邻" in way) return "neighbors"
            if ("漂流星" in way) return "drift"
            if (EVENT_WAY_REGEX.containsMatchIn(way)) return "events"
            return OTHER_WAY_GROUP
        }

        /** 统计每个键值在物品列表中的出现次数，按次数降序排列（同频保持首次出现顺序）。 */
        internal fun countLiving(
            items: List<LivingItem>,
            extract: (LivingItem) -> Iterable<String>,
        ): List<Pair<String, Int>> {
            val counts = LinkedHashMap<String, Int>()
            for (item in items) {
                for (key in extract(item)) {
                    counts[key] = (counts[key] ?: 0) + 1
                }
            }
            return counts.entries
                .sortedByDescending { it.value }
                .map { it.key to it.value }
        }

        /**
         * 生成图鉴一级来源分组与二级细分来源计数（上游 PR #1882）：
         * - 同一物品若在同组下有多个具体来源，在一级分组内仅去重计一次；
         * - `"other"` 分组固定排在末尾；
         * - 每个分组通过 [LivingWayOption.hasSubWays] 指示是否存在多个细分来源。
         */
        fun livingWayOptions(
            catalogId: LivingCatalogId,
            items: List<LivingItem>,
        ): List<LivingWayOption> {
            val wayCounts = countLiving(items) { livingWays(it) }
                .map { (way, count) -> LivingWayCount(way = way, count = count) }
            val groupCounts = countLiving(items) { item ->
                livingWays(item).map { livingWayGroup(catalogId, it) }.distinct()
            }.sortedWith(compareBy<Pair<String, Int>> { it.first == OTHER_WAY_GROUP })

            return groupCounts.map { (group, count) ->
                LivingWayOption(
                    group = group,
                    count = count,
                    ways = wayCounts.filter { livingWayGroup(catalogId, it.way) == group },
                )
            }
        }
    }
}
