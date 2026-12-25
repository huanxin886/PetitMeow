package com.aliothmoon.maafw.cooking

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.util.Locale
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 离线菜谱详情与食材星级回收价资产路径。 */
const val COOKING_DETAILS_ASSET_PATH: String = "data/cooking_details.json"

@Serializable
data class CookingLocalizedText(
    @SerialName("zh-CN") val zhCn: String = "",
    @SerialName("zh-TW") val zhTw: String = "",
    val en: String = "",
) {
    /** 按语言标签解析文案，缺失时按 zh-CN -> zh-TW -> en 回退。 */
    fun resolve(languageTag: String = "zh-CN"): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        val preferred = when {
            norm.startsWith("en") -> en
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> zhTw
            else -> zhCn
        }
        return preferred.ifBlank { zhCn.ifBlank { zhTw.ifBlank { en } } }
    }
}

@Serializable
data class CookingGiftReactionRule(
    val response: String = "",
    val matchType: String = "",
    val names: CookingLocalizedText = CookingLocalizedText(),
)

@Serializable
data class CookingGiftReaction(
    val neighborId: String = "",
    val rules: List<CookingGiftReactionRule> = emptyList(),
)

@Serializable
data class CookingRecipeDetail(
    val enName: String = "",
    val twName: String = "",
    val description: CookingLocalizedText = CookingLocalizedText(),
    val level: Int? = null,
    val unlockKind: String = "",
    val unlockSource: String? = null,
    val learnXp: Int = 0,
    val cookXp: Int = 0,
    val favor: Int = 0,
    val notes: List<String> = emptyList(),
    val slotItems: List<List<String>> = emptyList(),
    val giftReactions: List<CookingGiftReaction> = emptyList(),
)

@Serializable
data class CookingItemSpec(
    val id: String = "",
    val name: String = "",
    val enName: String = "",
    val quality: Int = 0,
    val sellPrices: List<Int> = emptyList(),
    val buyPrice: Int? = null,
) {
    val star1Price: Int get() = priceForStar(1)
    val star2Price: Int get() = priceForStar(2)
    val star3Price: Int get() = priceForStar(3)

    /** 判断该食材是否具备随星级递增的 1★/2★/3★ 差异化回收价。 */
    val hasDistinctStarPrices: Boolean
        get() = sellPrices.size >= 3 && (sellPrices[0] != sellPrices[1] || sellPrices[1] != sellPrices[2])

    /** PR #1633：是否为减产「瘦小」作物（价格减半，材料价估算时自动排除）。 */
    val isStuntedCrop: Boolean
        get() = id in CookingDetailsCatalog.STUNTED_CROP_IDS ||
            (quality == 0 && enName.startsWith("Stunted ", ignoreCase = true))

    /** PR #1601：是否为蟹类或寄居蟹（用于榨汁机拦截与防误烧护栏）。 */
    val isCrab: Boolean
        get() = id in CookingDetailsCatalog.CRAB_ITEM_IDS ||
            enName.contains("crab", ignoreCase = true)

    /** PR #1494：是否为水产鱼类（`cooking_details.json` 全部 125 种鱼为 5 位 `41xxx` ID）。 */
    val isFish: Boolean
        get() = id.length == 5 && id.startsWith("41") && id.all(Char::isDigit)

    /** 按 1..3 星级返回对应碎钱回收价；单价食材自动复用基础价，缺失返回 0。 */
    fun priceForStar(star: Int): Int {
        if (sellPrices.isEmpty()) return 0
        val index = (star - 1).coerceIn(0, sellPrices.lastIndex)
        return sellPrices[index].coerceAtLeast(0)
    }

    /** PR #1633：做菜材料成本（肉/蛋/奶等商店直售材料按买价，其余按星级回收价）。 */
    fun cookingCostForStar(star: Int = 1): Int = buyPrice ?: priceForStar(star)
}

