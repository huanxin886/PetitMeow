package com.aliothmoon.maafw.backpack

import com.aliothmoon.maafw.cooking.CookingBackpackState
import java.util.Locale
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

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
                map[sectionId] = BagShelf(
                    atMs = state.updatedAtMs,
                    unknown = state.unknown,
                    whole = state.whole,
                    counts = state.items,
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
