package com.aliothmoon.maafw.backpack

import com.aliothmoon.maafw.cooking.CookingBackpackState
import java.time.Instant
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/** 每种物品最多区分的星级槽位数（无星级物品固定使用槽位 0，3 星级物品依次映射到槽位 0..2）。 */
const val INVENTORY_MAX_STARS: Int = 3

/**
 * 进程级严格单调 UTC 微秒时钟（对齐上游 PR #1937 `maapetit-inventory/src/balance.rs` `now_us` / `over_us`）。
 *
 * 同一进程内跨线程每次调用都返回严格递增的唯一微秒时间戳，确保先读后扣或连续批次的区间绝不重叠。
 */
object InventoryMicrosecondClock {
    private val lock = Any()
    private var lastIssuedUs: Long = 0L

    /** 返回当前 UTC 微秒时间戳（严格单调递增，进程内永不重复）。 */
    fun nowUs(): Long = synchronized(lock) {
        val instant = Instant.now()
        val wallUs = (instant.epochSecond * 1_000_000L + instant.nano / 1_000L).coerceAtLeast(1L)
        val next = maxOf(lastIssuedUs + 1L, wallUs)
        lastIssuedUs = next
        next
    }

    /**
     * 计算扫描完成时间戳（微秒）：若扫描刚在 1 秒内结束，锚定到单调 [nowUsProvider] 防止毫秒级截断倒挂；
     * 若是历史遗留扫描报告（超过 1 秒），保留其真实早期时间，避免后续制作/编辑被误判覆盖。
     */
    fun overUs(
        timestampMs: Long,
        nowUsProvider: () -> Long = ::nowUs,
    ): Long {
        val now = nowUsProvider()
        if (timestampMs <= 0L) return now
        val told = timestampMs.coerceAtLeast(0L) * 1_000L
        return if (now >= told && now - told < 1_000_000L) now else told
    }

    /** 解析 RFC-3339 / ISO-8601 时间字符串并按 [overUs] 规则换算微秒时间戳。 */
    fun overUsIso(
        isoTimestamp: String?,
        nowUsProvider: () -> Long = ::nowUs,
    ): Long {
        val now = nowUsProvider()
        val trimmed = isoTimestamp?.trim().orEmpty()
        if (trimmed.isEmpty()) return now
        val told = try {
            val instant = Instant.parse(trimmed)
            (instant.epochSecond * 1_000_000L + instant.nano / 1_000L).coerceAtLeast(0L)
        } catch (e: CancellationException) {
            throw e
        } catch (_: Exception) {
            return now
        }
        return if (now >= told && now - told < 1_000_000L) now else told
    }
}

/**
 * 区间 `[startUs, endUs]` 与每物品每星级双时间戳比对后的裁决结果（对齐上游 `balance.rs` `Order`）。
 *
 * - [APPLY]：所有关联星级的历史标记均严格早于 `startUs`（或缓存命中 `cached && mark == endUs`），可安全落账；
 * - [COVERED]：所有关联星级的历史标记均严格晚于 `endUs`，说明已有更新的校准覆盖，幂等跳过；
 * - [REVIEW]：区间与校准/改库时间重叠、跨星级结论不一致或时间窗非法，保留原值并提示重新扫描核对。
 */
@Serializable
enum class BalanceDecision {
    @SerialName("apply")
    APPLY,

    @SerialName("covered")
    COVERED,

    @SerialName("review")
    REVIEW,
}

/**
 * 单来源串行结算幂等游标（对齐上游 PR #1941 `balance.rs` `Cursor`）。
 *
 * 与库存数据同盘原子写入：跨重启重放同一会话仅消费新增批次后缀；早于 `endUs` 的旧会话直接拒收。
 */
@Serializable
data class SettlementCursor(
    val session: String = "",
    val batches: Int = 0,
    val endUs: Long = 0L,
    val review: Boolean = false,
)

