package com.aliothmoon.maafw.crafting

/**
 * 单件或整批家具制作的收益明细（对齐上游 PR #1635 `craftProfit.ts`）。
 *
 * - [sell]：成品直接售卖给商店所得碎钱；
 * - [materials]：全部原料不做、直接售卖的碎钱合计（分星级生物按 1 星计价）；
 * - [starred]：配方中是否含分星级原料（提示界面备注「按 1 星计价」）。
 */
data class CraftProfit(
    val sell: Int,
    val materials: Int,
    val starred: Boolean,
) {
    val profit: Int get() = sell - materials
}

/**
 * 整个制作队列的利润汇总（对齐上游 PR #1635 `craftQueue.ts` `CraftEarnings`）。
 *
 * - [profits]：每种家具「单件利润」（`sell - materials`），任一原料查无卖价或成品无卖价时为 `null`；
 * - [total]：全部可定价条目按队列件数累加后的总收益；队列全为空或全部无法定价时为 `null`；
 * - [unpriced]：无法算价的家具种数。
 */
data class CraftEarnings(
    val profits: Map<String, Int?>,
    val total: CraftProfit?,
    val unpriced: Int,
)

/**
 * 家具手工制作利润试算纯函数引擎（上游 PR #1635 `craftProfit.ts` + `craftQueue.ts`）。
 */
object CraftProfitCalculator {

    /**
     * 计算单件家具制作后再出售相对于直接卖原料的收益；
     * 若条目不存在、无卖价、无制作配方或任一原料无回收价（如 `30032` 新春红包封面）则返回 `null`。
     */
    fun craftProfitForItem(catalog: CraftMaterialCatalog, itemId: String): CraftProfit? {
        val item = catalog.itemById(itemId) ?: return null
        return craftProfit(item, catalog)
    }

    fun craftProfit(item: CraftableFurnitureItem, catalog: CraftMaterialCatalog): CraftProfit? {
        val sellPrice = item.sell ?: return null
        if (item.craft.isEmpty()) return null
        var materialsCost = 0L
        var starred = false
        for ((materialId, count) in item.craft) {
            if (count <= 0) continue
            val spec = catalog.materialSpec(materialId) ?: return null
            val unitPrice = spec.unitSellPrice(star = 1) ?: return null
            materialsCost += unitPrice.toLong() * count.toLong()
            if (spec.isStarred) starred = true
        }
        return CraftProfit(
            sell = sellPrice,
            materials = materialsCost.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            starred = starred,
        )
    }

    /**
     * 汇总整个制作队列全部做完并售卖后的预期收益（对齐上游 `craftQueue.ts` `craftEarnings`）。
     */
    fun craftEarnings(catalog: CraftMaterialCatalog, entries: List<CraftQueueEntry>): CraftEarnings {
        val profits = LinkedHashMap<String, Int?>(entries.size)
        var totalSell = 0L
        var totalMaterials = 0L
        var anyStarred = false
        var unpriced = 0

        for (entry in entries) {
            val piece = craftProfitForItem(catalog, entry.id)
            profits[entry.id] = piece?.profit
            if (piece == null) {
                unpriced++
                continue
            }
            val safeCount = entry.count.coerceAtLeast(0).toLong()
            totalSell += piece.sell.toLong() * safeCount
            totalMaterials += piece.materials.toLong() * safeCount
            if (piece.starred) anyStarred = true
        }

        val total = if (unpriced < entries.size) {
            CraftProfit(
                sell = totalSell.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
                materials = totalMaterials.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
                starred = anyStarred,
            )
        } else {
            null
        }
        return CraftEarnings(profits = profits, total = total, unpriced = unpriced)
    }
}
