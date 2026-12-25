package com.aliothmoon.maafw.bazaar

import kotlin.math.roundToLong

/** 星空街市商品 / 梗力收购拍品分类。 */
enum class BazaarItemCategory {
    FURNITURE,
    DECOR,
    HEADWEAR_BOX,
    AUCTION_LOT,
}

/** 星空街市商品列表排序模式。 */
enum class BazaarMarketSortMode {
    PRICE_DESC,
    NET_PROFIT_DESC,
    ROI_DESC,
    COST_ASC,
}

/**
 * 星空街市兑换与梗力收购参考条目（数值参考上游 `client/src/data/handbook/furniture.json` 星空街市词条）。
 *
 * 名称通过 [id] 映射到三语字符串资源，不在此文件内硬编码中文字面量。
 */
data class BazaarMarketItem(
    val id: String,
    val category: BazaarItemCategory,
    val qualityStars: Int,
    /** 基础收购 / 售出参考金币价。 */
    val baseSellPrice: Int,
    /** 兑换或收购参考投入成本（金币等效值）。 */
    val referenceCost: Int,
    /** 梗力收购溢价推荐系数（百分数，100 表示原价，135 表示 1.35x 收购溢价）。 */
    val recommendedBidMultiplierPct: Int = 100,
) {
    val baseNetProfit: Int get() = baseSellPrice - referenceCost

    fun estimatedRevenue(quantity: Int, multiplierPct: Int = recommendedBidMultiplierPct): Long {
        val safeQty = quantity.coerceIn(0, 9_999)
        val safeMult = multiplierPct.coerceIn(50, 300)
        return ((baseSellPrice.toLong() * safeMult.toLong()) / 100.0).roundToLong() * safeQty.toLong()
    }

    fun estimatedProfit(
        quantity: Int,
        unitCostOverride: Int? = null,
        multiplierPct: Int = recommendedBidMultiplierPct,
    ): Long {
        val safeQty = quantity.coerceIn(0, 9_999)
        val unitCost = (unitCostOverride ?: referenceCost).coerceAtLeast(0).toLong()
        return estimatedRevenue(safeQty, multiplierPct) - unitCost * safeQty.toLong()
    }

    fun roiPercent(multiplierPct: Int = recommendedBidMultiplierPct): Double {
        if (referenceCost <= 0) return 0.0
        val profit = estimatedProfit(quantity = 1, multiplierPct = multiplierPct)
        return (profit.toDouble() * 100.0 / referenceCost.toDouble())
    }
}

data class BazaarMarketFilter(
    val category: BazaarItemCategory? = null,
    val query: String = "",
    val minPrice: Int? = null,
    val maxPrice: Int? = null,
    val profitableOnly: Boolean = false,
    val sortMode: BazaarMarketSortMode = BazaarMarketSortMode.NET_PROFIT_DESC,
    val auctionMultiplierPct: Int = 100,
)

data class BazaarProfitLineItem(
    val item: BazaarMarketItem,
    val quantity: Int,
    val grossRevenue: Long,
    val totalCost: Long,
    val netProfit: Long,
    val roiPct: Double,
)

data class BazaarProfitSummary(
    val selectedKindCount: Int = 0,
    val totalQuantity: Int = 0,
    val grossRevenue: Long = 0L,
    val totalCost: Long = 0L,
    val netProfit: Long = 0L,
    val marginPct: Double = 0.0,
    val lines: List<BazaarProfitLineItem> = emptyList(),
)

/**
 * 星空街市商品目录、价格筛选与收益试算纯函数引擎。
 */
object BazaarMarketEngine {

    /**
     * 星空街市常驻兑换与梗力收购参考清单（售价对齐上游图鉴 `furniture.json` 星空街市兑换词条）。
     */
    val DEFAULT_CATALOG: List<BazaarMarketItem> = listOf(
        BazaarMarketItem(
            id = "amila_card_table",
            category = BazaarItemCategory.AUCTION_LOT,
            qualityStars = 3,
            baseSellPrice = 440,
            referenceCost = 260,
            recommendedBidMultiplierPct = 130,
        ),
        BazaarMarketItem(
            id = "star_castle_decor",
            category = BazaarItemCategory.FURNITURE,
            qualityStars = 3,
            baseSellPrice = 272,
            referenceCost = 180,
            recommendedBidMultiplierPct = 120,
        ),
        BazaarMarketItem(
            id = "star_display_stand",
            category = BazaarItemCategory.FURNITURE,
            qualityStars = 3,
            baseSellPrice = 236,
            referenceCost = 160,
            recommendedBidMultiplierPct = 115,
        ),
        BazaarMarketItem(
            id = "star_stage",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 218,
            referenceCost = 150,
            recommendedBidMultiplierPct = 120,
        ),
        BazaarMarketItem(
            id = "star_tent_lamp",
            category = BazaarItemCategory.FURNITURE,
            qualityStars = 3,
            baseSellPrice = 166,
            referenceCost = 115,
            recommendedBidMultiplierPct = 115,
        ),
        BazaarMarketItem(
            id = "star_note_pillar",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 158,
            referenceCost = 110,
            recommendedBidMultiplierPct = 110,
        ),
        BazaarMarketItem(
            id = "star_coffee_machine",
            category = BazaarItemCategory.FURNITURE,
            qualityStars = 3,
            baseSellPrice = 152,
            referenceCost = 100,
            recommendedBidMultiplierPct = 125,
        ),
        BazaarMarketItem(
            id = "star_popcorn_cart",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 146,
            referenceCost = 95,
            recommendedBidMultiplierPct = 125,
        ),
        BazaarMarketItem(
            id = "star_single_chair",
            category = BazaarItemCategory.FURNITURE,
            qualityStars = 3,
            baseSellPrice = 140,
            referenceCost = 98,
            recommendedBidMultiplierPct = 110,
        ),
        BazaarMarketItem(
            id = "star_cottage_decor",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 102,
            referenceCost = 70,
            recommendedBidMultiplierPct = 115,
        ),
        BazaarMarketItem(
            id = "star_wind_chime",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 102,
            referenceCost = 68,
            recommendedBidMultiplierPct = 120,
        ),
        BazaarMarketItem(
            id = "star_magic_doll",
            category = BazaarItemCategory.AUCTION_LOT,
            qualityStars = 3,
            baseSellPrice = 102,
            referenceCost = 60,
            recommendedBidMultiplierPct = 135,
        ),
        BazaarMarketItem(
            id = "headwear_inequality_band",
            category = BazaarItemCategory.HEADWEAR_BOX,
            qualityStars = 2,
            baseSellPrice = 120,
            referenceCost = 85,
            recommendedBidMultiplierPct = 115,
        ),
        BazaarMarketItem(
            id = "star_note_fence",
            category = BazaarItemCategory.DECOR,
            qualityStars = 3,
            baseSellPrice = 12,
            referenceCost = 18,
            recommendedBidMultiplierPct = 100,
        ),
    )

