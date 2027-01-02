package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.bazaar.isValidStarCode
import com.aliothmoon.maafw.bazaar.normalizeStarCode
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import timber.log.Timber

/**
 * 今日商店卖家反查结果（对齐 PC `shopOffersService.ts::OffersToday` + PR #1933）。
 *
 * - [dayKey]：商店刷新窗口键（`YYYY-MM-DD`，次日 06:00 后作废）；
 * - [offersByStarCode]：规范化 8 位星空码 -> 该卖家今日在售的目标商品 ID/名称集合；
 * - [sellersByItemName]：目标商品名 -> 在售该商品的规范化星空码列表；
 * - [failedItems]：因网络异常、数据过期或连续失败熔断而未能查成的条目；
 * - [queriedNames]：实际发起过查询的条目映射（`id -> itemName`，不包含连续失败熔断后未查的剩余项）。
 */
data class ShopOffersTodayResult(
    val dayKey: String,
    val checkedAtMs: Long,
    val offersByStarCode: Map<String, Set<String>>,
    val sellersByItemName: Map<String, List<String>>,
    val failedItems: List<String>,
    val queriedNames: Map<String, String> = emptyMap(),
)

/**
 * 购物清单今日在售卖家反查服务（移植自 PC `shopOffersService.ts`）。
 *
 * 按当前商店窗口逐项检索在售帖子，自动剔除已关闭/售罄/非今日窗口或过期兜底数据；
 * 连续失败达到 [MAX_CONSECUTIVE_FAILURES] 时立即熔断，避免在网络异常期刷爆上游接口。
 */
class ShopOffersService(
    private val client: AggregatorClient,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    /** 当前商店营业日窗口键（按服务器 06:00 切日）。 */
    fun shopDayKey(source: AggregatorSource = AggregatorSource.CN): String =
        AggregatorClock.windowKey(AggregatorEndpoint.SHOP_ITEMS, clock(), source)

    /** 反查清单中每件商品今日有哪些卖家星码在售。 */
    suspend fun offersToday(
        itemNames: List<String>,
        source: AggregatorSource = AggregatorSource.CN,
        onProgress: (done: Int, total: Int) -> Unit = { _, _ -> },
    ): ShopOffersTodayResult {
        val cleanNames = itemNames.map(String::trim).filter(String::isNotEmpty).distinct()
        val mapped = LinkedHashMap<String, String>(cleanNames.size)
        for (name in cleanNames) {
            mapped[name] = name
        }
        return offersTodayByIds(
            namesById = mapped,
            source = source,
            onProgress = onProgress,
        )
    }

    /**
     * 购物清单选店专用反查入口（对齐 PR #1933）：
     * 连续 2 次失败熔断或跨营业日时立即中止，剩余未查条目不写入 [ShopOffersTodayResult.failedItems]
     * 也不写入 [ShopOffersTodayResult.queriedNames]，由规划器归入 `UNCHECKED`（本轮未查）而非误报无卖家或失败。
     */
    suspend fun offersTodayForShopping(
        namesById: Map<String, String>,
        source: AggregatorSource = AggregatorSource.CN,
        onProgress: (done: Int, total: Int) -> Unit = { _, _ -> },
    ): ShopOffersTodayResult = offersTodayByIds(
        namesById = namesById,
        source = source,
        markUnattemptedAsFailed = false,
        onProgress = onProgress,
    )

    /**
     * 按 `id -> itemName` 反查今日卖家（保留与 PC `offersToday(names: ReadonlyMap<id, name>)` 相同的按 ID 聚合语义）。
     *
     * @param markUnattemptedAsFailed `true`（默认，兼容愿望单口径）将熔断后未查条目一并记入 `failedItems`；
     *   `false`（PR #1933 购物清单口径）仅将实际尝试且失败的条目记入 `failedItems`，其余保持未查（不入 `queriedNames`）。
     */
    suspend fun offersTodayByIds(
        namesById: Map<String, String>,
        source: AggregatorSource = AggregatorSource.CN,
        markUnattemptedAsFailed: Boolean = true,
        onProgress: (done: Int, total: Int) -> Unit = { _, _ -> },
    ): ShopOffersTodayResult {
        val day = shopDayKey(source)
        val offersByStar = LinkedHashMap<String, LinkedHashSet<String>>()
        val sellersByName = LinkedHashMap<String, LinkedHashSet<String>>()
        val failed = ArrayList<String>()
        val attempted = LinkedHashMap<String, String>()
        val total = namesById.size
        var consecutiveFailures = 0
        var done = 0

        for ((id, rawName) in namesById) {
            currentCoroutineContext().ensureActive()
            val name = rawName.trim()
            if (name.isEmpty()) {
                done += 1
                onProgress(done, total)
                continue
            }
            if (consecutiveFailures >= MAX_CONSECUTIVE_FAILURES || shopDayKey(source) != day) {
                if (markUnattemptedAsFailed) {
                    failed.add(id)
                    done += 1
                    onProgress(done, total)
                    continue
                }
                break
            }
            attempted[id] = name
            try {
                val sellers = lookupSellersForItem(name, day, source)
                if (sellers == null) {
                    failed.add(id)
                    consecutiveFailures += 1
                } else {
                    consecutiveFailures = 0
                    val itemSellers = sellersByName.getOrPut(name) { LinkedHashSet() }
                    for (code in sellers) {
                        itemSellers.add(code)
                        offersByStar.getOrPut(code) { LinkedHashSet() }.add(id)
                    }
                }
            } catch (ce: CancellationException) {
                throw ce
            } catch (e: Exception) {
                Timber.w(e, "ShopOffersService: failed to lookup item")
                failed.add(id)
                consecutiveFailures += 1
            }
            done += 1
            onProgress(done, total)
        }

        return ShopOffersTodayResult(
            dayKey = day,
            checkedAtMs = clock(),
            offersByStarCode = offersByStar.mapValues { it.value.toSet() },
            sellersByItemName = sellersByName.mapValues { it.value.toList() },
            failedItems = failed,
            queriedNames = attempted,
        )
    }

    private suspend fun lookupSellersForItem(
        name: String,
        expectedDay: String,
        source: AggregatorSource,
    ): List<String>? {
        val feed = client.fetchFeed(
            AggregatorFeedQuery(
                channel = AggregatorChannel.SHOP,
                source = source,
                page = 1,
                limit = LISTINGS_PER_ITEM,
                search = name,
            ),
        )
        if (!feed.isSuccess || feed.stale || feed.windowKey != expectedDay) {
            return null
        }
        val targetNorm = AggregatorShopCatalog.normalizeKey(name)
        val out = LinkedHashSet<String>()
        for (listing in feed.items) {
            if (!listing.isStillOpen) continue
            if (AggregatorShopCatalog.normalizeKey(listing.itemName) != targetNorm) continue
            val directCode = normalizeStarCode(listing.starCode)
            if (isValidStarCode(directCode)) {
                out.add(directCode)
            }
            for (preview in listing.sellerPreviews) {
                if (!preview.isStillOpen) continue
                val code = normalizeStarCode(preview.starCode)
                if (isValidStarCode(code)) {
                    out.add(code)
                }
            }
        }
        return out.toList()
    }

    companion object {
        const val LISTINGS_PER_ITEM: Int = 50
        const val MAX_CONSECUTIVE_FAILURES: Int = 2
    }
}
