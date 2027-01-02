package com.aliothmoon.maafw.cooking

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.put
import timber.log.Timber

/** 料理处置规划模式：按性价比阈值卖出，或按目标保留体力反推去留。 */
enum class DishDisposalMode(val id: String) {
    RATIO("ratio"),
    RESERVE("reserve"),
    ;

    companion object {
        fun fromRaw(raw: String?): DishDisposalMode = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "reserve" -> RESERVE
            else -> RATIO
        }
    }
}

/** C++ `PetitGlenSellDishes` 扫价返回的单格/单价档料理记录。 */
@Serializable
data class ScannedDishSlot(
    val name: String,
    @SerialName("unit_price") val unitPrice: Int,
    val stamina: Int = 0,
    val count: Int = 1,
    @SerialName("is_buff") val isBuff: Boolean = false,
    @SerialName("is_miracle") val isMiracle: Boolean = false,
    @SerialName("slot_index") val slotIndex: Int = -1,
    @SerialName("unit_prices") val unitPrices: List<Int> = emptyList(),
    @SerialName("slot_unit_prices") val slotUnitPrices: List<Int> = emptyList(),
    @SerialName("mixed_price") val mixedPrice: Boolean = false,
) {
    /** 每点体力可换取的碎钱（性价比，值越高越适合卖出；无体力菜视为正无穷优先可售）。 */
    val coinsPerStamina: Double
        get() = computeCoinsPerStamina(unitPrice, stamina)

    /** 若携带逐份价格数组则直接返回，否则按 count 展开为等长单价列表。 */
    fun resolvedUnitPrices(): List<Int> {
        val validCount = count.coerceAtLeast(0)
        if (validCount == 0) return emptyList()
        if (unitPrices.size == validCount && unitPrices.all { it > 0 }) {
            return unitPrices
        }
        return List(validCount) { unitPrice.coerceAtLeast(0) }
    }

    /** 若携带完整原格逐份价格数组则直接返回，否则退回当前条目的逐份价格列表。 */
    fun resolvedSlotUnitPrices(): List<Int> {
        if (slotUnitPrices.isNotEmpty() && slotUnitPrices.all { it > 0 }) {
            return slotUnitPrices
        }
        return resolvedUnitPrices()
    }
}

/** 单次格连料理扫价完整快照。 */
@Serializable
data class DishScanSnapshot(
    @SerialName("schema_version") val schemaVersion: Int = 1,
    @SerialName("scan_id") val scanId: String = "",
    val dishes: List<ScannedDishSlot> = emptyList(),
    @SerialName("skipped_count") val skippedCount: Int = 0,
    val truncated: Boolean = false,
    val receivedAtMs: Long = 0L,
)

/** 扫价实时进度载荷。 */
@Serializable
data class DishScanProgress(
    @SerialName("scan_id") val scanId: String = "",
    val page: Int = 0,
    @SerialName("slots_scanned") val slotsScanned: Int = 0,
    @SerialName("dishes_found") val dishesFound: Int = 0,
    @SerialName("skipped_count") val skippedCount: Int = 0,
)

/** C++ `preselect` 预选完成汇总（绝对不含自动出售）。 */
@Serializable
data class DishPreselectSummary(
    @SerialName("scan_id") val scanId: String = "",
    @SerialName("selected_slots") val selectedSlots: Int = 0,
    @SerialName("selected_portions") val selectedPortions: Int = 0,
    @SerialName("estimated_coins") val estimatedCoins: Int = 0,
    @SerialName("skipped_protected") val skippedProtected: Int = 0,
    @SerialName("skipped_mismatch") val skippedMismatch: Int = 0,
    @SerialName("skipped_mixed_price_manual") val skippedMixedPriceManual: Int = 0,
    @SerialName("sold_clicked") val soldClicked: Boolean = false,
)

/** 料理处置规划输入配置（默认开启增益菜与奇迹盛宴双保护）。 */
data class DishDisposalConfig(
    val mode: DishDisposalMode = DishDisposalMode.RATIO,
    val ratioThreshold: Double = DEFAULT_RATIO_THRESHOLD,
    val reserveStaminaTarget: Int = DEFAULT_RESERVE_STAMINA,
    val protectBuff: Boolean = true,
    val protectMiracle: Boolean = true,
    /** 按 `DishDisposalPlanner.tierKey(name, unitPrice)` 索引的手动微调待售份数。 */
    val manualOverrides: Map<String, Int> = emptyMap(),
) {
    companion object {
        const val DEFAULT_RATIO_THRESHOLD: Double = 3.0
        const val DEFAULT_RESERVE_STAMINA: Int = 300
    }
}

