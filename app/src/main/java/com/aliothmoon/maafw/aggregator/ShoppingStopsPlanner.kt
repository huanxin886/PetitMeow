package com.aliothmoon.maafw.aggregator

import android.content.Context
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 访客在他人格连商店的家具/服饰每日共用购买件数上限（对齐上游 `DAILY_PURCHASES`）。 */
const val DAILY_VISIT_PURCHASES: Int = 5

/** 单轮选店最多参与位掩码计算的商品种类上限（30 位适配正 32-bit 整型，对齐 `MAX_SHOP_ITEMS`）。 */
const val MAX_SHOP_ITEMS: Int = 30

/** 位掩码精确枚举的最大停靠家数；超过此数时切换贪心覆盖（对齐 `EXACT_STOPS`）。 */
const val EXACT_SHOP_STOPS: Int = 3

/** 单家格连商店内计划购买的一项商品与数量。 */
data class ShopStopItem(
    val id: String,
    val count: Int,
)

/** 选店路线中的一家目标店铺（星空码 + 在该店购买的商品清单）。 */
data class ShopStop(
    val starCode: String,
    val items: List<ShopStopItem>,
)

/** 今日在售卖家快照与查询失败条目（用于区分无人出售、失败与跳过）。 */
data class ShopAvailability(
    val offers: Map<String, Set<String>>,
    val failed: List<String>,
)

/** 购物清单选店输入：实际发起过查询的条目映射 + 卖家集合 + 失败列表。 */
data class ShoppingOffers(
    val names: Map<String, String>,
    val offers: Map<String, Set<String>>,
    val failed: List<String>,
)

/** `chooseShops` 输出：推荐路线 + 无人出售 / 全卖家已跳过 / 查询失败分类。 */
data class ChosenShopsResult(
    val stops: List<ShopStop>,
    val unsold: List<String>,
    val skippedOnly: List<String>,
    val failed: List<String>,
)

/** 未安排（或部分未安排）待购物品的 5 类缺口原因（对齐 PR #1933 `shoppingPlan.ts::Reason`）。 */
enum class ShoppingGapReason {
    UNCHECKED,
    FAILED,
    UNSOLD,
    SKIPPED,
    OVER_LIMIT,
}

/** 购物清单中单种商品的路线分配详情。 */
data class ShoppingAllocation(
    val stop: Int? = null,
    val count: Int = 0,
    val missing: Int = 0,
    val reason: ShoppingGapReason? = null,
)

/** 单类缺口中的缺失商品名称与件数。 */
data class ShoppingGapEntry(
    val name: String,
    val count: Int,
)

/** 购物清单选店路线规划完整输出。 */
data class ShoppingPlanResult(
    val stops: List<ShopStop>,
    val rows: Map<String, ShoppingAllocation>,
    val gaps: Map<ShoppingGapReason, List<ShoppingGapEntry>>,
    val pieces: Int,
    val total: Int,
    val charged: Int,
)

/** 在一家店点击「买好了」后计算的清单变更结果。 */
data class ShoppingStopApplyResult(
    val after: List<ShoppingListItem>,
    val pieces: Int,
    val charged: Int,
)

/** 某账号某营业日的家具/服饰剩余购买额度不可变快照（附单调修订号用于 CAS 防串改）。 */
data class ShopPurchaseQuotaSnapshot(
    val accountKey: String,
    val dayKey: String,
    val left: Int,
    val revision: Long,
)

/** 单家店「买好了」的原子撤销凭据（绑定账号、区服、营业日、变更前后清单及额度快照）。 */
data class ShoppingStopReceipt(
    val accountKey: String,
    val source: AggregatorSource,
    val dayKey: String,
    val quotaBefore: ShopPurchaseQuotaSnapshot,
    val quotaAfter: ShopPurchaseQuotaSnapshot,
    val before: List<ShoppingListItem>,
    val after: List<ShoppingListItem>,
    val pieces: Int,
    val charged: Int,
)

