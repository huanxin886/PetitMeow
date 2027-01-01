package com.aliothmoon.maafw.compost

import java.time.Duration
import java.time.LocalDateTime
import java.time.temporal.ChronoUnit
import java.util.Locale
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.round

/**
 * 堆肥桶肥料类型（核验自客户端官方配置表 `BFertilizerTypeCfg`）。
 */
enum class FertilizerId(
    val itemId: Int,
    val baseWeight: Int,
    val extraWeight: Int,
    val priority: Int,
) {
    PROLIFIC(itemId = 20080, baseWeight = 5000, extraWeight = 0, priority = 1),
    SUPERIOR(itemId = 20081, baseWeight = 2500, extraWeight = 2000, priority = 3),
    FASTER(itemId = 20082, baseWeight = 2500, extraWeight = 2000, priority = 2),
}

/** 投入材料品质档位（0=普通, 1=良, 2=特优/紫, 3=特等/金）。 */
enum class MaterialRank(val index: Int) {
    NORMAL(0),
    GOOD(1),
    PURPLE(2),
    GOLD(3),
    ;

    companion object {
        fun fromIndex(index: Int): MaterialRank = when (index.coerceIn(0, 3)) {
            0 -> NORMAL
            1 -> GOOD
            2 -> PURPLE
            else -> GOLD
        }
    }
}

/** 堆肥桶触发的隐藏权重加成类型（提质优先级高于速生）。 */
enum class FertilizerBonus {
    NONE,
    SUPERIOR,
    FASTER,
}

/** 堆肥桶材料定义（核验自 `BFertilizerNPKCfg` & `BFertilizerNumScoreCfg`）。 */
data class FertilizerMaterialDef(
    val id: String,
    val nByRank: List<Double>,
    val pByRank: List<Double>,
    val kByRank: List<Double>,
    val scoreByRank: List<Double>,
    val budgetFriendly: Boolean,
)

/** 单个堆肥产出档位。 */
data class FertilizerTier(
    val scoreBar: Int,
    val bags: Int,
    val minutes: Int,
)

/** 堆肥桶单条投料项。 */
data class FertilizerInputItem(
    val materialId: String,
    val rank: MaterialRank,
    val count: Int,
)

/** 堆肥投料评估结果。 */
data class FertilizerBlendEvaluation(
    val totalItems: Int,
    val exceedsItemLimit: Boolean,
    val totalN: Double,
    val totalP: Double,
    val totalK: Double,
    val totalScore: Double,
    val outputBags: Int,
    val currentTierBar: Int,
    val overflowScore: Double,
    val nextTier: FertilizerTier?,
    val pointsToNextTier: Double,
    val fermentMinutes: Int,
    val triggeredBonus: FertilizerBonus,
    val probabilities: Map<FertilizerId, Double>,
)

/** 推荐配肥组合文案键（交由 UI 层按本地化字符串渲染）。 */
enum class FertilizerComboKey {
    SUP_WITHERED,
    SUP_WITHERED_CAPPED,
    SUP_CROP_WEED,
    SUP_CROP_WEED_RESIN,
    SUP_RANK1,
    FAST_FISH,
    FAST_WITHERED,
    FAST_BEACH,
    FAST_BEACH_CAPPED,
    PROLIFIC_WOOD,
    PROLIFIC_WOOD_CAPPED,
    PROLIFIC_RESIN,
    PROLIFIC_WEED,
    PROLIFIC_BUSH,
}

/** 低成本推荐配肥方案。 */
data class RecommendedFertilizerCombo(
    val id: String,
    val key: FertilizerComboKey,
    val items: List<FertilizerInputItem>,
    val evalResult: FertilizerBlendEvaluation,
)

/** 截止日期归属（今日 / 次日）。 */
enum class DeadlineDay {
    TODAY,
    TOMORROW,
}

/** 发酵耗时对照截止时间的评估状态。 */
data class FertilizerDeadlineStatus(
    /** 距离截止时间还有多少分钟（已过期则为 0）。 */
    val availableMinutes: Int,
    /** 预计完成时刻（当天分钟数 0..1439）。 */
    val finishMinuteOfDay: Int,
    /** 预计完成时刻 `HH:mm`。 */
    val finishClock: String,
    /** 是否能赶在截止时间前完成。 */
    val fits: Boolean,
    /** 超过截止时间多少分钟（能按时完成时为 0）。 */
    val overMinutes: Int,
)