/**
 * 账号维度每物品每星级微秒双时间戳账本（对齐上游 PR #1937 + #1941 `balance.rs` `Balances`）。
 *
 * 不变量：
 * - [calibratedUs]：仅在「替换型平衡点」（全量/局部扫描、手动改数、工作台读数替换）推进，赠礼/扣减绝不移动它；
 * - [adjustedUs]：记录增量变更（自动制作扣料/入库、赠礼与撤销）时间，用来拦截迟到读数反推，但不阻断另一笔独立扣减；
 * - [wholeUs]：干净整页扫描时间戳（如 `furniture`/`clothing`），用单时间戳证明未列出的家具在彼时为 0，无需把整本图鉴写进存档；
 * - [applied]：按结算来源（如 `"craft"`）持久化串行游标，彻底防止跨重启重复扣料或入库。
 */
@Serializable
data class InventoryBalances(
    val calibratedUs: Map<String, List<Long>> = emptyMap(),
    val adjustedUs: Map<String, List<Long>> = emptyMap(),
    val wholeUs: Map<String, Long> = emptyMap(),
    val applied: Map<String, SettlementCursor> = emptyMap(),
) {
    fun calibratedFor(itemId: String): List<Long> =
        InventoryBalanceLedger.normalizeLevels(calibratedUs[itemId])

    fun adjustedFor(itemId: String): List<Long> =
        InventoryBalanceLedger.normalizeLevels(adjustedUs[itemId])

    fun withCalibrated(itemId: String, levels: Iterable<Int>, atUs: Long): InventoryBalances =
        copy(calibratedUs = InventoryBalanceLedger.calibrate(calibratedUs, itemId, levels, atUs))

    fun withCalibratedBatch(touched: Map<String, Set<Int>>, atUs: Long): InventoryBalances {
        if (touched.isEmpty() || atUs <= 0L) return this
        var next = calibratedUs
        for ((id, levels) in touched) {
            next = InventoryBalanceLedger.calibrate(next, id, levels, atUs)
        }
        return copy(calibratedUs = next)
    }

    fun withAdjusted(itemId: String, levels: Iterable<Int>, atUs: Long): InventoryBalances =
        copy(adjustedUs = InventoryBalanceLedger.calibrate(adjustedUs, itemId, levels, atUs))

    fun withWhole(section: BagSectionId, atUs: Long): InventoryBalances {
        if (atUs <= 0L) return this
        val prev = wholeUs[section.key] ?: 0L
        if (atUs <= prev) return this
        return copy(wholeUs = wholeUs + (section.key to atUs))
    }

    fun withCursor(source: String, cursor: SettlementCursor): InventoryBalances {
        val key = source.trim()
        if (key.isEmpty()) return this
        return copy(applied = applied + (key to cursor))
    }
}

/**
 * 每物品每星级微秒时间戳裁决与校准纯函数引擎（严格对齐上游 PR #1937 + #1941 `balance.rs`）。
 */
object InventoryBalanceLedger {
    const val MAX_STARS: Int = INVENTORY_MAX_STARS
    const val MAX_BALANCE_ITEMS: Int = 4096

    val ZERO_LEVELS: List<Long> = listOf(0L, 0L, 0L)

    fun normalizeLevels(raw: List<Long>?): List<Long> {
        if (raw == null || raw.isEmpty()) return ZERO_LEVELS
        return List(MAX_STARS) { idx -> raw.getOrElse(idx) { 0L }.coerceAtLeast(0L) }
    }

    /** 单调推进 [itemId] 指定星级槽位 `0 until MAX_STARS` 的微秒时间戳。 */
    fun calibrate(
        table: Map<String, List<Long>>,
        itemId: String,
        levels: Iterable<Int>,
        atUs: Long,
    ): Map<String, List<Long>> {
        val id = itemId.trim()
        if (id.isEmpty() || atUs <= 0L) return table
        val existing = normalizeLevels(table[id])
        val updated = existing.toMutableList()
        var changed = false
        for (level in levels) {
            if (level in 0 until MAX_STARS && atUs > updated[level]) {
                updated[level] = atUs
                changed = true
            }
        }
        if (!changed) return table
        val next = LinkedHashMap<String, List<Long>>(table.size + 1)
        next.putAll(table)
        next[id] = updated.toList()
        return next
    }