/**
 * 聚合站购物清单选店路线规划与「买好了」原子扣减/原位撤销引擎（对齐上游 PR #1933）。
 *
 * 核心算法不变量：
 * 1. 仅家具和服饰占用每日 5 件共用额度，种子与杂货不占额度（额度为 0 时仍可规划种子/杂货停靠）；
 * 2. 同货店铺按商品集合位掩码去重只保留首家，且剔除被其他店铺完全包含的劣势店；
 * 3. `<= 3` 家采用分支定界精确枚举求最少停靠家数，`> 3` 家切换贪心最大增量覆盖；
 * 4. 缺口精确区分 5 类：`UNCHECKED`（未查/超过 30 种/熔断跳过）、`FAILED`、`UNSOLD`、`SKIPPED`、`OVER_LIMIT`；
 * 5. 「买好了」整店一次性校验并先落盘清单后扣减额度；撤销严格校验账号、区服、营业日、清单与额度一致后原子还原。
 */
object ShoppingStopsPlanner {

    /** 过滤出实际待购（`quantity > 0`）的清单条目，按规范化商品名保序去重。 */
    fun shoppingWants(items: List<ShoppingListItem>): Map<String, ShoppingListItem> {
        val out = LinkedHashMap<String, ShoppingListItem>(items.size)
        for (item in items) {
            if (item.quantity <= 0) continue
            val key = ShoppingListStore.normalizeItemName(item.itemName)
            if (key.isEmpty() || out.containsKey(key)) continue
            out[key] = item
        }
        return out
    }

    /** 截取单轮最多 [MAX_SHOP_ITEMS]（30）种待购物品用于发起卖家查询。 */
    fun shoppingQuery(wants: Map<String, ShoppingListItem>): Map<String, String> {
        val out = LinkedHashMap<String, String>(minOf(wants.size, MAX_SHOP_ITEMS))
        var count = 0
        for ((key, item) in wants) {
            if (count >= MAX_SHOP_ITEMS) break
            out[key] = item.itemName
            count += 1
        }
        return out
    }

    /** 将 [ShopOffersTodayResult] 规整为规范化键口径的 [ShoppingOffers]。 */
    fun shoppingOffersFromResult(
        wants: Map<String, ShoppingListItem>,
        result: ShopOffersTodayResult,
    ): ShoppingOffers {
        val normalizedNames = LinkedHashMap<String, String>()
        if (result.queriedNames.isNotEmpty()) {
            for ((rawId, rawName) in result.queriedNames) {
                val normId = ShoppingListStore.normalizeItemName(rawId)
                if (normId.isNotEmpty()) {
                    normalizedNames[normId] = rawName.ifBlank { wants[normId]?.itemName ?: rawId }
                }
            }
        } else {
            // 兼容旧版未填 queriedNames 的单测/桩数据：按前 MAX_SHOP_ITEMS 种待购视为已查
            normalizedNames.putAll(shoppingQuery(wants))
        }

        val normalizedOffers = LinkedHashMap<String, Set<String>>(result.offersByStarCode.size)
        for ((star, rawIds) in result.offersByStarCode) {
            val mapped = rawIds
                .mapTo(LinkedHashSet()) { ShoppingListStore.normalizeItemName(it) }
                .filterTo(LinkedHashSet()) { it.isNotEmpty() }
            if (mapped.isNotEmpty()) {
                normalizedOffers[star] = mapped
            }
        }

        val normalizedFailed = result.failedItems
            .map { ShoppingListStore.normalizeItemName(it) }
            .filter { it.isNotEmpty() }
            .distinct()

        return ShoppingOffers(
            names = normalizedNames,
            offers = normalizedOffers,
            failed = normalizedFailed,
        )
    }