/** 附带截止评估状态的堆肥档位。 */
data class FertilizerTierDeadline(
    val tier: FertilizerTier,
    val status: FertilizerDeadlineStatus,
) {
    val scoreBar: Int get() = tier.scoreBar
    val bags: Int get() = tier.bags
    val minutes: Int get() = tier.minutes
}

/**
 * 堆肥桶 N-P-K 计算、推荐配肥方案与截止时间倒推纯离线引擎（语义对齐上游 PR #1916）。
 */
object FertilizerPlannerEngine {
    const val MIN_PLANTING_LEVEL = 1
    const val MAX_PLANTING_LEVEL = 12
    const val MAX_FERTILIZER_INPUT_ITEMS = 50
    const val NPK_NEEDED_N = 8.0
    const val NPK_NEEDED_P = 6.0
    const val NPK_NEEDED_K = 2.0
    const val MIN_DEADLINE_TIER_MINUTES = 160
    const val MAX_DEADLINE_TIER_MINUTES = 1200

    private const val MINUTES_PER_DAY = 1440
    private val CLOCK_REGEX = Regex("^(\\d{1,2}):(\\d{2})$")

    /** Lv.1..12 对应官方最大产出袋数（核验自 `cropPlantingData.ts`，Lv.12 为 75 袋）。 */
    val PLANTING_LEVEL_MAX_BAGS: List<Int> = listOf(15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 75)