    /**
     * 区间 `[startUs, endUs]` 裁决函数（精确移植上游 `balance.rs::decide`）：
     * - 当 [adjustedUs] 为 `null` 时仅与替换型校准 [calibratedUs] 比对（适用于独立扣减判断）；
     * - 当 [adjustedUs] 非空时取 `max(calibratedUs[i], adjustedUs[i])`（适用于读数覆盖判断，防迟到读数吞掉较新的赠礼或扣减）。
     */
    fun decide(
        calibratedUs: Map<String, List<Long>>,
        adjustedUs: Map<String, List<Long>>? = null,
        itemId: String,
        levels: IntRange,
        startUs: Long,
        endUs: Long,
        cached: Boolean = false,
    ): BalanceDecision {
        if (startUs <= 0L || startUs > endUs || levels.isEmpty() || levels.first < 0 || levels.last >= MAX_STARS) {
            return BalanceDecision.REVIEW
        }
        val replaced = normalizeLevels(calibratedUs[itemId])
        val adjusted = normalizeLevels(adjustedUs?.get(itemId))
        val marks = levels.map { i -> maxOf(replaced[i], adjusted[i]) }
        return order(marks, startUs, endUs, cached)
    }

    /**
     * 按星级语义裁决：`star == 0` 表示未知星级，覆盖全部 `0 until totalLevels`；
     * `star in 1..MAX_STARS` 仅检查对应星级槽位 `star - 1`。
     */
    fun decideForStar(
        calibratedUs: Map<String, List<Long>>,
        adjustedUs: Map<String, List<Long>>? = null,
        itemId: String,
        star: Int,
        totalLevels: Int = 1,
        startUs: Long,
        endUs: Long,
        cached: Boolean = false,
    ): BalanceDecision {
        val safeTotal = totalLevels.coerceIn(1, MAX_STARS)
        val range = when {
            star == 0 -> 0 until safeTotal
            star in 1..safeTotal -> (star - 1)..(star - 1)
            else -> return BalanceDecision.REVIEW
        }
        return decide(
            calibratedUs = calibratedUs,
            adjustedUs = adjustedUs,
            itemId = itemId,
            levels = range,
            startUs = startUs,
            endUs = endUs,
            cached = cached,
        )
    }

    /**
     * 成品入库区间裁决（对齐上游 PR #1941 `Balances::addition`）：
     * 同时参考单物品 `calibratedUs[itemId][0]` 与整页完整扫描 `wholeUs[section.key]`，
     * 防止早于完整扫描的旧制作批次在零库存整扫后重复入库。
     */
    fun decideAddition(
        balances: InventoryBalances,
        itemId: String,
        section: BagSectionId,
        startUs: Long,
        endUs: Long,
    ): BalanceDecision {
        if (startUs <= 0L || startUs > endUs) return BalanceDecision.REVIEW
        val itemMark = balances.calibratedFor(itemId)[0]
        val wholeMark = balances.wholeUs[section.key]?.coerceAtLeast(0L) ?: 0L
        return order(listOf(maxOf(itemMark, wholeMark)), startUs, endUs, cached = false)
    }

    private fun order(
        marks: List<Long>,
        startUs: Long,
        endUs: Long,
        cached: Boolean,
    ): BalanceDecision = when {
        marks.all { mark -> mark < startUs || (cached && mark == endUs) } -> BalanceDecision.APPLY
        marks.all { mark -> mark > endUs } -> BalanceDecision.COVERED
        else -> BalanceDecision.REVIEW
    }
}

/**
 * 游戏背包六大页签枚举（按游戏内页签顺序排列，对齐上游 PR #1606 `bagLiving.ts` / `backpack_counts.rs`）。
 *
 * 注意：[CLOTHING] 在 C++ 识别/图鉴侧页签名为 `"Clothes"`，[OTHERS] 为 `"Other"`，
 * 与持久化键名（`"clothing"` / `"others"`）不同，必须通过 [key] 与 [cppTabName] 显式区分。
 */