    /**
     * 按剩余额度与已跳过卖家集合筛选停靠店铺，并拆分 `unsold` / `skippedOnly` / `failed`。
     */
    fun chooseShops(
        wants: Map<String, Int>,
        availability: ShopAvailability,
        skipped: Set<String>,
        left: Int,
        exempt: Set<String> = emptySet(),
    ): ChosenShopsResult {
        val available = LinkedHashMap<String, Set<String>>(availability.offers.size)
        val sold = HashSet<String>()
        val remaining = HashSet<String>()
        for ((star, ids) in availability.offers) {
            sold.addAll(ids)
            if (star !in skipped) {
                available[star] = ids
                remaining.addAll(ids)
            }
        }
        val unknown = LinkedHashSet<String>()
        for (id in availability.failed) {
            if (id in wants) unknown.add(id)
        }
        val stops = planShopStops(wants = wants, offers = available, limit = left, exempt = exempt)
        val unsold = ArrayList<String>()
        val skippedOnly = ArrayList<String>()
        for (id in wants.keys) {
            if (id !in sold && id !in unknown) {
                unsold.add(id)
            } else if (id in sold && id !in remaining) {
                skippedOnly.add(id)
            }
        }
        return ChosenShopsResult(
            stops = stops,
            unsold = unsold,
            skippedOnly = skippedOnly,
            failed = unknown.toList(),
        )
    }

    /**
     * 最少跑店规划核心算法（精确对齐上游 `shopStops.ts::planShopStops`）：
     * - 最多编码前 [MAX_SHOP_ITEMS]（30）种待购物品到 32-bit 位掩码；
     * - 每种豁免商品按 1 个覆盖目标计（分配时拿满全部所需件数），受限商品按 `min(总件数, limit)` 计；
     * - 同货店铺去重仅留首家，并剔除被其他店严格包含的劣势店；
     * - 先对 `1..3` 家执行分支定界精确枚举，若不足覆盖目标则回退贪心逐家挑最大覆盖增量。
     */
    fun planShopStops(
        wants: Map<String, Int>,
        offers: Map<String, Set<String>>,
        limit: Int,
        exempt: Set<String> = emptySet(),
    ): List<ShopStop> {
        val safeLimit = limit.coerceAtLeast(0)
        val ids = wants.keys.take(MAX_SHOP_ITEMS)
        if (ids.isEmpty()) return emptyList()

        val counts = IntArray(ids.size) { idx -> (wants[ids[idx]] ?: 0).coerceAtLeast(0) }
        val free = BooleanArray(ids.size) { idx -> ids[idx] in exempt }

        fun coverage(mask: Int): Int {
            var limited = 0
            var other = 0
            for (bit in ids.indices) {
                if ((mask and (1 shl bit)) == 0) continue
                if (free[bit]) {
                    other += 1
                } else {
                    limited += counts[bit]
                }
            }
            return other + minOf(limited, safeLimit)
        }

        // 卖的东西一样的店只留第一家；别家全都有的劣势店直接剔除
        val starsByMask = LinkedHashMap<Int, String>()
        for ((star, sold) in offers) {
            var mask = 0
            for (bit in ids.indices) {
                if (counts[bit] > 0 && (safeLimit > 0 || free[bit]) && ids[bit] in sold) {
                    mask = mask or (1 shl bit)
                }
            }
            if (mask != 0 && !starsByMask.containsKey(mask)) {
                starsByMask[mask] = star
            }
        }
        if (starsByMask.isEmpty()) return emptyList()

        val allMasks = starsByMask.keys.toList()
        val shops = allMasks
            .filter { mask -> allMasks.none { other -> other != mask && (other and mask) == mask } }
            .sortedByDescending { coverage(it) }
        if (shops.isEmpty()) return emptyList()

        var unionMask = 0
        for (mask in shops) {
            unionMask = unionMask or mask
        }
        val goal = coverage(unionMask)
        if (goal <= 0) return emptyList()

        val bestSingle = coverage(shops[0])
        fun combine(from: Int, bits: Int, stopsLeft: Int): List<Int>? {
            val currentCov = coverage(bits)
            if (currentCov >= goal) return emptyList()
            if (stopsLeft <= 0 || currentCov + bestSingle * stopsLeft < goal) return null
            for (index in from until shops.size) {
                val rest = combine(index + 1, bits or shops[index], stopsLeft - 1)
                if (rest != null) return listOf(shops[index]) + rest
            }
            return null
        }

        var chosen: List<Int>? = null
        for (stopCount in 1..EXACT_SHOP_STOPS) {
            chosen = combine(from = 0, bits = 0, stopsLeft = stopCount)
            if (chosen != null) break
        }
        if (chosen == null) {
            val greedy = ArrayList<Int>()
            var bits = 0
            var currentCov = 0
            while (currentCov < goal) {
                var nextMask = shops[0]
                var nextCov = coverage(bits or nextMask)
                for (i in 1 until shops.size) {
                    val candidate = shops[i]
                    val cov = coverage(bits or candidate)
                    if (cov > nextCov) {
                        nextMask = candidate
                        nextCov = cov
                    }
                }
                if (nextCov <= currentCov) break
                greedy.add(nextMask)
                bits = bits or nextMask
                currentCov = nextCov
            }
            chosen = greedy
        }

        var remainingQuota = safeLimit
        var boughtMask = 0
        val stops = ArrayList<ShopStop>(chosen.size)
        for (mask in chosen) {
            val items = ArrayList<ShopStopItem>()
            for (bit in ids.indices) {
                val bitFlag = 1 shl bit
                if ((mask and bitFlag) == 0 || (boughtMask and bitFlag) != 0) continue
                val count = if (free[bit]) counts[bit] else minOf(counts[bit], remainingQuota)
                if (count <= 0) continue
                items.add(ShopStopItem(id = ids[bit], count = count))
                if (!free[bit]) remainingQuota -= count
                boughtMask = boughtMask or bitFlag
            }
            if (items.isNotEmpty()) {
                stops.add(ShopStop(starCode = starsByMask.getValue(mask), items = items))
            }
        }
        return stops
    }