/** 同一料理下单个售价档位的规划结果。 */
data class DishPriceTierPlan(
    val tierKey: String,
    val name: String,
    val unitPrice: Int,
    val stamina: Int,
    val ownedCount: Int,
    val sellCount: Int,
    val isManualOverride: Boolean,
    val isProtected: Boolean,
    val slotIndices: List<Int>,
    val expectedUnitPrices: List<Int>,
    val coinsPerStamina: Double,
) {
    val keptCount: Int get() = (ownedCount - sellCount).coerceAtLeast(0)
    val sellCoins: Int get() = sellCount * unitPrice
    val keptStamina: Int get() = keptCount * stamina.coerceAtLeast(0)
}

/** 按同种料理聚合的规划展示行（展开后可见各单价档并单独微调）。 */
data class DishGroupPlan(
    val name: String,
    val stamina: Int,
    val isBuff: Boolean,
    val isMiracle: Boolean,
    val isProtected: Boolean,
    val tiers: List<DishPriceTierPlan>,
) {
    val totalOwned: Int get() = tiers.sumOf { it.ownedCount }
    val totalSell: Int get() = tiers.sumOf { it.sellCount }
    val totalSellCoins: Int get() = tiers.sumOf { it.sellCoins }
    val totalKeptStamina: Int get() = tiers.sumOf { it.keptStamina }
    val minUnitPrice: Int get() = tiers.minOfOrNull { it.unitPrice } ?: 0
    val maxUnitPrice: Int get() = tiers.maxOfOrNull { it.unitPrice } ?: 0
    val minCoinsPerStamina: Double get() = tiers.minOfOrNull { it.coinsPerStamina } ?: 0.0
    val maxCoinsPerStamina: Double get() = tiers.maxOfOrNull { it.coinsPerStamina } ?: 0.0
    val hasMultiplePrices: Boolean get() = tiers.size > 1
}

/** 传给 C++ `PetitGlenSellDishes` 预选模式的单格目标项（严格按物理槽位粒度拆条）。 */
@Serializable
data class DishPreselectPlanItem(
    val name: String,
    @SerialName("unit_price") val unitPrice: Int,
    @SerialName("sell_count") val sellCount: Int,
    @SerialName("slot_index") val slotIndex: Int = -1,
    @SerialName("expected_unit_prices") val expectedUnitPrices: List<Int> = emptyList(),
    @SerialName("mixed_price") val mixedPrice: Boolean = false,
)

/** 料理处置完整规划结果。 */
data class DishDisposalPlan(
    val groups: List<DishGroupPlan>,
    val preselectItems: List<DishPreselectPlanItem>,
    val keptStamina: Int,
    val totalStamina: Int,
    val sellCount: Int,
    val sellCoins: Int,
    val protectedDishCount: Int,
    val staminaShortage: Boolean,
    val hasManualOverrides: Boolean,
    /** 同格混价且被保留档阻隔、无法完全通过安全前缀预选的槽位索引列表（供人工处理）。 */
    val skippedMixedPriceSlotIndices: List<Int> = emptyList(),
) {
    val totalOwnedCount: Int get() = groups.sumOf { it.totalOwned }
}

/** 计算单份料理售价体力比（碎钱 / 体力）；体力 <= 0 时返回正无穷表示无体力消耗顾虑。 */
fun computeCoinsPerStamina(unitPrice: Int, stamina: Int): Double {
    if (unitPrice <= 0) return 0.0
    if (stamina <= 0) return Double.POSITIVE_INFINITY
    return unitPrice.toDouble() / stamina.toDouble()
}

/**
 * 料理处置纯规划引擎（无 Android 依赖，纯 JVM 可单测）：
 * - 支持「按性价比卖出（RATIO）」与「按保留体力（RESERVE）」双模式；
 * - 硬保护增益料理与奇迹盛宴（勾选保护时强制待售为 0，手动覆盖亦不得穿透）；
 * - 按 `(name, unitPrice)` 分档汇总同种料理，支持展开逐档手动微调待售份数；
 * - 序列化供 C++ `PetitGlenSellDishes` 消费的 `plan_json`，永久锁死 `auto_confirm_sell = false`。
 */
object DishDisposalPlanner {

    private const val TIER_KEY_SEPARATOR = "\u0000"

    /** 生成 `(name, unitPrice)` 单价档稳定键。 */
    fun tierKey(name: String, unitPrice: Int): String = "${name.trim()}$TIER_KEY_SEPARATOR$unitPrice"