@Serializable
enum class BagSectionId(
    val key: String,
    val cppTabName: String,
) {
    @SerialName("consumables")
    CONSUMABLES("consumables", "Consumables"),

    @SerialName("planting")
    PLANTING("planting", "Planting"),

    @SerialName("creatures")
    CREATURES("creatures", "Creatures"),

    @SerialName("clothing")
    CLOTHING("clothing", "Clothes"),

    @SerialName("furniture")
    FURNITURE("furniture", "Furniture"),

    @SerialName("others")
    OTHERS("others", "Other"),
    ;

    companion object {
        private val byKeyLower: Map<String, BagSectionId> =
            entries.associateBy { it.key.lowercase(Locale.ROOT) }

        private val byCppTabLower: Map<String, BagSectionId> =
            entries.associateBy { it.cppTabName.lowercase(Locale.ROOT) }

        fun fromKey(raw: String): BagSectionId? =
            byKeyLower[raw.trim().lowercase(Locale.ROOT)]

        fun fromCppTabName(raw: String): BagSectionId? =
            byCppTabLower[raw.trim().lowercase(Locale.ROOT)]

        /** 同时兼容持久化键名（如 `"clothing"`/`"others"`）与 C++ 页签名（如 `"Clothes"`/`"Other"`）。 */
        fun parse(raw: String): BagSectionId? {
            val normalized = raw.trim().lowercase(Locale.ROOT)
            if (normalized.isEmpty()) return null
            return byKeyLower[normalized] ?: byCppTabLower[normalized]
        }
    }
}

/**
 * 单个背包页签的持久化快照（上游 PR #1606 / #1617 / #1635 `backpack_counts.rs`）。
 *
 * 不变量：
 * - [items] 仅存放正整数件数或 `null`（认出物品但未看清数量）；
 * - 存在未识别格子（`unknown > 0`）或扫描不完整（`whole == false`）时，上次见过而本次未见到的物品
 *   转入 [carried] 并保留最早扫描时间戳 [carriedAtMs]，避免误判为 0 库存；
 * - 仅当 `source == SOURCE_SCAN && unknown == 0 && whole` 时，未出现在 [items] 中的同页签物品才可确认归零；
 * - [source] 为 [SOURCE_MANUAL] 时，未提及物品绝不可视为 0，只有写入 [edited] 的手动移除项才证明为 0。
 */
@Serializable
data class BagSectionState(
    val items: Map<String, Int?> = emptyMap(),
    val unknown: Int = 0,
    val whole: Boolean = true,
    val source: String = SOURCE_SCAN,
    val updatedAtMs: Long = 0L,
    val carried: Map<String, Int?> = emptyMap(),
    val carriedAtMs: Long? = null,
    val edited: Map<String, Long> = emptyMap(),
    /** 未知/过期基数上叠加已确认增量（如未扫家具页时自动制作产出）得到的下界条目，下一次明确读数或手改后清除。 */
    val minimum: Set<String> = emptySet(),
) {
    val isManual: Boolean get() = source == SOURCE_MANUAL

    /** 上次扫描已识别整页全部格子，未出现的同页签物品可确认不存在。 */
    val isCleanScan: Boolean get() = source == SOURCE_SCAN && unknown == 0 && whole

    companion object {
        const val SOURCE_SCAN: String = "scan"
        const val SOURCE_MANUAL: String = "manual"
    }
}

/**
 * 账号维度六页签背包库存总状态（与 [CookingBackpackState] 并列存储于账号私有目录）。
 */