    /**
     * 基于同批在售查询快照与当前剩余额度计算完整选店路线及 5 类缺口统计（对齐 `shoppingPlan.ts::shoppingPlan`）。
     * 改动清单件数或剩余额度时可直接复用已有查询快照重算，无需重新发网。
     */
    fun shoppingPlan(
        wants: Map<String, ShoppingListItem>,
        search: ShoppingOffers,
        skipped: Set<String>,
        left: Int,
        catalog: AggregatorShopCatalog,
    ): ShoppingPlanResult {
        val counts = LinkedHashMap<String, Int>()
        val exempt = HashSet<String>()
        for ((id, item) in wants) {
            if (id in search.names) {
                counts[id] = item.quantity
                if (!catalog.usesVisitAllowance(item.itemName, item.catalogCategory)) {
                    exempt.add(id)
                }
            }
        }

        val chosen = chooseShops(
            wants = counts,
            availability = ShopAvailability(offers = search.offers, failed = search.failed),
            skipped = skipped,
            left = left,
            exempt = exempt,
        )
        val failedSet = chosen.failed.toHashSet()
        val unsoldSet = chosen.unsold.toHashSet()
        val skippedOnlySet = chosen.skippedOnly.toHashSet()

        var total = 0
        for (item in wants.values) {
            total += item.quantity
        }

        val assigned = LinkedHashMap<String, Pair<Int, Int>>()
        var pieces = 0
        chosen.stops.forEachIndexed { idx, stop ->
            for (line in stop.items) {
                assigned[line.id] = (idx + 1) to line.count
                pieces += line.count
            }
        }

        val rows = LinkedHashMap<String, ShoppingAllocation>(wants.size)
        val gaps = LinkedHashMap<ShoppingGapReason, MutableList<ShoppingGapEntry>>()
        for ((id, item) in wants) {
            val order = assigned[id]
            val count = order?.second ?: 0
            val missing = item.quantity - count
            val reason = when {
                missing <= 0 -> null
                id !in counts -> ShoppingGapReason.UNCHECKED
                id in failedSet -> ShoppingGapReason.FAILED
                id in unsoldSet -> ShoppingGapReason.UNSOLD
                id in skippedOnlySet -> ShoppingGapReason.SKIPPED
                else -> ShoppingGapReason.OVER_LIMIT
            }
            rows[id] = ShoppingAllocation(
                stop = order?.first,
                count = count,
                missing = missing,
                reason = reason,
            )
            if (reason != null) {
                gaps.getOrPut(reason) { ArrayList() }.add(
                    ShoppingGapEntry(name = item.itemName, count = missing),
                )
            }
        }

        var charged = 0
        for ((id, pair) in assigned) {
            if (id !in exempt) {
                charged += pair.second
            }
        }

        return ShoppingPlanResult(
            stops = chosen.stops,
            rows = rows,
            gaps = gaps.mapValues { it.value.toList() },
            pieces = pieces,
            total = total,
            charged = charged,
        )
    }