    private data class AggregatedTier(
        val key: String,
        val name: String,
        val unitPrice: Int,
        var stamina: Int,
        var ownedCount: Int,
        var isBuff: Boolean,
        var isMiracle: Boolean,
        val slotIndices: MutableList<Int>,
        val expectedUnitPrices: MutableList<Int>,
    )

    private data class PhysicalSlotEntry(
        val name: String,
        val slotIndex: Int,
        val inputOrder: Int,
        var isMixed: Boolean = false,
        var slotUnitPrices: List<Int> = emptyList(),
        val countsByPrice: LinkedHashMap<Int, Int> = LinkedHashMap(),
        var totalCount: Int = 0,
    )

    /**
     * 基于扫价结果与处置策略计算每道菜与每个单价档的待售份数。
     *
     * @param dishes 格连出售页扫价条目
     * @param config 处置模式、阈值/保留体力目标、保护开关与手动微调覆盖
     * @param recipesByName 可选本地菜谱目录（按中文名或 ID 索引），用于补全扫描缺失的体力/增益/奇迹属性
     */
    fun plan(
        dishes: List<ScannedDishSlot>,
        config: DishDisposalConfig,
        recipesByName: Map<String, CookingRecipe> = emptyMap(),
    ): DishDisposalPlan {
        if (dishes.isEmpty()) {
            val short = config.mode == DishDisposalMode.RESERVE && config.reserveStaminaTarget > 0
            return DishDisposalPlan(
                groups = emptyList(),
                preselectItems = emptyList(),
                keptStamina = 0,
                totalStamina = 0,
                sellCount = 0,
                sellCoins = 0,
                protectedDishCount = 0,
                staminaShortage = short,
                hasManualOverrides = false,
            )
        }

        // 1. 按 (name, unitPrice) 合并同价档（供 UI 分档展示），同时按物理槽位保留逐格结构（供 C++ 按槽位精准预选）
        val tierMap = LinkedHashMap<String, AggregatedTier>()
        val physicalSlots = LinkedHashMap<String, PhysicalSlotEntry>()
        for ((inputIdx, raw) in dishes.withIndex()) {
            val cleanName = raw.name.trim()
            if (cleanName.isEmpty() || raw.unitPrice <= 0 || raw.count <= 0) continue
            val recipe = recipesByName[cleanName]
            val resolvedStamina = when {
                raw.stamina > 0 -> raw.stamina
                recipe != null && recipe.stamina > 0 -> recipe.stamina
                else -> 0
            }
            val resolvedBuff = raw.isBuff || (recipe != null && isBuffRecipe(recipe))
            val resolvedMiracle = raw.isMiracle || (recipe != null && isMiracleRecipe(recipe))
            val key = tierKey(cleanName, raw.unitPrice)
            val existing = tierMap[key]
            val portionPrices = raw.resolvedUnitPrices()
            if (existing == null) {
                val slots = mutableListOf<Int>()
                if (raw.slotIndex >= 0) slots.add(raw.slotIndex)
                tierMap[key] = AggregatedTier(
                    key = key,
                    name = cleanName,
                    unitPrice = raw.unitPrice,
                    stamina = resolvedStamina,
                    ownedCount = raw.count,
                    isBuff = resolvedBuff,
                    isMiracle = resolvedMiracle,
                    slotIndices = slots,
                    expectedUnitPrices = portionPrices.toMutableList(),
                )
            } else {
                existing.ownedCount += raw.count
                if (existing.stamina <= 0 && resolvedStamina > 0) {
                    existing.stamina = resolvedStamina
                }
                existing.isBuff = existing.isBuff || resolvedBuff
                existing.isMiracle = existing.isMiracle || resolvedMiracle
                if (raw.slotIndex >= 0 && raw.slotIndex !in existing.slotIndices) {
                    existing.slotIndices.add(raw.slotIndex)
                }
                existing.expectedUnitPrices.addAll(portionPrices)
            }

            // 物理槽位聚合：有效 slotIndex 相同且同菜名的条目归属同一格（如混价格被 split_slot_by_unit_price 拆出的多档）
            val slotKey = if (raw.slotIndex >= 0) {
                "$cleanName${TIER_KEY_SEPARATOR}slot:${raw.slotIndex}"
            } else {
                "$cleanName${TIER_KEY_SEPARATOR}anon:$inputIdx"
            }
            val slot = physicalSlots.getOrPut(slotKey) {
                PhysicalSlotEntry(
                    name = cleanName,
                    slotIndex = raw.slotIndex,
                    inputOrder = inputIdx,
                )
            }
            slot.countsByPrice[raw.unitPrice] = (slot.countsByPrice[raw.unitPrice] ?: 0) + raw.count
            slot.totalCount += raw.count
            val rawFullSlotPrices = raw.slotUnitPrices.takeIf { it.isNotEmpty() && it.all { p -> p > 0 } }
            if (rawFullSlotPrices != null && slot.slotUnitPrices.isEmpty()) {
                slot.slotUnitPrices = rawFullSlotPrices
            }
            if (raw.mixedPrice ||
                (rawFullSlotPrices != null && rawFullSlotPrices.distinct().size > 1) ||
                slot.countsByPrice.size > 1
            ) {
                slot.isMixed = true
            }
        }
        // 单价纯格补齐单格完整 expected_unit_prices
        for (slot in physicalSlots.values) {
            if (!slot.isMixed && slot.slotUnitPrices.isEmpty() && slot.countsByPrice.size == 1) {
                val p = slot.countsByPrice.keys.first()
                slot.slotUnitPrices = List(slot.totalCount) { p }
            }
        }

        if (tierMap.isEmpty()) {
            val short = config.mode == DishDisposalMode.RESERVE && config.reserveStaminaTarget > 0
            return DishDisposalPlan(
                groups = emptyList(),
                preselectItems = emptyList(),
                keptStamina = 0,
                totalStamina = 0,
                sellCount = 0,
                sellCoins = 0,
                protectedDishCount = 0,
                staminaShortage = short,
                hasManualOverrides = false,
            )
        }

        // 同种菜任一档位标为增益/奇迹，则整道菜一致继承保护判定
        val dishFlags = HashMap<String, Pair<Boolean, Boolean>>()
        for (tier in tierMap.values) {
            val prev = dishFlags[tier.name] ?: (false to false)
            dishFlags[tier.name] = (prev.first || tier.isBuff) to (prev.second || tier.isMiracle)
        }
        for (tier in tierMap.values) {
            val (buff, miracle) = dishFlags[tier.name] ?: (false to false)
            tier.isBuff = buff
            tier.isMiracle = miracle
        }

        val safeThreshold = if (config.ratioThreshold.isFinite()) {
            config.ratioThreshold.coerceAtLeast(0.0)
        } else {
            0.0
        }
        val safeReserveTarget = config.reserveStaminaTarget.coerceAtLeast(0)

        fun isProtected(tier: AggregatedTier): Boolean =
            (config.protectBuff && tier.isBuff) || (config.protectMiracle && tier.isMiracle)

        val sellCounts = LinkedHashMap<String, Int>(tierMap.size)
        val manualApplied = HashSet<String>()

        // 2. 先锁定受保护档位（强制为 0）与手动覆盖档位（钳位至 0..ownedCount）
        val autoCandidates = mutableListOf<AggregatedTier>()
        var lockedKeptStamina = 0
        for (tier in tierMap.values) {
            if (isProtected(tier)) {
                sellCounts[tier.key] = 0
                lockedKeptStamina += tier.ownedCount * tier.stamina.coerceAtLeast(0)
                continue
            }
            val manual = config.manualOverrides[tier.key]
            if (manual != null) {
                val clamped = manual.coerceIn(0, tier.ownedCount)
                sellCounts[tier.key] = clamped
                manualApplied.add(tier.key)
                lockedKeptStamina += (tier.ownedCount - clamped) * tier.stamina.coerceAtLeast(0)
            } else {
                autoCandidates.add(tier)
            }
        }

        // 3. 对未锁定、未手动微调的档位执行双模式规划
        when (config.mode) {
            DishDisposalMode.RATIO -> {
                for (tier in autoCandidates) {
                    val ratio = computeCoinsPerStamina(tier.unitPrice, tier.stamina)
                    val shouldSell = ratio >= safeThreshold
                    sellCounts[tier.key] = if (shouldSell) tier.ownedCount else 0
                }
            }

            DishDisposalMode.RESERVE -> {
                // 性价比从低到高排序：每点体力售价最低的优先留着自己吃，高价菜卖给格连
                val sortedForKeep = autoCandidates.sortedWith(
                    compareBy<AggregatedTier> { computeCoinsPerStamina(it.unitPrice, it.stamina) }
                        .thenBy { it.unitPrice }
                        .thenByDescending { it.stamina }
                        .thenBy { it.slotIndices.firstOrNull() ?: Int.MAX_VALUE }
                        .thenBy { it.name },
                )
                var remainingNeed = (safeReserveTarget - lockedKeptStamina).coerceAtLeast(0)
                for (tier in sortedForKeep) {
                    if (remainingNeed <= 0 || tier.stamina <= 0) {
                        sellCounts[tier.key] = tier.ownedCount
                        continue
                    }
                    // 计算满足剩余目标体力所需的最少份数（向上取整）
                    val portionsNeeded = ((remainingNeed + tier.stamina - 1) / tier.stamina)
                        .coerceIn(0, tier.ownedCount)
                    val keepCount = portionsNeeded
                    val sellCount = (tier.ownedCount - keepCount).coerceAtLeast(0)
                    sellCounts[tier.key] = sellCount
                    remainingNeed = (remainingNeed - keepCount * tier.stamina).coerceAtLeast(0)
                }
            }
        }

        // 4. 按同种料理分组（UI 分档展示），并严格按物理槽位拆条输出 C++ preselectItems
        val groupedByDish = LinkedHashMap<String, MutableList<DishPriceTierPlan>>()
        val remainingTierSell = LinkedHashMap<String, Int>(tierMap.size)
        var keptStamina = 0
        var totalStamina = 0
        var totalSellCount = 0
        var totalSellCoins = 0
        var protectedDishCount = 0

        for (tier in tierMap.values) {
            val locked = isProtected(tier)
            val sell = if (locked) 0 else (sellCounts[tier.key] ?: 0).coerceIn(0, tier.ownedCount)
            remainingTierSell[tier.key] = sell
            val tierPlan = DishPriceTierPlan(
                tierKey = tier.key,
                name = tier.name,
                unitPrice = tier.unitPrice,
                stamina = tier.stamina,
                ownedCount = tier.ownedCount,
                sellCount = sell,
                isManualOverride = tier.key in manualApplied,
                isProtected = locked,
                slotIndices = tier.slotIndices.sorted(),
                expectedUnitPrices = tier.expectedUnitPrices.toList(),
                coinsPerStamina = computeCoinsPerStamina(tier.unitPrice, tier.stamina),
            )
            groupedByDish.getOrPut(tier.name) { mutableListOf() }.add(tierPlan)
            keptStamina += tierPlan.keptStamina
            totalStamina += tierPlan.ownedCount * tierPlan.stamina.coerceAtLeast(0)
            totalSellCount += tierPlan.sellCount
            totalSellCoins += tierPlan.sellCoins
            if (locked) {
                protectedDishCount += tierPlan.ownedCount
            }
        }

        val preselectItems = mutableListOf<DishPreselectPlanItem>()
        val skippedMixedSlots = mutableListOf<Int>()
        val slotComparator = compareBy<PhysicalSlotEntry> { if (it.slotIndex >= 0) it.slotIndex else Int.MAX_VALUE }
            .thenBy { it.inputOrder }

        // 先向单价纯格分配待售份数：每格独立输出 expected_unit_prices（长度等于该格堆叠数），彻底解决跨格同价失配
        val pureSlots = physicalSlots.values.filter { !it.isMixed }.sortedWith(slotComparator)
        for (slot in pureSlots) {
            val singlePrice = slot.countsByPrice.keys.firstOrNull() ?: continue
            val key = tierKey(slot.name, singlePrice)
            val rem = remainingTierSell[key] ?: 0
            val alloc = minOf(rem, slot.totalCount)
            if (alloc <= 0) continue
            remainingTierSell[key] = rem - alloc
            val expectedPrices =
                if (slot.slotUnitPrices.size == slot.totalCount && slot.slotUnitPrices.all { it == singlePrice }) {
                    slot.slotUnitPrices
                } else {
                    List(slot.totalCount) { singlePrice }
                }
            preselectItems.add(
                DishPreselectPlanItem(
                    name = slot.name,
                    unitPrice = singlePrice,
                    sellCount = alloc,
                    slotIndex = slot.slotIndex,
                    expectedUnitPrices = expectedPrices,
                    mixedPrice = false,
                ),
            )
        }

        // 再处理同格混价格：仅在拥有完整原格价格序列且满足安全前缀时按安全前缀份数预选，否则跳过留人工处理
        val mixedSlots = physicalSlots.values.filter { it.isMixed }.sortedWith(slotComparator)
        for (slot in mixedSlots) {
            val slotDesired = LinkedHashMap<Int, Int>()
            for ((price, cnt) in slot.countsByPrice) {
                val rem = remainingTierSell[tierKey(slot.name, price)] ?: 0
                val want = minOf(rem, cnt)
                if (want > 0) {
                    slotDesired[price] = want
                }
            }
            val totalDesired = slotDesired.values.sum()
            if (totalDesired <= 0) continue

            val fullPrices = slot.slotUnitPrices
            if (fullPrices.size != slot.totalCount || fullPrices.any { it <= 0 }) {
                if (slot.slotIndex >= 0) skippedMixedSlots.add(slot.slotIndex)
                continue
            }

            val avail = slotDesired.toMutableMap()
            val consumed = LinkedHashMap<Int, Int>()
            var safePrefix = 0
            for (p in fullPrices) {
                val left = avail[p] ?: 0
                if (left > 0) {
                    avail[p] = left - 1
                    consumed[p] = (consumed[p] ?: 0) + 1
                    safePrefix += 1
                } else {
                    // 遇到保留/受保护份立即止步：游戏滑块按格内顺序逐份出售，严禁越过前档
                    break
                }
            }
            if (safePrefix > 0) {
                for ((p, used) in consumed) {
                    val key = tierKey(slot.name, p)
                    remainingTierSell[key] = ((remainingTierSell[key] ?: 0) - used).coerceAtLeast(0)
                }
                preselectItems.add(
                    DishPreselectPlanItem(
                        name = slot.name,
                        unitPrice = fullPrices.first(),
                        sellCount = safePrefix,
                        slotIndex = slot.slotIndex,
                        expectedUnitPrices = fullPrices,
                        mixedPrice = true,
                    ),
                )
            }
            if (safePrefix < totalDesired && slot.slotIndex >= 0) {
                skippedMixedSlots.add(slot.slotIndex)
            }
        }

        val groups = groupedByDish.entries.map { (dishName, tiers) ->
            val sortedTiers = tiers.sortedBy { it.unitPrice }
            val (buff, miracle) = dishFlags[dishName] ?: (false to false)
            DishGroupPlan(
                name = dishName,
                stamina = sortedTiers.maxOfOrNull { it.stamina } ?: 0,
                isBuff = buff,
                isMiracle = miracle,
                isProtected = sortedTiers.all { it.isProtected },
                tiers = sortedTiers,
            )
        }.sortedWith(
            compareByDescending<DishGroupPlan> { it.hasMultiplePrices }
                .thenByDescending { it.totalSell }
                .thenBy { it.tiers.firstOrNull()?.slotIndices?.firstOrNull() ?: Int.MAX_VALUE }
                .thenBy { it.name },
        )

        val sortedPreselect = preselectItems.sortedWith(
            compareBy<DishPreselectPlanItem> { if (it.slotIndex >= 0) it.slotIndex else Int.MAX_VALUE }
                .thenBy { it.name }
                .thenBy { it.unitPrice },
        )

        val staminaShortage = config.mode == DishDisposalMode.RESERVE && keptStamina < safeReserveTarget

        return DishDisposalPlan(
            groups = groups,
            preselectItems = sortedPreselect,
            keptStamina = keptStamina,
            totalStamina = totalStamina,
            sellCount = totalSellCount,
            sellCoins = totalSellCoins,
            protectedDishCount = protectedDishCount,
            staminaShortage = staminaShortage,
            hasManualOverrides = manualApplied.isNotEmpty(),
            skippedMixedPriceSlotIndices = skippedMixedSlots.sorted(),
        )
    }