@Serializable
private data class CookingDetailsFile(
    val recipes: Map<String, CookingRecipeDetail> = emptyMap(),
    val items: Map<String, CookingItemWire> = emptyMap(),
)

@Serializable
private data class CookingItemWire(
    val name: String = "",
    val enName: String = "",
    val quality: Int = 0,
    val sellPrices: List<Int> = emptyList(),
    val buyPrice: Int? = null,
)

/**
 * 离线菜谱补充详情目录（146 道菜谱说明/解锁来源/赠礼反应 + 395 种食材 1★/2★/3★ 回收价）。
 */
class CookingDetailsCatalog(
    val recipes: Map<String, CookingRecipeDetail>,
    val itemsById: Map<String, CookingItemSpec>,
) {
    private val itemsByName: Map<String, CookingItemSpec>
    private val itemsByEnLower: Map<String, CookingItemSpec>

    init {
        val byName = LinkedHashMap<String, CookingItemSpec>(itemsById.size)
        val byEn = LinkedHashMap<String, CookingItemSpec>(itemsById.size)
        for (item in itemsById.values) {
            val cleanName = item.name.trim()
            if (cleanName.isNotEmpty()) {
                byName.putIfAbsent(cleanName, item)
            }
            val cleanEn = item.enName.trim().lowercase(Locale.ROOT)
            if (cleanEn.isNotEmpty()) {
                byEn.putIfAbsent(cleanEn, item)
            }
        }
        itemsByName = byName
        itemsByEnLower = byEn
    }

    val recipeCount: Int get() = recipes.size
    val itemCount: Int get() = itemsById.size

    fun detailForRecipe(recipeName: String): CookingRecipeDetail? = recipes[recipeName.trim()]

    fun itemById(itemId: String): CookingItemSpec? = itemsById[itemId.trim()]

    /** 按食材 ID、中文名或英文名查找食材规格。 */
    fun findItem(idOrName: String): CookingItemSpec? {
        val trimmed = idOrName.trim()
        if (trimmed.isEmpty()) return null
        return itemsById[trimmed]
            ?: itemsByName[trimmed]
            ?: itemsByEnLower[trimmed.lowercase(Locale.ROOT)]
    }

    /** 查询指定食材在 1★/2★/3★ 下的回收价；未收录返回 null。 */
    fun itemPrice(idOrName: String, star: Int = 1): Int? = findItem(idOrName)?.priceForStar(star)

    /** 返回食材完整 `[p1, p2, p3]` 回收价列表；未收录返回 null。 */
    fun itemSellPrices(idOrName: String): List<Int>? = findItem(idOrName)?.sellPrices

    /** 解析某道菜各槽位可用的食材规格列表。 */
    fun slotItemSpecs(recipeName: String): List<List<CookingItemSpec>> {
        val detail = detailForRecipe(recipeName) ?: return emptyList()
        return detail.slotItems.map { slot ->
            slot.mapNotNull { itemId -> itemsById[itemId] }
        }
    }

    /** 按所选 `(食材 ID 或名称, 星级)` 列表试算完美品质成菜售价。 */
    fun estimatePerfectSalePrice(ingredientsWithStars: List<Pair<String, Int>>): Int {
        if (ingredientsWithStars.isEmpty()) return 0
        val prices = ingredientsWithStars.map { (idOrName, star) -> itemPrice(idOrName, star) ?: 0 }
        return computePerfectSalePrice(prices)
    }

    companion object {
        private val DetailsJson = AppJson.Lenient

        val EMPTY = CookingDetailsCatalog(emptyMap(), emptyMap())

        /** PR #1633：商店直售材料买价（肉 / 蛋 / 奶，对应上游 `material_prices.json`）。 */
        val STORE_BUY_PRICES: Map<String, Int> = mapOf(
            "2000050" to 10,
            "2000051" to 10,
            "2000052" to 10,
        )

        /** PR #1633：全部 17 种减产「瘦小」作物 ID（材料价估算时排除）。 */
        val STUNTED_CROP_IDS: Set<String> = setOf(
            "120007", "120026", "120039", "120053", "120067", "120081",
            "120095", "120109", "120123", "120137", "120151", "120165",
            "120179", "120207", "30214", "30219", "30260",
        )

        /** PR #1601：全部 24 种蟹类与寄居蟹 ID（用于螃蟹防误烧护栏与榨汁机拦截）。 */
        val CRAB_ITEM_IDS: Set<String> = setOf(
            "43001", "43007", "43020", "43026", "43035", "43036",
            "43037", "43041", "43052", "43060", "43064", "43065",
            "43069", "43072", "43077", "43079", "43090", "43091",
            "43095", "43113", "43116", "43117", "43121", "43133",
        )

        @Volatile
        private var cachedAssetCatalog: CookingDetailsCatalog? = null

        /**
         * 上游 `CookingSale` 完美品质成菜售价试算纯函数：
         * `Math.floor((total * 12 + 5) / 10)`，即在原料回收价之和乘 1.2 后四舍五入取整。
         */
        fun computePerfectSalePrice(starPrices: List<Int>): Int {
            if (starPrices.isEmpty()) return 0
            var total = 0L
            for (price in starPrices) {
                if (price > 0) total += price.toLong()
            }
            if (total <= 0L) return 0
            return ((total * 12L + 5L) / 10L).toInt()
        }

        fun fromJson(rawJson: String): CookingDetailsCatalog {
            if (rawJson.isBlank()) return EMPTY
            val parsed = DetailsJson.decodeFromString<CookingDetailsFile>(rawJson)
            val items = LinkedHashMap<String, CookingItemSpec>(parsed.items.size)
            for ((rawId, wire) in parsed.items) {
                val id = rawId.trim()
                if (id.isEmpty()) continue
                val normalizedPrices = normalizeSellPrices(wire.sellPrices)
                items[id] = CookingItemSpec(
                    id = id,
                    name = wire.name.trim(),
                    enName = wire.enName.trim(),
                    quality = wire.quality,
                    sellPrices = normalizedPrices,
                    buyPrice = wire.buyPrice ?: STORE_BUY_PRICES[id],
                )
            }
            return CookingDetailsCatalog(recipes = parsed.recipes, itemsById = items)
        }

        fun fromFile(file: File): CookingDetailsCatalog {
            if (!file.isFile) return EMPTY
            return runCatching { fromJson(file.readText(Charsets.UTF_8)) }
                .onFailure { Timber.w(it, "Failed to parse cooking details %s", file.absolutePath) }
                .getOrDefault(EMPTY)
        }

        fun fromAssets(
            context: Context,
            assetPath: String = COOKING_DETAILS_ASSET_PATH,
        ): CookingDetailsCatalog {
            if (assetPath == COOKING_DETAILS_ASSET_PATH) {
                cachedAssetCatalog?.let { return it }
            }
            val appContext = context.applicationContext ?: context
            val loaded = runCatching {
                appContext.assets.open(assetPath).bufferedReader(Charsets.UTF_8).use { reader ->
                    fromJson(reader.readText())
                }
            }.onFailure { err ->
                Timber.w(err, "Failed to load cooking details asset %s", assetPath)
            }.getOrDefault(EMPTY)
            if (assetPath == COOKING_DETAILS_ASSET_PATH && loaded.recipeCount > 0) {
                cachedAssetCatalog = loaded
            }
            return loaded
        }

        internal fun clearAssetCacheForTest() {
            cachedAssetCatalog = null
        }

        private fun normalizeSellPrices(raw: List<Int>): List<Int> {
            if (raw.isEmpty()) return emptyList()
            val nonNeg = raw.map { it.coerceAtLeast(0) }
            return when {
                nonNeg.size >= 3 -> nonNeg.take(3)
                nonNeg.size == 1 -> listOf(nonNeg[0], nonNeg[0], nonNeg[0])
                else -> listOf(nonNeg[0], nonNeg[1], nonNeg[1])
            }
        }
    }
}