    /**
     * 整店一次性扣减计算（对齐 `shoppingPlan.ts::afterShoppingStop`）：
     * 任意行数量非法、重复商品 ID 或目标物品已不在当前清单中均整体拒绝返回 `null`，绝不部分扣减。
     */
    fun afterShoppingStop(
        before: List<ShoppingListItem>,
        stop: ShopStop,
        catalog: AggregatorShopCatalog,
    ): ShoppingStopApplyResult? {
        if (stop.items.isEmpty()) return null
        val due = LinkedHashMap<String, Int>(stop.items.size)
        for (line in stop.items) {
            val normId = ShoppingListStore.normalizeItemName(line.id)
            if (normId.isEmpty() || line.count < 1 || due.containsKey(normId)) return null
            due[normId] = line.count
        }

        val after = ArrayList<ShoppingListItem>(before.size)
        var pieces = 0
        var charged = 0
        for (item in before) {
            val id = ShoppingListStore.normalizeItemName(item.itemName)
            val count = due[id]
            if (count == null) {
                after.add(item)
                continue
            }
            if (count > item.quantity) return null
            if (count < item.quantity) {
                after.add(item.copy(quantity = item.quantity - count))
            }
            pieces += count
            if (catalog.usesVisitAllowance(item.itemName, item.catalogCategory)) {
                charged += count
            }
            due.remove(id)
        }
        return if (due.isNotEmpty()) {
            null
        } else {
            ShoppingStopApplyResult(after = after, pieces = pieces, charged = charged)
        }
    }

    /**
     * 执行一家店的「买好了」（对齐 `flows/shoppingStops.ts::buyShoppingStop`）：
     * 1. 校验账号、区服、营业日及额度快照未漂移且额度充足；
     * 2. 先原子 CAS 写入扣减后的购物清单；写盘失败或清单已被他人编辑时绝不扣减额度；
     * 3. 清单保存成功后才扣减受限件数（种子/杂货 `charged == 0` 时不触碰额度）。
     */
    fun buyShoppingStop(
        accountKey: String,
        source: AggregatorSource,
        dayKey: String,
        currentAccountKey: String,
        currentSource: AggregatorSource,
        currentDayKey: String,
        quotaBefore: ShopPurchaseQuotaSnapshot,
        currentQuota: ShopPurchaseQuotaSnapshot,
        before: List<ShoppingListItem>,
        stop: ShopStop,
        catalog: AggregatorShopCatalog,
        replaceBatch: (expected: List<ShoppingListItem>, next: List<ShoppingListItem>) -> Boolean,
        deductQuota: (amount: Int) -> ShopPurchaseQuotaSnapshot?,
    ): ShoppingStopReceipt? {
        val change = afterShoppingStop(before = before, stop = stop, catalog = catalog) ?: return null
        if (change.charged > quotaBefore.left) return null
        if (accountKey != currentAccountKey ||
            source != currentSource ||
            dayKey != currentDayKey ||
            quotaBefore != currentQuota
        ) {
            return null
        }
        if (!replaceBatch(before, change.after)) return null
        val quotaAfter = if (change.charged > 0) {
            val deducted = deductQuota(change.charged)
            if (deducted == null) {
                // 额度扣减失败时尝试原子回滚购物清单，防止清单已扣减但额度未扣且无撤销凭据
                replaceBatch(change.after, before)
                return null
            }
            deducted
        } else {
            quotaBefore
        }
        return ShoppingStopReceipt(
            accountKey = accountKey,
            source = source,
            dayKey = dayKey,
            quotaBefore = quotaBefore,
            quotaAfter = quotaAfter,
            before = before,
            after = change.after,
            pieces = change.pieces,
            charged = change.charged,
        )
    }