    /**
     * 序列化传给 C++ `PetitGlenSellDishes` 的 `plan_json` 载荷（纯预选列表与安全硬锁标志）。
     * `auto_confirm_sell` 永久为 `false`。
     */
    fun serializePreselectPlanJson(
        plan: DishDisposalPlan,
        config: DishDisposalConfig,
        scanId: String = "",
    ): String {
        val obj = buildJsonObject {
            put("schema_version", 1)
            put("mode", "preselect")
            put("auto_confirm_sell", false)
            put("protect_buff", config.protectBuff)
            put("protect_miracle", config.protectMiracle)
            if (scanId.isNotBlank()) {
                put("scan_id", scanId)
            }
            put(
                "items",
                buildJsonArray {
                    for (item in plan.preselectItems) {
                        if (item.sellCount <= 0 || item.unitPrice <= 0) continue
                        add(
                            buildJsonObject {
                                put("name", item.name)
                                put("unit_price", item.unitPrice)
                                put("sell_count", item.sellCount)
                                if (item.slotIndex >= 0) {
                                    put("slot_index", item.slotIndex)
                                }
                                if (item.mixedPrice) {
                                    put("mixed_price", true)
                                }
                                if (item.expectedUnitPrices.isNotEmpty()) {
                                    put(
                                        "expected_unit_prices",
                                        buildJsonArray {
                                            for (p in item.expectedUnitPrices) {
                                                add(JsonPrimitive(p))
                                            }
                                        },
                                    )
                                }
                            },
                        )
                    }
                },
            )
        }
        return obj.toString()
    }