@Serializable
data class BackpackInventoryState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val sections: Map<String, BagSectionState> = emptyMap(),
    val updatedAtMs: Long = 0L,
    /** 每物品每星级微秒级双时间戳账本与串行结算游标（缺省为空，兼容旧 v1 存档无缝升级）。 */
    val balances: InventoryBalances = InventoryBalances(),
) {
    fun section(id: BagSectionId): BagSectionState? = sections[id.key]

    operator fun get(id: BagSectionId): BagSectionState? = sections[id.key]

    /** 转换为供制作/图鉴消费的统一视图 [BagShelves]（可选合入料理食材库存页）。 */
    fun toBagShelves(cookingState: CookingBackpackState? = null): BagShelves =
        BagShelves.from(this, cookingState)

    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/**
 * 物品持有数量的闭区间估计 `[known, possible]`（对齐上游 PR #1609/#1635 `bagLiving.ts` `HeldCount`）。
 *
 * - [known]：已核实的最小下界（肯定不少于此值）；
 * - [possible]：把未读清、沿用旧数、未扫页签全计入后的上界，无上界时用 [UNBOUNDED]（`Int.MAX_VALUE`）表示 `Infinity`；
 * - 只有 `known == possible && !isUnbounded` 时才存在确定值 [certainCount]；
 * - `known == 0` 并不代表没有，唯有 `possible == 0` 才表示确认无库存。
 */
data class HeldCount(
    val known: Int,
    val possible: Int,
) {
    init {
        require(known >= 0) { "HeldCount.known must be non-negative: $known" }
        require(possible >= known) { "HeldCount.possible ($possible) must be >= known ($known)" }
    }

    val isUnbounded: Boolean get() = possible == UNBOUNDED

    /** 确定数量（确认无货为 `0`），存在任意不确定因素时返回 `null`。 */
    val certainCount: Int? get() = if (known == possible && !isUnbounded) known else null

    companion object {
        const val UNBOUNDED: Int = Int.MAX_VALUE

        val ZERO: HeldCount = HeldCount(0, 0)
        val UNKNOWN: HeldCount = HeldCount(0, UNBOUNDED)

        fun exact(count: Int): HeldCount {
            val safe = count.coerceAtLeast(0)
            return HeldCount(safe, safe)
        }

        fun atLeast(known: Int): HeldCount = HeldCount(known.coerceAtLeast(0), UNBOUNDED)
    }
}

/** 单件物品在某个页签上的观测记录（对齐上游 `bagLiving.ts` `BagEntry`）。 */
data class BagEntry(
    val count: Int?,
    val read: Int? = null,
    val atMs: Long,
    val old: Boolean,
    val edited: Boolean = false,
)

/**
 * 页签级只读货架视图（统一表示六个常规背包页签与料理食材汇总页 `ingredients`）。
 *
 * [read] 仅在 [counts] 对应项为 `null` 且已有部分星级/格子明确读出件数时写入，用于给出下界 `known = read`。
 */
data class BagShelf(
    val atMs: Long,
    val unknown: Int,
    val whole: Boolean = true,
    val counts: Map<String, Int?> = emptyMap(),
    val read: Map<String, Int> = emptyMap(),
    val carried: Map<String, Int?> = emptyMap(),
    val carriedAtMs: Long? = null,
    val edited: Map<String, Long> = emptyMap(),
    val manual: Boolean = false,
) {
    fun entry(itemId: String): BagEntry? {
        if (itemId in counts) {
            val editedAt = edited[itemId]
            return BagEntry(
                count = counts[itemId],
                read = read[itemId],
                atMs = editedAt ?: atMs,
                old = false,
                edited = editedAt != null,
            )
        }
        if (itemId in carried) {
            return BagEntry(
                count = carried[itemId],
                atMs = carriedAtMs ?: atMs,
                old = true,
                edited = false,
            )
        }
        return null
    }
}

/**
 * 六页签背包与料理食材库存的统一只读聚合视图（对应上游 `BagShelves`）。
 */
data class BagShelves(
    val sections: Map<BagSectionId, BagShelf> = emptyMap(),
    val ingredients: BagShelf? = null,
) {
    fun section(id: BagSectionId): BagShelf? = sections[id]

    /**
     * 在全部货架中查找指定物品：非沿用旧数（`old == false`）优先，同为最新或同为旧数时取时间更新者。
     * 对齐上游 `bagLiving.ts` `findInBag`。
     */
    fun findInBag(itemId: String): BagEntry? {
        val id = itemId.trim()
        if (id.isEmpty()) return null
        var best: BagEntry? = null
        fun consider(candidate: BagEntry?) {
            if (candidate == null) return
            val prev = best
            if (prev == null ||
                (prev.old && !candidate.old) ||
                (prev.old == candidate.old && candidate.atMs > prev.atMs)
            ) {
                best = candidate
            }
        }
        for (shelf in sections.values) {
            consider(shelf.entry(id))
        }
        consider(ingredients?.entry(id))
        return best
    }

    companion object {
        val EMPTY: BagShelves = BagShelves()

        fun from(
            inventory: BackpackInventoryState,
            cookingState: CookingBackpackState? = null,
        ): BagShelves {
            val map = LinkedHashMap<BagSectionId, BagShelf>(BagSectionId.entries.size)
            for (sectionId in BagSectionId.entries) {
                val state = inventory.sections[sectionId.key] ?: continue
                val shelfCounts: Map<String, Int?>
                val shelfRead: Map<String, Int>
                if (state.minimum.isEmpty()) {
                    shelfCounts = state.items
                    shelfRead = emptyMap()
                } else {
                    val countsMap = LinkedHashMap<String, Int?>(state.items.size)
                    val readMap = LinkedHashMap<String, Int>(state.minimum.size)
                    for ((id, count) in state.items) {
                        if (id in state.minimum && count != null && count > 0) {
                            // 仅已知下界（如未知基数上制作入库）：counts 记 null + read 记下界，
                            // 让 CraftMaterialCatalog.heldCount 自然推导出 HeldCount(known=count, possible=UNBOUNDED)
                            countsMap[id] = null
                            readMap[id] = count
                        } else {
                            countsMap[id] = count
                        }
                    }
                    shelfCounts = countsMap
                    shelfRead = readMap
                }
                map[sectionId] = BagShelf(
                    atMs = state.updatedAtMs,
                    unknown = state.unknown,
                    whole = state.whole,
                    counts = shelfCounts,
                    read = shelfRead,
                    carried = state.carried,
                    carriedAtMs = state.carriedAtMs,
                    edited = state.edited,
                    manual = state.isManual,
                )
            }
            val ingredientShelf = cookingState?.let(::fromCookingState)
            return BagShelves(sections = map, ingredients = ingredientShelf)
        }

        /**
         * 将 [CookingBackpackState] 投影为统一 [BagShelf]（对齐上游 `bagLiving.ts` `ingredientShelf`）：
         * - 任一星级未盘点（`unreadLevels`）或存在未读清格子（`unresolved`）时，总数记为 `null`，已读合计写入 [BagShelf.read]；
         * - 各星级均已核实且合计为 `0` 时，视为确认清零并写入 [BagShelf.edited]，避免在局部库存下被误判为未知。
         */
        fun fromCookingState(cookingState: CookingBackpackState): BagShelf {
            val counts = LinkedHashMap<String, Int?>()
            val read = LinkedHashMap<String, Int>()
            val edited = LinkedHashMap<String, Long>()
            val unresolvedByMaterial = LinkedHashMap<String, Int>()
            var unknownWithoutMaterial = 0

            for (stack in cookingState.unresolved) {
                val id = stack.materialId.trim()
                if (id.isEmpty()) {
                    unknownWithoutMaterial++
                } else {
                    unresolvedByMaterial[id] = (unresolvedByMaterial[id] ?: 0) + 1
                }
            }

            val allMaterialIds = LinkedHashSet<String>(cookingState.ingredients.size + unresolvedByMaterial.size)
            allMaterialIds.addAll(cookingState.ingredients.keys)
            allMaterialIds.addAll(unresolvedByMaterial.keys)

            for (rawId in allMaterialIds) {
                val id = rawId.trim()
                if (id.isEmpty()) continue
                val starCounts = cookingState.ingredients[id]
                val sum = starCounts?.sumOf { it.coerceAtLeast(0) } ?: 0
                val hasUnresolved = (unresolvedByMaterial[id] ?: 0) > 0
                val hasUnread = !cookingState.unreadLevels[id].isNullOrEmpty() ||
                    (starCounts == null && cookingState.coverage == CookingBackpackState.COVERAGE_PARTIAL)

                when {
                    hasUnresolved || (sum > 0 && hasUnread) -> {
                        counts[id] = null
                        if (sum > 0) read[id] = sum
                    }
                    sum > 0 -> {
                        counts[id] = sum
                    }
                    starCounts != null && !hasUnread -> {
                        edited[id] = cookingState.updatedAtMs
                    }
                }
            }

            return BagShelf(
                atMs = cookingState.updatedAtMs,
                unknown = unknownWithoutMaterial,
                whole = cookingState.coverage == CookingBackpackState.COVERAGE_FULL && unknownWithoutMaterial == 0,
                counts = counts,
                read = read,
                edited = edited,
                manual = false,
            )
        }
    }
}