    /**
     * 原位撤销最近一家店的「买好了」（对齐 `flows/shoppingStops.ts::undoShoppingStop`）：
     * 仅在账号、区服、营业日、额度快照与当前清单均与上次操作后状态完全吻合时才回滚，防串号/跨日/覆盖新编辑。
     */
    fun undoShoppingStop(
        currentAccountKey: String,
        currentSource: AggregatorSource,
        currentDayKey: String,
        receipt: ShoppingStopReceipt,
        currentQuota: ShopPurchaseQuotaSnapshot,
        replaceBatch: (expected: List<ShoppingListItem>, next: List<ShoppingListItem>) -> Boolean,
        restoreQuota: (expected: ShopPurchaseQuotaSnapshot, addBack: Int) -> Boolean,
    ): Boolean {
        if (receipt.accountKey != currentAccountKey ||
            receipt.source != currentSource ||
            receipt.dayKey != currentDayKey ||
            receipt.quotaAfter != currentQuota
        ) {
            return false
        }
        if (!replaceBatch(receipt.after, receipt.before)) return false
        if (receipt.charged > 0 && !restoreQuota(receipt.quotaAfter, receipt.charged)) {
            // 额度还原失败时尝试将购物清单回滚至撤销前状态并如实返回 false，绝不静默吞失败
            replaceBatch(receipt.before, receipt.after)
            return false
        }
        return true
    }
}