    /** 判断本地菜谱是否为增益菜。 */
    fun isBuffRecipe(recipe: CookingRecipe): Boolean =
        recipe.buffFamily.isNotBlank() &&
            !recipe.buffFamily.equals("none", ignoreCase = true) ||
            recipe.buffLabel.isNotBlank()

    /** 判断本地菜谱是否为奇迹盛宴。 */
    fun isMiracleRecipe(recipe: CookingRecipe): Boolean =
        recipe.category == CookingCategory.MIRACLE
}

/**
 * 进程级料理扫价事件桥：消费 C++ `PetitGlenSellDishes` 通过 `@@PETIT:METRIC@@` 上报的
 * `glen_dish_scan_result` / `glen_dish_scan_progress` / `glen_dish_preselect_result` 事件。
 */
object DishDisposalScanBridge {

    const val PHASE_SCAN_RESULT: String = "glen_dish_scan_result"
    const val PHASE_SCAN_PROGRESS: String = "glen_dish_scan_progress"
    const val PHASE_PRESELECT_RESULT: String = "glen_dish_preselect_result"

    private val lock = Any()
    private val _latestScan = MutableStateFlow<DishScanSnapshot?>(null)
    val latestScan: StateFlow<DishScanSnapshot?> = _latestScan.asStateFlow()