    fun filterAndSort(
        items: List<BazaarMarketItem>,
        filter: BazaarMarketFilter,
        localizedNameOf: (BazaarMarketItem) -> String = { it.id },
    ): List<BazaarMarketItem> {
        val needle = filter.query.trim().lowercase()
        val mult = filter.auctionMultiplierPct.coerceIn(50, 300)
        val filtered = items.filter { item ->
            if (filter.category != null && item.category != filter.category) return@filter false
            val effPrice = item.estimatedRevenue(1, mult).toInt()
            if (filter.minPrice != null && effPrice < filter.minPrice) return@filter false
            if (filter.maxPrice != null && effPrice > filter.maxPrice) return@filter false
            if (filter.profitableOnly && item.estimatedProfit(1, multiplierPct = mult) <= 0L) {
                return@filter false
            }
            if (needle.isNotEmpty()) {
                val display = localizedNameOf(item).lowercase()
                if (needle !in display && needle !in item.id.lowercase()) return@filter false
            }
            true
        }
        return when (filter.sortMode) {
            BazaarMarketSortMode.PRICE_DESC ->
                filtered.sortedWith(
                    compareByDescending<BazaarMarketItem> { it.estimatedRevenue(1, mult) }
                        .thenBy { it.id },
                )
            BazaarMarketSortMode.NET_PROFIT_DESC ->
                filtered.sortedWith(
                    compareByDescending<BazaarMarketItem> { it.estimatedProfit(1, multiplierPct = mult) }
                        .thenByDescending { it.baseSellPrice }
                        .thenBy { it.id },
                )
            BazaarMarketSortMode.ROI_DESC ->
                filtered.sortedWith(
                    compareByDescending<BazaarMarketItem> { it.roiPercent(mult) }
                        .thenByDescending { it.baseSellPrice }
                        .thenBy { it.id },
                )
            BazaarMarketSortMode.COST_ASC ->
                filtered.sortedWith(
                    compareBy<BazaarMarketItem> { it.referenceCost }
                        .thenByDescending { it.baseSellPrice }
                        .thenBy { it.id },
                )
        }
    }

    /** 汇总已选清单的收购预估毛收入、总投入、净收益与毛利率。 */
    fun summarizeBasket(
        catalog: List<BazaarMarketItem>,
        quantitiesById: Map<String, Int>,
        auctionMultiplierPct: Int = 100,
    ): BazaarProfitSummary {
        val byId = catalog.associateBy { it.id }
        val safeMult = auctionMultiplierPct.coerceIn(50, 300)
        val lines = ArrayList<BazaarProfitLineItem>()
        var totalQty = 0
        var totalRevenue = 0L
        var totalCost = 0L

        for ((id, rawQty) in quantitiesById) {
            val qty = rawQty.coerceIn(0, 9_999)
            if (qty <= 0) continue
            val item = byId[id] ?: continue
            val rev = item.estimatedRevenue(qty, safeMult)
            val cost = item.referenceCost.toLong() * qty.toLong()
            val net = rev - cost
            lines.add(
                BazaarProfitLineItem(
                    item = item,
                    quantity = qty,
                    grossRevenue = rev,
                    totalCost = cost,
                    netProfit = net,
                    roiPct = item.roiPercent(safeMult),
                ),
            )
            totalQty += qty
            totalRevenue += rev
            totalCost += cost
        }

        val netProfit = totalRevenue - totalCost
        val marginPct = if (totalCost > 0L) {
            netProfit.toDouble() * 100.0 / totalCost.toDouble()
        } else {
            0.0
        }
        return BazaarProfitSummary(
            selectedKindCount = lines.size,
            totalQuantity = totalQty,
            grossRevenue = totalRevenue,
            totalCost = totalCost,
            netProfit = netProfit,
            marginPct = marginPct,
            lines = lines.sortedByDescending { it.netProfit },
        )
    }
}