@Serializable
private data class AccountShopQuotaFile(
    val schemaVersion: Int = SCHEMA_VERSION,
    val dayKey: String = "",
    val remaining: Int = DAILY_VISIT_PURCHASES,
    val revision: Long = 0L,
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/**
 * 按游戏账号隔离、按商店营业日自动重置的家具/服饰每日共用购买额度存储（零明文 UID）。
 *
 * - `rootDir == null` 时运行纯内存模式（便于单测与无盘调用）；
 * - 跨日（`dayKey` 变更）自动复位为 [DAILY_VISIT_PURCHASES]（5 件），旧日凭据无法通过快照校验。
 */
class ShopPurchaseQuotaStore(
    private val rootDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(
        rootDir = File((context.applicationContext ?: context).filesDir, DIR_NAME),
    )

    private val lock = Any()
    private val stateByDigest = HashMap<String, AccountShopQuotaFile>()
    private val guardsByDigest = HashMap<String, GuardedJsonStore<AccountShopQuotaFile>>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    fun snapshot(accountKey: String, dayKey: String): ShopPurchaseQuotaSnapshot = synchronized(lock) {
        val state = readNormalizedLocked(accountKey, dayKey)
        ShopPurchaseQuotaSnapshot(
            accountKey = accountKey,
            dayKey = dayKey,
            left = state.remaining,
            revision = state.revision,
        )
    }

    fun matches(
        snapshot: ShopPurchaseQuotaSnapshot,
        currentAccountKey: String,
        currentDayKey: String,
    ): Boolean {
        if (snapshot.accountKey != currentAccountKey || snapshot.dayKey != currentDayKey) return false
        return snapshot(currentAccountKey, currentDayKey) == snapshot
    }

    fun setRemaining(accountKey: String, dayKey: String, remaining: Int): ShopPurchaseQuotaSnapshot = synchronized(lock) {
        val current = readNormalizedLocked(accountKey, dayKey)
        val clamped = remaining.coerceIn(0, DAILY_VISIT_PURCHASES)
        if (current.dayKey == dayKey && current.remaining == clamped) {
            return@synchronized ShopPurchaseQuotaSnapshot(accountKey, dayKey, current.remaining, current.revision)
        }
        val next = AccountShopQuotaFile(
            schemaVersion = AccountShopQuotaFile.SCHEMA_VERSION,
            dayKey = dayKey,
            remaining = clamped,
            revision = current.revision + 1L,
            updatedAtMs = clock(),
        )
        if (persistLocked(accountKey, next)) {
            ShopPurchaseQuotaSnapshot(accountKey, dayKey, next.remaining, next.revision)
        } else {
            ShopPurchaseQuotaSnapshot(accountKey, dayKey, current.remaining, current.revision)
        }
    }

    fun deduct(accountKey: String, dayKey: String, amount: Int): ShopPurchaseQuotaSnapshot? = synchronized(lock) {
        if (amount < 0) return@synchronized null
        val current = readNormalizedLocked(accountKey, dayKey)
        if (amount == 0) {
            return@synchronized ShopPurchaseQuotaSnapshot(accountKey, dayKey, current.remaining, current.revision)
        }
        if (amount > current.remaining) return@synchronized null
        val next = AccountShopQuotaFile(
            schemaVersion = AccountShopQuotaFile.SCHEMA_VERSION,
            dayKey = dayKey,
            remaining = (current.remaining - amount).coerceIn(0, DAILY_VISIT_PURCHASES),
            revision = current.revision + 1L,
            updatedAtMs = clock(),
        )
        if (persistLocked(accountKey, next)) {
            ShopPurchaseQuotaSnapshot(accountKey, dayKey, next.remaining, next.revision)
        } else {
            null
        }
    }

    fun restoreIfMatches(expected: ShopPurchaseQuotaSnapshot, addBack: Int): Boolean = synchronized(lock) {
        if (addBack < 0) return@synchronized false
        val current = readNormalizedLocked(expected.accountKey, expected.dayKey)
        if (current.remaining != expected.left || current.revision != expected.revision) {
            return@synchronized false
        }
        if (addBack == 0) return@synchronized true
        val next = AccountShopQuotaFile(
            schemaVersion = AccountShopQuotaFile.SCHEMA_VERSION,
            dayKey = expected.dayKey,
            remaining = (current.remaining + addBack).coerceIn(0, DAILY_VISIT_PURCHASES),
            revision = current.revision + 1L,
            updatedAtMs = clock(),
        )
        persistLocked(expected.accountKey, next)
    }

    private fun readNormalizedLocked(accountKey: String, dayKey: String): AccountShopQuotaFile {
        val digest = accountDigest(accountKey)
        val stored = stateByDigest[digest] ?: run {
            val loaded = if (rootDir != null) {
                guardForLocked(digest).load(nowMs = clock())
            } else {
                null
            }
            val initial = loaded ?: AccountShopQuotaFile(dayKey = dayKey, remaining = DAILY_VISIT_PURCHASES)
            stateByDigest[digest] = initial
            initial
        }
        if (stored.dayKey != dayKey) {
            val reset = AccountShopQuotaFile(
                schemaVersion = AccountShopQuotaFile.SCHEMA_VERSION,
                dayKey = dayKey,
                remaining = DAILY_VISIT_PURCHASES,
                revision = stored.revision + 1L,
                updatedAtMs = clock(),
            )
            stateByDigest[digest] = reset
            return reset
        }
        return stored.copy(remaining = stored.remaining.coerceIn(0, DAILY_VISIT_PURCHASES))
    }

    private fun persistLocked(accountKey: String, next: AccountShopQuotaFile): Boolean {
        val digest = accountDigest(accountKey)
        if (rootDir != null) {
            val guard = guardForLocked(digest)
            if (guard.isPersistBlocked) return false
            if (!guard.save(next, nowMs = next.updatedAtMs)) return false
        }
        stateByDigest[digest] = next
        return true
    }

    private fun guardForLocked(digest: String): GuardedJsonStore<AccountShopQuotaFile> =
        guardsByDigest.getOrPut(digest) {
            val target = File(rootDir!!, "quota_$digest.json")
            GuardedJsonStore(
                storeName = "ShopPurchaseQuotaStore",
                fileProvider = { target },
                decoder = { raw ->
                    val parsed = AppJson.Lenient.decodeFromString<AccountShopQuotaFile>(raw)
                    require(parsed.schemaVersion == AccountShopQuotaFile.SCHEMA_VERSION) {
                        "Unsupported shop quota schemaVersion=${parsed.schemaVersion}"
                    }
                    parsed
                },
                encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
                clock = clock,
                sharedErrorFlow = _lastStorageError,
                onWarn = { err, msg -> Timber.w(err, "%s", msg) },
                onError = { err, msg -> Timber.e(err, "%s", msg) },
            )
        }

    companion object {
        const val DIR_NAME: String = "aggregator_shop_quota"

        internal fun accountDigest(accountKey: String): String {
            val normalized = accountKey.trim().ifEmpty { "default" }
            return sha256ShortHex("shop_quota:$normalized", 32)
        }
    }
}