    private val _scanProgress = MutableStateFlow<DishScanProgress?>(null)
    val scanProgress: StateFlow<DishScanProgress?> = _scanProgress.asStateFlow()

    private val _lastPreselectResult = MutableStateFlow<DishPreselectSummary?>(null)
    val lastPreselectResult: StateFlow<DishPreselectSummary?> = _lastPreselectResult.asStateFlow()

    /** 供 `LiveRunMetricsBus.recordMetric` 转发调用。 */
    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase?.trim()?.lowercase(Locale.ROOT) ?: return
        val raw = payload.rawJson?.takeIf(String::isNotBlank) ?: return
        when (phase) {
            PHASE_SCAN_RESULT -> onScanResultJson(raw)
            PHASE_SCAN_PROGRESS -> onScanProgressJson(raw)
            PHASE_PRESELECT_RESULT -> onPreselectResultJson(raw)
        }
    }

    /** 解析 `glen_dish_scan_result` 原始 JSON 并更新 [latestScan]（新扫价自动清空旧进度）。 */
    fun onScanResultJson(
        rawJson: String,
        nowMs: Long = System.currentTimeMillis(),
    ): DishScanSnapshot? {
        val obj = parseJsonObject(rawJson, "scan_result") ?: return null
        val phase = obj.str("phase").ifEmpty { obj.str("event") }.lowercase(Locale.ROOT)
        if (phase.isNotEmpty() && phase != PHASE_SCAN_RESULT) return null

        val schemaVersion = obj.intVal("schema_version") ?: 1
        val scanId = obj.str("scan_id").ifEmpty { "scan_$nowMs" }
        val skippedCount = (obj.intVal("skipped_count") ?: 0).coerceAtLeast(0)
        val truncated = obj.boolVal("truncated") ?: false

        val rawDishes = obj["dishes"] as? JsonArray ?: JsonArray(emptyList())
        val parsedDishes = ArrayList<ScannedDishSlot>(rawDishes.size)
        for (el in rawDishes) {
            val itemObj = el as? JsonObject ?: continue
            val name = itemObj.str("name")
            val unitPrice = itemObj.intVal("unit_price") ?: continue
            val count = itemObj.intVal("count") ?: 1
            if (name.isEmpty() || unitPrice <= 0 || count <= 0) continue
            val stamina = (itemObj.intVal("stamina") ?: 0).coerceAtLeast(0)
            val isBuff = itemObj.boolVal("is_buff") ?: false
            val isMiracle = itemObj.boolVal("is_miracle") ?: false
            val slotIndex = itemObj.intVal("slot_index") ?: -1
            val unitPrices = (itemObj["unit_prices"] as? JsonArray)
                ?.mapNotNull { (it as? JsonPrimitive)?.takeIf { p -> !p.isString }?.intOrNull?.takeIf { v -> v > 0 } }
                .orEmpty()
            val slotUnitPrices = (itemObj["slot_unit_prices"] as? JsonArray)
                ?.mapNotNull { (it as? JsonPrimitive)?.takeIf { p -> !p.isString }?.intOrNull?.takeIf { v -> v > 0 } }
                .orEmpty()
            val mixedPrice = itemObj.boolVal("mixed_price") ?: false
            parsedDishes.add(
                ScannedDishSlot(
                    name = name,
                    unitPrice = unitPrice,
                    stamina = stamina,
                    count = count,
                    isBuff = isBuff,
                    isMiracle = isMiracle,
                    slotIndex = slotIndex,
                    unitPrices = unitPrices,
                    slotUnitPrices = slotUnitPrices,
                    mixedPrice = mixedPrice,
                ),
            )
        }

        val snapshot = DishScanSnapshot(
            schemaVersion = schemaVersion,
            scanId = scanId,
            dishes = parsedDishes,
            skippedCount = skippedCount,
            truncated = truncated,
            receivedAtMs = nowMs,
        )
        synchronized(lock) {
            _latestScan.value = snapshot
            _scanProgress.value = null
            _lastPreselectResult.value = null
        }
        return snapshot
    }

    /** 解析 `glen_dish_scan_progress` 原始 JSON 并更新 [scanProgress]。 */
    fun onScanProgressJson(rawJson: String): DishScanProgress? {
        val obj = parseJsonObject(rawJson, "scan_progress") ?: return null
        val phase = obj.str("phase").ifEmpty { obj.str("event") }.lowercase(Locale.ROOT)
        if (phase.isNotEmpty() && phase != PHASE_SCAN_PROGRESS) return null
        val progress = DishScanProgress(
            scanId = obj.str("scan_id"),
            page = (obj.intVal("page") ?: 0).coerceAtLeast(0),
            slotsScanned = (obj.intVal("slots_scanned") ?: 0).coerceAtLeast(0),
            dishesFound = (obj.intVal("dishes_found") ?: 0).coerceAtLeast(0),
            skippedCount = (obj.intVal("skipped_count") ?: 0).coerceAtLeast(0),
        )
        synchronized(lock) {
            _scanProgress.value = progress
        }
        return progress
    }

    /** 解析 `glen_dish_preselect_result` 原始 JSON 并更新 [lastPreselectResult]。 */
    fun onPreselectResultJson(rawJson: String): DishPreselectSummary? {
        val obj = parseJsonObject(rawJson, "preselect_result") ?: return null
        val phase = obj.str("phase").ifEmpty { obj.str("event") }.lowercase(Locale.ROOT)
        if (phase.isNotEmpty() && phase != PHASE_PRESELECT_RESULT) return null
        val summary = DishPreselectSummary(
            scanId = obj.str("scan_id"),
            selectedSlots = (obj.intVal("selected_slots") ?: 0).coerceAtLeast(0),
            selectedPortions = (obj.intVal("selected_portions") ?: 0).coerceAtLeast(0),
            estimatedCoins = (obj.intVal("estimated_coins") ?: 0).coerceAtLeast(0),
            skippedProtected = (obj.intVal("skipped_protected") ?: 0).coerceAtLeast(0),
            skippedMismatch = (obj.intVal("skipped_mismatch") ?: 0).coerceAtLeast(0),
            skippedMixedPriceManual = (obj.intVal("skipped_mixed_price_manual") ?: 0).coerceAtLeast(0),
            soldClicked = obj.boolVal("sold_clicked") ?: false,
        )
        synchronized(lock) {
            _lastPreselectResult.value = summary
        }
        return summary
    }

    /** 直接注入扫描结果快照（供预览或离线调试使用）。 */
    fun updateSnapshot(snapshot: DishScanSnapshot) {
        synchronized(lock) {
            _latestScan.value = snapshot
            _scanProgress.value = null
            _lastPreselectResult.value = null
        }
    }

    /** 清空扫描结果与状态。 */
    fun clear() {
        synchronized(lock) {
            _latestScan.value = null
            _scanProgress.value = null
            _lastPreselectResult.value = null
        }
    }

    internal fun resetForTest() = clear()

    private fun parseJsonObject(rawJson: String, tag: String): JsonObject? {
        val trimmed = rawJson.trim()
        if (trimmed.isEmpty()) return null
        return try {
            AppJson.Lenient.parseToJsonElement(trimmed) as? JsonObject
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "DishDisposalScanBridge: invalid %s JSON", tag)
            null
        }
    }

    private fun JsonObject.str(key: String): String =
        (this[key] as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()

    private fun JsonObject.intVal(key: String): Int? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull

    private fun JsonObject.boolVal(key: String): Boolean? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
}