    val MATERIALS: List<FertilizerMaterialDef> = listOf(
        FertilizerMaterialDef(
            id = "withered",
            nByRank = listOf(5.0, 5.0, 5.0, 5.0),
            pByRank = listOf(5.0, 5.0, 5.0, 5.0),
            kByRank = listOf(5.0, 5.0, 5.0, 5.0),
            scoreByRank = listOf(3.0, 3.0, 10.0, 15.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "grass",
            nByRank = listOf(0.0, 0.0, 0.0, 0.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.5, 1.0, 2.0, 5.0),
            scoreByRank = listOf(0.5, 1.0, 2.0, 5.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "bush",
            nByRank = listOf(0.0, 0.0, 0.0, 0.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.5, 1.0, 2.0, 5.0),
            scoreByRank = listOf(2.0, 3.0, 10.0, 20.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "tree",
            nByRank = listOf(0.0, 0.0, 0.0, 0.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(1.0, 2.0, 5.0, 10.0),
            scoreByRank = listOf(2.0, 3.0, 10.0, 20.0),
            budgetFriendly = false,
        ),
        FertilizerMaterialDef(
            id = "crop_fruit",
            nByRank = listOf(1.0, 2.0, 5.0, 10.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(1.0, 5.0, 20.0, 30.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "mushroom",
            nByRank = listOf(1.0, 2.0, 5.0, 10.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(1.0, 2.0, 10.0, 30.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "wood_flower_ore",
            nByRank = listOf(0.5, 1.0, 2.0, 5.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(1.0, 2.0, 3.0, 5.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "resin",
            nByRank = listOf(0.5, 1.0, 2.0, 5.0),
            pByRank = listOf(0.0, 0.0, 0.0, 0.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(3.0, 5.0, 15.0, 30.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "fish_bug_sea",
            nByRank = listOf(0.0, 0.0, 0.0, 0.0),
            pByRank = listOf(2.0, 4.0, 10.0, 15.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(3.0, 5.0, 15.0, 30.0),
            budgetFriendly = true,
        ),
        FertilizerMaterialDef(
            id = "beach_shell",
            nByRank = listOf(0.0, 0.0, 0.0, 0.0),
            pByRank = listOf(0.5, 1.0, 2.0, 5.0),
            kByRank = listOf(0.0, 0.0, 0.0, 0.0),
            scoreByRank = listOf(1.0, 2.0, 3.0, 5.0),
            budgetFriendly = true,
        ),
    )

    private val MATERIAL_BY_ID: Map<String, FertilizerMaterialDef> = MATERIALS.associateBy { it.id }

    fun materialById(id: String): FertilizerMaterialDef? = MATERIAL_BY_ID[id]

    fun maxBagsForLevel(plantingLevel: Int): Int {
        val lv = plantingLevel.coerceIn(MIN_PLANTING_LEVEL, MAX_PLANTING_LEVEL)
        return PLANTING_LEVEL_MAX_BAGS[lv - 1]
    }

    /** 根据种植等级（1..12）返回官方阶梯产出档位表（含 2 袋保底档与 10..maxBags 步进 5）。 */
    fun getFertilizerTiersForLevel(plantingLevel: Int): List<FertilizerTier> {
        val lv = plantingLevel.coerceIn(MIN_PLANTING_LEVEL, MAX_PLANTING_LEVEL)
        val maxBags = PLANTING_LEVEL_MAX_BAGS[lv - 1]
        val tiers = ArrayList<FertilizerTier>(15)
        tiers.add(FertilizerTier(scoreBar = 0, bags = 2, minutes = MIN_DEADLINE_TIER_MINUTES))
        // Lv.1-2 首档 10 袋门槛 10 分；Lv.3+ 降为 7 分（核验自 BFertilizerNumScoreMapCfg）
        tiers.add(FertilizerTier(scoreBar = if (lv >= 3) 7 else 10, bags = 10, minutes = MIN_DEADLINE_TIER_MINUTES))
        var bags = 15
        while (bags <= maxBags) {
            tiers.add(FertilizerTier(scoreBar = bags, bags = bags, minutes = bags * CompostTimerSpec.MINUTES_PER_BAG))
            bags += 5
        }
        return tiers
    }

    /** 截止时间规划仅针对 10 袋及以上有效档位（160m..1200m），排除 2 袋保底档。 */
    fun isDeadlineTier(tier: FertilizerTier): Boolean =
        tier.bags >= 10 && tier.minutes in MIN_DEADLINE_TIER_MINUTES..MAX_DEADLINE_TIER_MINUTES

    /** 精确计算肥料桶投料的 N-P-K、产出袋数、溢出浪费分、发酵时间与 3 种肥料概率。 */
    fun evaluateFertilizerBlend(
        plantingLevel: Int,
        inputs: List<FertilizerInputItem>,
    ): FertilizerBlendEvaluation {
        var totalItems = 0
        var totalN = 0.0
        var totalP = 0.0
        var totalK = 0.0
        var totalScore = 0.0

        for (item in inputs) {
            if (item.count <= 0) continue
            val mat = MATERIAL_BY_ID[item.materialId] ?: continue
            val r = item.rank.index
            totalItems += item.count
            totalN += mat.nByRank[r] * item.count
            totalP += mat.pByRank[r] * item.count
            totalK += mat.kByRank[r] * item.count
            totalScore += mat.scoreByRank[r] * item.count
        }

        val tiers = getFertilizerTiersForLevel(plantingLevel)
        var matched = tiers.first()
        var nextTier: FertilizerTier? = null
        for (i in tiers.indices) {
            if (totalScore >= tiers[i].scoreBar) {
                matched = tiers[i]
                nextTier = tiers.getOrNull(i + 1)
            } else {
                break
            }
        }

        // 精品提质肥 (prio=3): N >= 8 && K >= 2 -> +2000 权重
        // 速生促根肥 (prio=2): P >= 6 && K >= 2 -> +2000 权重（仅未触发提质时生效）
        val hitSuperior = totalN >= NPK_NEEDED_N && totalK >= NPK_NEEDED_K
        val hitFaster = !hitSuperior && totalP >= NPK_NEEDED_P && totalK >= NPK_NEEDED_K
        val triggeredBonus = when {
            hitSuperior -> FertilizerBonus.SUPERIOR
            hitFaster -> FertilizerBonus.FASTER
            else -> FertilizerBonus.NONE
        }

        val wProlific = FertilizerId.PROLIFIC.baseWeight.toDouble()
        val wSuperior = (FertilizerId.SUPERIOR.baseWeight + if (hitSuperior) FertilizerId.SUPERIOR.extraWeight else 0).toDouble()
        val wFaster = (FertilizerId.FASTER.baseWeight + if (hitFaster) FertilizerId.FASTER.extraWeight else 0).toDouble()
        val wSum = wProlific + wSuperior + wFaster

        return FertilizerBlendEvaluation(
            totalItems = totalItems,
            exceedsItemLimit = totalItems > MAX_FERTILIZER_INPUT_ITEMS,
            totalN = round1(totalN),
            totalP = round1(totalP),
            totalK = round1(totalK),
            totalScore = round1(totalScore),
            outputBags = if (totalItems > 0) matched.bags else 0,
            currentTierBar = matched.scoreBar,
            overflowScore = if (totalItems > 0) maxOf(0.0, round1(totalScore - matched.scoreBar)) else 0.0,
            nextTier = nextTier,
            pointsToNextTier = if (nextTier != null) maxOf(0.0, round1(nextTier.scoreBar - totalScore)) else 0.0,
            fermentMinutes = if (totalItems > 0) matched.minutes else 0,
            triggeredBonus = triggeredBonus,
            probabilities = mapOf(
                FertilizerId.PROLIFIC to (wProlific / wSum),
                FertilizerId.SUPERIOR to (wSuperior / wSum),
                FertilizerId.FASTER to (wFaster / wSum),
            ),
        )
    }

    /** 针对目标肥料与目标档位袋数生成低成本配肥方案，严格控制在 50 件投料上限内。 */
    fun recommendFertilizerCombos(
        plantingLevel: Int,
        targetFertilizer: FertilizerId,
        targetBags: Int,
    ): List<RecommendedFertilizerCombo> {
        val tiers = getFertilizerTiersForLevel(plantingLevel)
        val chosenTier = tiers.firstOrNull { it.bags == targetBags }
            ?: tiers[minOf(2, tiers.lastIndex)]
        // 保留官方闭区间档位判定，仅在推荐投料中预留 +1 分安全余量（与上游一致）
        val bar = if (chosenTier.scoreBar > 0) chosenTier.scoreBar + 1 else 0
        val combos = ArrayList<RecommendedFertilizerCombo>(3)

        fun pushCombo(
            id: String,
            key: FertilizerComboKey,
            items: List<FertilizerInputItem>,
        ) {
            val clean = items.filter { it.count > 0 }
            combos.add(
                RecommendedFertilizerCombo(
                    id = id,
                    key = key,
                    items = clean,
                    evalResult = evaluateFertilizerBlend(plantingLevel, clean),
                ),
            )
        }

        when (targetFertilizer) {
            FertilizerId.SUPERIOR -> {
                val witheredCnt = 2
                val remSlotsA = MAX_FERTILIZER_INPUT_ITEMS - witheredCnt
                val remA = maxOf(0, bar - witheredCnt * 3)
                val rank1CropsA = if (remA > remSlotsA) ceil((remA - remSlotsA) / 4.0).toInt() else 0
                val normalCropsA = maxOf(0, ceil(remA - rank1CropsA * 5.0).toInt())
                pushCombo(
                    id = "sup-withered",
                    key = if (rank1CropsA > 0) FertilizerComboKey.SUP_WITHERED_CAPPED else FertilizerComboKey.SUP_WITHERED,
                    items = listOf(
                        FertilizerInputItem("withered", MaterialRank.NORMAL, witheredCnt),
                        FertilizerInputItem("crop_fruit", MaterialRank.GOOD, rank1CropsA),
                        FertilizerInputItem("crop_fruit", MaterialRank.NORMAL, normalCropsA),
                    ),
                )

                val baseCrops = 8
                val baseWeeds = 4
                val remSlotsB = MAX_FERTILIZER_INPUT_ITEMS - baseCrops - baseWeeds
                val remB = maxOf(0.0, bar - (baseCrops * 1.0 + baseWeeds * 0.5))
                val resinB = if (remB > remSlotsB) ceil((remB - remSlotsB) / 2.0).toInt() else 0
                val extraCropsB = maxOf(0, ceil(remB - resinB * 3.0).toInt())
                pushCombo(
                    id = "sup-crop-weed",
                    key = if (resinB > 0) FertilizerComboKey.SUP_CROP_WEED_RESIN else FertilizerComboKey.SUP_CROP_WEED,
                    items = listOf(
                        FertilizerInputItem("crop_fruit", MaterialRank.NORMAL, baseCrops + extraCropsB),
                        FertilizerInputItem("resin", MaterialRank.NORMAL, resinB),
                        FertilizerInputItem("grass", MaterialRank.NORMAL, baseWeeds),
                    ),
                )

                if (bar >= 15) {
                    val rank1Crops = maxOf(4, floor((bar - 2) / 5.0).toInt())
                    val remC = maxOf(0.0, bar - (rank1Crops * 5.0 + 4 * 0.5))
                    pushCombo(
                        id = "sup-rank1",
                        key = FertilizerComboKey.SUP_RANK1,
                        items = listOf(
                            FertilizerInputItem("crop_fruit", MaterialRank.GOOD, rank1Crops),
                            FertilizerInputItem("grass", MaterialRank.NORMAL, 4),
                            FertilizerInputItem("wood_flower_ore", MaterialRank.NORMAL, ceil(remC).toInt()),
                        ),
                    )
                }
            }

            FertilizerId.FASTER -> {
                val fishNeed = 3
                val weedNeed = 4
                val remA = maxOf(0.0, bar - (fishNeed * 3.0 + weedNeed * 0.5))
                val extraFish = floor(remA / 3.0).toInt()
                val tailShell = ceil(remA - extraFish * 3.0).toInt()
                pushCombo(
                    id = "fast-fish-weed",
                    key = FertilizerComboKey.FAST_FISH,
                    items = listOf(
                        FertilizerInputItem("fish_bug_sea", MaterialRank.NORMAL, fishNeed + extraFish),
                        FertilizerInputItem("grass", MaterialRank.NORMAL, weedNeed),
                        FertilizerInputItem("beach_shell", MaterialRank.NORMAL, tailShell),
                    ),
                )

                val remB = maxOf(0.0, bar - 6.0)
                val extraFishB = floor(remB / 3.0).toInt()
                val tailShellB = ceil(remB - extraFishB * 3.0).toInt()
                pushCombo(
                    id = "fast-withered-fish",
                    key = FertilizerComboKey.FAST_WITHERED,
                    items = listOf(
                        FertilizerInputItem("withered", MaterialRank.NORMAL, 1),
                        FertilizerInputItem("fish_bug_sea", MaterialRank.NORMAL, 1 + extraFishB),
                        FertilizerInputItem("beach_shell", MaterialRank.NORMAL, tailShellB),
                    ),
                )

                val weedC = 4
                val maxShellSlots = MAX_FERTILIZER_INPUT_ITEMS - weedC
                val shellScoreNeed = maxOf(12, ceil(bar - weedC * 0.5).toInt())
                val rank1Shells = if (shellScoreNeed > maxShellSlots) shellScoreNeed - maxShellSlots else 0
                val normalShells = maxOf(0, shellScoreNeed - rank1Shells * 2)
                pushCombo(
                    id = "fast-beach",
                    key = if (rank1Shells > 0) FertilizerComboKey.FAST_BEACH_CAPPED else FertilizerComboKey.FAST_BEACH,
                    items = listOf(
                        FertilizerInputItem("beach_shell", MaterialRank.GOOD, rank1Shells),
                        FertilizerInputItem("beach_shell", MaterialRank.NORMAL, normalShells),
                        FertilizerInputItem("grass", MaterialRank.NORMAL, weedC),
                    ),
                )
            }

            FertilizerId.PROLIFIC -> {
                val scoreNeed = maxOf(1, bar)
                val rank1Wood = if (scoreNeed > MAX_FERTILIZER_INPUT_ITEMS) scoreNeed - MAX_FERTILIZER_INPUT_ITEMS else 0
                val normalWood = maxOf(0, scoreNeed - rank1Wood * 2)
                pushCombo(
                    id = "prolific-wood",
                    key = if (rank1Wood > 0) FertilizerComboKey.PROLIFIC_WOOD_CAPPED else FertilizerComboKey.PROLIFIC_WOOD,
                    items = listOf(
                        FertilizerInputItem("wood_flower_ore", MaterialRank.GOOD, rank1Wood),
                        FertilizerInputItem("wood_flower_ore", MaterialRank.NORMAL, normalWood),
                    ),
                )

                if (bar >= 15) {
                    val resinCnt = floor(bar / 3.0).toInt()
                    val tailWood = maxOf(0, ceil(bar - resinCnt * 3.0).toInt())
                    pushCombo(
                        id = "prolific-resin",
                        key = FertilizerComboKey.PROLIFIC_RESIN,
                        items = listOf(
                            FertilizerInputItem("resin", MaterialRank.NORMAL, resinCnt),
                            FertilizerInputItem("wood_flower_ore", MaterialRank.NORMAL, tailWood),
                        ),
                    )
                }

                val maxWeedOnlyScore = MAX_FERTILIZER_INPUT_ITEMS * 0.5
                if (bar <= maxWeedOnlyScore) {
                    val weedsOnly = maxOf(2, ceil(bar / 0.5).toInt())
                    pushCombo(
                        id = "prolific-weed-only",
                        key = FertilizerComboKey.PROLIFIC_WEED,
                        items = listOf(FertilizerInputItem("grass", MaterialRank.NORMAL, weedsOnly)),
                    )
                } else {
                    val bushCnt = ceil((2.0 * bar - MAX_FERTILIZER_INPUT_ITEMS) / 3.0).toInt()
                    val weedCnt = maxOf(0, ceil((bar - bushCnt * 2.0) / 0.5).toInt())
                    pushCombo(
                        id = "prolific-weed-only",
                        key = FertilizerComboKey.PROLIFIC_BUSH,
                        items = listOf(
                            FertilizerInputItem("bush", MaterialRank.NORMAL, bushCnt),
                            FertilizerInputItem("grass", MaterialRank.NORMAL, weedCnt),
                        ),
                    )
                }
            }
        }

        return combos.sortedWith(
            compareBy<RecommendedFertilizerCombo>(
                { if (it.evalResult.exceedsItemLimit) 1 else 0 },
                { abs(it.evalResult.outputBags - chosenTier.bags) },
                { it.evalResult.overflowScore },
            ),
        )
    }

    /** 解析 `HH:mm` 为当天分钟数（0..1439），非法输入返回 null。 */
    fun parseClockMinutes(value: String): Int? {
        val match = CLOCK_REGEX.matchEntire(value.trim()) ?: return null
        val hours = match.groupValues[1].toIntOrNull() ?: return null
        val minutes = match.groupValues[2].toIntOrNull() ?: return null
        if (hours !in 0..23 || minutes !in 0..59) return null
        return hours * 60 + minutes
    }

    /** 把当天分钟数格式化为 `HH:mm`（跨天及负值自动回绕）。 */
    fun formatClockMinutes(minutes: Int): String {
        val normalized = ((minutes % MINUTES_PER_DAY) + MINUTES_PER_DAY) % MINUTES_PER_DAY
        return String.format(Locale.US, "%02d:%02d", normalized / 60, normalized % 60)
    }

    /**
     * 构造明确日期的截止时刻：
     * - 指定 `TODAY` / `TOMORROW` 时严格落在该天，不自动滚动；
     * - `day == null` 时若当天该时刻已过（`<= now`），自动取次日同一时刻。
     */
    fun deadlineAt(
        now: LocalDateTime,
        clock: String,
        day: DeadlineDay? = null,
    ): LocalDateTime? {
        val totalMinutes = parseClockMinutes(clock) ?: return null
        val base = now.toLocalDate().atTime(totalMinutes / 60, totalMinutes % 60)
        return if (day == DeadlineDay.TOMORROW || (day == null && !base.isAfter(now))) {
            base.plusDays(1)
        } else {
            base
        }
    }

    /** 按步长微调截止时刻，约束在 `[今日 00:00, 次日 23:59]` 区间内；越界时保持原值。 */
    fun shiftDeadline(
        now: LocalDateTime,
        current: LocalDateTime,
        deltaMinutes: Int,
    ): LocalDateTime {
        val next = current.plusMinutes(deltaMinutes.toLong())
        val minBound = now.toLocalDate().atTime(0, 0)
        val maxBound = now.toLocalDate().plusDays(1).atTime(23, 59)
        return if (!next.isBefore(minBound) && !next.isAfter(maxBound)) next else current
    }

    /** 仅传 `HH:mm` 时计算距下一次该时刻的剩余分钟数（1..1440）；非法输入返回 null。 */
    fun minutesUntilDeadline(now: LocalDateTime, deadlineClock: String): Int? {
        val deadlineMinutes = parseClockMinutes(deadlineClock) ?: return null
        val nowMinutes = now.hour * 60 + now.minute
        val diff = deadlineMinutes - nowMinutes
        return if (diff > 0) diff else diff + MINUTES_PER_DAY
    }

    /** 明确日期的截止时刻不再向后滚动；已过期返回 0。 */
    fun minutesUntilDeadline(now: LocalDateTime, deadline: LocalDateTime): Int {
        val start = now.truncatedTo(ChronoUnit.MINUTES)
        val diffMillis = Duration.between(start, deadline).toMillis()
        return Math.floorDiv(diffMillis, 60_000L).toInt().coerceAtLeast(0)
    }

    fun evaluateFertilizerDeadline(
        now: LocalDateTime,
        deadlineClock: String,
        fermentMinutes: Int,
    ): FertilizerDeadlineStatus? {
        val availableMinutes = minutesUntilDeadline(now, deadlineClock) ?: return null
        return buildDeadlineStatus(now, availableMinutes, fermentMinutes)
    }

    fun evaluateFertilizerDeadline(
        now: LocalDateTime,
        deadline: LocalDateTime,
        fermentMinutes: Int,
    ): FertilizerDeadlineStatus {
        val availableMinutes = minutesUntilDeadline(now, deadline)
        return buildDeadlineStatus(now, availableMinutes, fermentMinutes)
    }

    fun getFertilizerTiersWithDeadline(
        plantingLevel: Int,
        now: LocalDateTime,
        deadlineClock: String,
    ): List<FertilizerTierDeadline> {
        val availableMinutes = minutesUntilDeadline(now, deadlineClock) ?: return emptyList()
        return getFertilizerTiersForLevel(plantingLevel).map { tier ->
            FertilizerTierDeadline(
                tier = tier,
                status = buildDeadlineStatus(now, availableMinutes, tier.minutes),
            )
        }
    }

    fun getFertilizerTiersWithDeadline(
        plantingLevel: Int,
        now: LocalDateTime,
        deadline: LocalDateTime,
    ): List<FertilizerTierDeadline> {
        val availableMinutes = minutesUntilDeadline(now, deadline)
        return getFertilizerTiersForLevel(plantingLevel).map { tier ->
            FertilizerTierDeadline(
                tier = tier,
                status = buildDeadlineStatus(now, availableMinutes, tier.minutes),
            )
        }
    }

    /** 在截止前能完成的最高有效档位（排除 2 袋保底档）；一个都赶不上时返回 null。 */
    fun pickTierForDeadline(
        plantingLevel: Int,
        now: LocalDateTime,
        deadlineClock: String,
    ): FertilizerTierDeadline? =
        getFertilizerTiersWithDeadline(plantingLevel, now, deadlineClock)
            .filter { isDeadlineTier(it.tier) && it.status.fits }
            .lastOrNull()

    /** 在截止前能完成的最高有效档位（明确日期不回绕，排除 2 袋保底档）；赶不上返回 null。 */
    fun pickTierForDeadline(
        plantingLevel: Int,
        now: LocalDateTime,
        deadline: LocalDateTime,
    ): FertilizerTierDeadline? =
        getFertilizerTiersWithDeadline(plantingLevel, now, deadline)
            .filter { isDeadlineTier(it.tier) && it.status.fits }
            .lastOrNull()

    private fun buildDeadlineStatus(
        now: LocalDateTime,
        availableMinutes: Int,
        fermentMinutes: Int,
    ): FertilizerDeadlineStatus {
        val safeFerment = fermentMinutes.coerceAtLeast(0)
        val nowMinutes = now.hour * 60 + now.minute
        val finishMinuteOfDay = (nowMinutes + safeFerment) % MINUTES_PER_DAY
        return FertilizerDeadlineStatus(
            availableMinutes = availableMinutes,
            finishMinuteOfDay = finishMinuteOfDay,
            finishClock = formatClockMinutes(finishMinuteOfDay),
            fits = safeFerment <= availableMinutes,
            overMinutes = (safeFerment - availableMinutes).coerceAtLeast(0),
        )
    }

    private fun round1(value: Double): Double = round(value * 10.0) / 10.0
}
