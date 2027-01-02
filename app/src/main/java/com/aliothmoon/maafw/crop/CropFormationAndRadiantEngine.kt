package com.aliothmoon.maafw.crop

import java.time.LocalDate

/** 普通梦幻果王连续出货次数 -> 下一次成王触发焕彩的概率行（核验自 `BCropMutantCheckCfg`）。 */
data class RadiantPityRow(
    val commonCount: Int,
    val radiantPct: Int,
)

/** 单款焕彩果王在当前保底档与周边颜色植株条件下的概率评估项。 */
data class RadiantEvalEntry(
    val mutant: CropMutantDef,
    val matchedCount: Int,
    val boosted: Boolean,
    val effectiveWeight: Int,
    /** 在触发「焕彩」前提下，抽中这一款的占比（0.0..1.0）。 */
    val shareWhenRadiant: Double,
    /** 已成王前提下，最终得到这一款焕彩果王的概率（0.0..1.0）= 焕彩触发率 × 款式占比。 */
    val overallProb: Double,
)

/** 某作物 4 种焕彩果王的整体诱变分布评估结果（不含成王概率本身）。 */
data class RadiantEvalResult(
    val pityCommonCount: Int,
    /** 已成王时按当前保底档触发焕彩的概率（0.0..1.0）。 */
    val radiantTriggerProb: Double,
    val entries: List<RadiantEvalEntry>,
)

/** 4 种标准作物种植阵型标识（对齐上游 `FormationGuide.tsx`）。 */
enum class CropFormationId {
    GIANT,
    ALIEN,
    KING,
    RADIANT,
}

/** 3×3 种植阵型图解中的单格角色。 */
enum class FormationCellKind {
    EMPTY,
    CENTER,
    SAME_CROP,
    OTHER_CROP,
    GIANT,
    ALIEN,
    PENDING_SEED,
    KING,
    GIANT_SHORT,
    ALIEN_SHORT,
    COLOR_PLANT,
}

/** 独立 2+1 梦幻果王方阵规格（核验自 `cropPlannerData.ts`）。 */
data class KingSquareSpec(
    val plots: Int = 3,
    val footprintTiles: Int = 4,
    val seeds: Int = 1,
    val giant: Int = 1,
    val alien: Int = 1,
    val consumedOnSuccess: Int = 3,
    val consumedOnFailure: Int = 0,
)

/** 单次判定的作物目标事件类型。 */
enum class CropEventKind {
    GIANT,
    ALIEN,
    KING,
}

/** 概率来源标识（区分暂估基线、社区观测与停用未知）。 */
enum class CropRateSource {
    ASSUMPTION,
    OBSERVATION,
    UNKNOWN,
}

/** 作物目标定义（丰硕 / 奇异 / 成王 / 任意焕彩 / 指定焕彩款式）。 */
sealed interface CropTarget {
    val seedId: Int

    data class Giant(override val seedId: Int) : CropTarget
    data class Alien(override val seedId: Int) : CropTarget
    data class King(override val seedId: Int) : CropTarget
    data class Radiant(override val seedId: Int) : CropTarget
    data class Variant(override val seedId: Int, val fruitId: Int) : CropTarget
}

/** 单个事件的概率输入：可为暂估百分比或实测成功/总判定样本。 */
sealed interface CropRate {
    data class Assumption(val percent: Double) : CropRate {
        init {
            require(percent.isFinite() && percent in 0.0..100.0) {
                "Expected percentage in 0..100, got $percent"
            }
        }
    }

    data class Observation(val successes: Int, val attempts: Int) : CropRate {
        init {
            require(attempts > 0 && successes in 0..attempts) {
                "Invalid observation counts: successes=$successes attempts=$attempts"
            }
        }
    }
}

/** 单作物的丰硕 / 奇异 / 成王出率覆盖表；字段为 null 时表示显式停用估计。 */
data class CropRates(
    val giant: CropRate?,
    val alien: CropRate?,
    val king: CropRate?,
)

/** 单株或单阵一次判定的边际概率结果（语义对齐上游 `cropPlannerRates.ts::cropAttemptChance`）。 */
data class CropAttemptChanceResult(
    val event: CropEventKind,
    val source: CropRateSource,
    /** 单次判定达成目标的概率（0.0..1.0），缺保底或出率未知时为 null。 */
    val probability: Double?,
    /** 仅对焕彩目标有意义：已成王条件下命中目标的条件概率（0.0..1.0）。 */
    val conditionalOnKing: Double?,
)

/**
 * 农作物阵型指南、焕彩果王保底/九宫格诱变概率模拟器与收获/重判节奏引擎。
 *
 * 严格纯 Kotlin 离线算法、零中文字面量（界面文案走 `strings.xml`）。
 */
object CropFormationAndRadiantEngine {

    /** 玩家可用总耕地上限（对齐上游 `cropPlannerData.ts::MAX_CROP_PLOTS`）。 */
    const val MAX_CROP_PLOTS: Int = 90

    /** 无提质肥单次成王基线率（4%）与精品提质肥无虫害成王率（8%）。 */
    const val KING_BASE_RATE_PCT: Int = 4
    const val KING_SUPERIOR_RATE_PCT: Int = 8

    /** 紫品质（丰硕+奇异合计）理论基准率（核验自 `BCropRankCfg`）。 */
    const val PURPLE_RATE_SELF_WATERED_PCT: Double = (4.0 / 96.0) * 100.0
    const val PURPLE_RATE_FRIEND_WATERED_PCT: Double = (12.0 / 96.0) * 100.0
    const val PURPLE_RATE_SUPERIOR_FERTILIZED_PCT: Double = (15.0 / 92.0) * 100.0

    const val MIN_PITY_COUNT: Int = 0
    const val MAX_PITY_COUNT: Int = 4
    const val MAX_SURROUNDING_SLOTS: Int = 8
    const val NINE_GRID_SIZE: Int = 9
    const val NINE_GRID_CENTER_INDEX: Int = 4

    val KING_SQUARE: KingSquareSpec = KingSquareSpec()

    /** 保底计数表：连续产出 0/1/2/3/4 次普通果王 -> 下次成王焕彩概率 10%/20%/50%/60%/100%。 */
    val RADIANT_PITY_TABLE: List<RadiantPityRow> = listOf(
        RadiantPityRow(commonCount = 0, radiantPct = 10),
        RadiantPityRow(commonCount = 1, radiantPct = 20),
        RadiantPityRow(commonCount = 2, radiantPct = 50),
        RadiantPityRow(commonCount = 3, radiantPct = 60),
        RadiantPityRow(commonCount = 4, radiantPct = 100),
    )

    val PROVISIONAL_CROP_RATES: CropRates = CropRates(
        giant = CropRate.Assumption(10.0),
        alien = CropRate.Assumption(10.0),
        king = CropRate.Assumption(KING_BASE_RATE_PCT.toDouble()),
    )

    val UNKNOWN_CROP_RATES: CropRates = CropRates(giant = null, alien = null, king = null)

    /**
     * 4 种经典 3×3 种植阵型布局（行优先 9 格，与上游 `FormationGuide.tsx` 逐格一致）。
     */
    private val FORMATIONS: Map<CropFormationId, List<FormationCellKind>> = mapOf(
        CropFormationId.GIANT to listOf(
            FormationCellKind.EMPTY, FormationCellKind.EMPTY, FormationCellKind.EMPTY,
            FormationCellKind.EMPTY, FormationCellKind.CENTER, FormationCellKind.SAME_CROP,
            FormationCellKind.EMPTY, FormationCellKind.SAME_CROP, FormationCellKind.SAME_CROP,
        ),
        CropFormationId.ALIEN to listOf(
            FormationCellKind.OTHER_CROP, FormationCellKind.OTHER_CROP, FormationCellKind.OTHER_CROP,
            FormationCellKind.SAME_CROP, FormationCellKind.CENTER, FormationCellKind.SAME_CROP,
            FormationCellKind.OTHER_CROP, FormationCellKind.OTHER_CROP, FormationCellKind.OTHER_CROP,
        ),
        CropFormationId.KING to listOf(
            FormationCellKind.EMPTY, FormationCellKind.EMPTY, FormationCellKind.EMPTY,
            FormationCellKind.EMPTY, FormationCellKind.PENDING_SEED, FormationCellKind.GIANT,
            FormationCellKind.EMPTY, FormationCellKind.ALIEN, FormationCellKind.EMPTY,
        ),
        CropFormationId.RADIANT to listOf(
            FormationCellKind.COLOR_PLANT, FormationCellKind.COLOR_PLANT, FormationCellKind.COLOR_PLANT,
            FormationCellKind.COLOR_PLANT, FormationCellKind.KING, FormationCellKind.GIANT_SHORT,
            FormationCellKind.COLOR_PLANT, FormationCellKind.ALIEN_SHORT, FormationCellKind.EMPTY,
        ),
    )

    fun formationCells(id: CropFormationId): List<FormationCellKind> =
        FORMATIONS[id] ?: FORMATIONS.getValue(CropFormationId.RADIANT)

    /** 构造全零周边颜色标签计数映射。 */
    fun emptySurroundingTags(): Map<MutantColorTag, Int> =
        MutantColorTag.entries.associateWith { 0 }

    /** 构造 9 格全空的九宫格周围 1 格状态（中心格索引 4 固定代表果王本身）。 */
    fun emptyNineGrid(): List<MutantColorTag?> = List(NINE_GRID_SIZE) { null }

    /**
     * 将交互式 3×3 九宫格（长度 9，索引 4 为中心果王，不计入周边植物）统计为各颜色标签数量。
     */
    fun countSurroundingFromNineGrid(grid: List<MutantColorTag?>): Map<MutantColorTag, Int> {
        val counts = LinkedHashMap<MutantColorTag, Int>(MutantColorTag.entries.size)
        for (tag in MutantColorTag.entries) {
            counts[tag] = 0
        }
        val limit = minOf(grid.size, NINE_GRID_SIZE)
        for (idx in 0..<limit) {
            if (idx == NINE_GRID_CENTER_INDEX) continue
            val tag = grid[idx] ?: continue
            counts[tag] = (counts[tag] ?: 0) + 1
        }
        return counts
    }

    /**
     * 由周边颜色标签计数映射重建可视化 3×3 九宫格（按颜色顺序填充外圈 8 格，超出 8 格截断用于预览）。
     */
    fun nineGridFromSurroundingCounts(counts: Map<MutantColorTag, Int>): List<MutantColorTag?> {
        val outerIndices = intArrayOf(0, 1, 2, 3, 5, 6, 7, 8)
        val cells = MutableList<MutantColorTag?>(NINE_GRID_SIZE) { null }
        var cursor = 0
        for (tag in MutantColorTag.entries) {
            val qty = (counts[tag] ?: 0).coerceAtLeast(0)
            repeat(qty) {
                if (cursor < outerIndices.size) {
                    cells[outerIndices[cursor++]] = tag
                }
            }
        }
        return cells
    }

    /** 为目标焕彩果王生成一键满足阈值加成的最简周边颜色计数。 */
    fun optimalSurroundingForMutant(mutant: CropMutantDef): Map<MutantColorTag, Int> {
        val base = LinkedHashMap<MutantColorTag, Int>(MutantColorTag.entries.size)
        for (tag in MutantColorTag.entries) {
            base[tag] = 0
        }
        val primaryTag = mutant.colorTags.firstOrNull()
        if (primaryTag != null) {
            base[primaryTag] = mutant.tagThreshold.coerceIn(0, MAX_SURROUNDING_SLOTS)
        }
        return base
    }

    /**
     * 按当前保底档位与周围 1 格颜色标签计数计算成王后 4 款焕彩果王的诱变概率分布
     * （核验自 `cropRadiant.ts::evaluateRadiantProbabilities`）。
     */
    fun evaluateRadiantProbabilities(
        crop: CropDef,
        pityCommonCount: Int,
        surroundingTagCounts: Map<MutantColorTag, Int>,
    ): RadiantEvalResult {
        val clampedPity = pityCommonCount.coerceIn(MIN_PITY_COUNT, MAX_PITY_COUNT)
        val pityRow = RADIANT_PITY_TABLE[clampedPity]
        val radiantTriggerProb = pityRow.radiantPct / 100.0

        val raw = crop.mutants.map { mutant ->
            var matchedCount = 0
            for (tag in mutant.colorTags) {
                matchedCount += (surroundingTagCounts[tag] ?: 0).coerceAtLeast(0)
            }
            val boosted = matchedCount >= mutant.tagThreshold
            val effectiveWeight = mutant.baseWeight + if (boosted) mutant.tagBoostWeight else 0
            RawRadiantItem(
                mutant = mutant,
                matchedCount = matchedCount,
                boosted = boosted,
                effectiveWeight = effectiveWeight,
            )
        }

        val totalWeight = raw.sumOf { it.effectiveWeight }.coerceAtLeast(1)
        val entries = raw.map { item ->
            val shareWhenRadiant = item.effectiveWeight.toDouble() / totalWeight.toDouble()
            RadiantEvalEntry(
                mutant = item.mutant,
                matchedCount = item.matchedCount,
                boosted = item.boosted,
                effectiveWeight = item.effectiveWeight,
                shareWhenRadiant = shareWhenRadiant,
                overallProb = radiantTriggerProb * shareWhenRadiant,
            )
        }

        return RadiantEvalResult(
            pityCommonCount = clampedPity,
            radiantTriggerProb = radiantTriggerProb,
            entries = entries,
        )
    }

    /** 便捷重载：直接以 3×3 九宫格状态评估焕彩概率。 */
    fun evaluateRadiantFromNineGrid(
        crop: CropDef,
        pityCommonCount: Int,
        nineGrid: List<MutantColorTag?>,
    ): RadiantEvalResult = evaluateRadiantProbabilities(
        crop = crop,
        pityCommonCount = pityCommonCount,
        surroundingTagCounts = countSurroundingFromNineGrid(nineGrid),
    )

    /** 首茬从播种游戏日计，后续每茬从上次采摘游戏日重计一个生长周期（未施速生肥自然周期）。 */
    fun cropHarvestDate(seedId: Int, startGameDay: LocalDate, round: Int = 1): LocalDate {
        val crop = requireNotNull(CropCatalog.bySeedId(seedId)) { "Unknown crop seed: $seedId" }
        require(round in 1..crop.rounds) { "Invalid harvest round $round for seed $seedId (max=${crop.rounds})" }
        val days = if (round == 1) crop.firstHarvestDays else requireNotNull(crop.regrowthDays)
        return startGameDay.plusDays(days.toLong())
    }

    /** 成王失败时 2+1 三格作物不消耗，顺延至下一个同种作物生长周期成熟日再判定。 */
    fun cropKingRetryDate(seedId: Int, failedGameDay: LocalDate): LocalDate {
        val crop = requireNotNull(CropCatalog.bySeedId(seedId)) { "Unknown crop seed: $seedId" }
        return failedGameDay.plusDays(crop.kingRetryDays.toLong())
    }

    fun rateProbability(rate: CropRate?): Double? = when (rate) {
        null -> null
        is CropRate.Assumption -> rate.percent / 100.0
        is CropRate.Observation -> rate.successes.toDouble() / rate.attempts.toDouble()
    }

    /** 合并同作物、同事件、同等条件下的多批观测样本；空样本返回 null（不覆盖暂估）。 */
    fun poolCropObservations(samples: List<CropRate.Observation>): CropRate.Observation? {
        if (samples.isEmpty()) return null
        var totalSuccesses = 0L
        var totalAttempts = 0L
        for (sample in samples) {
            totalSuccesses += sample.successes.toLong()
            totalAttempts += sample.attempts.toLong()
        }
        require(totalAttempts in 1L..Int.MAX_VALUE.toLong() && totalSuccesses in 0L..totalAttempts) {
            "Pooled observation counts overflow Int range"
        }
        return CropRate.Observation(
            successes = totalSuccesses.toInt(),
            attempts = totalAttempts.toInt(),
        )
    }

    /**
     * 计算单株或单阵一次判定的边际概率（对齐上游 `cropPlannerRates.ts::cropAttemptChance`）。
     * - 未提供 `pityCommonCount` 时，普通成王/丰硕/奇异仍可计算，焕彩目标概率返回 null；
     * - 基础出率为 0 时直接返回 0.0。
     */
    fun evaluateCropAttemptChance(
        target: CropTarget,
        ratesBySeed: Map<Int, CropRates> = emptyMap(),
        pityCommonCount: Int? = null,
        surroundingTagCounts: Map<MutantColorTag, Int> = emptyMap(),
    ): CropAttemptChanceResult {
        val crop = requireNotNull(CropCatalog.bySeedId(target.seedId)) {
            "Unknown crop seed: ${target.seedId}"
        }
        if (target is CropTarget.Variant) {
            require(crop.mutants.any { it.fruitId == target.fruitId }) {
                "Variant ${target.fruitId} does not belong to crop ${target.seedId}"
            }
        }
        if (pityCommonCount != null) {
            require(pityCommonCount in MIN_PITY_COUNT..MAX_PITY_COUNT) {
                "Invalid ordinary king streak: $pityCommonCount"
            }
        }
        for ((_, count) in surroundingTagCounts) {
            require(count in 0..MAX_SURROUNDING_SLOTS) {
                "Invalid neighboring color count: $count"
            }
        }

        val rates = ratesBySeed[target.seedId] ?: PROVISIONAL_CROP_RATES
        val event = when (target) {
            is CropTarget.Giant -> CropEventKind.GIANT
            is CropTarget.Alien -> CropEventKind.ALIEN
            is CropTarget.King,
            is CropTarget.Radiant,
            is CropTarget.Variant,
            -> CropEventKind.KING
        }
        val rate = when (event) {
            CropEventKind.GIANT -> rates.giant
            CropEventKind.ALIEN -> rates.alien
            CropEventKind.KING -> rates.king
        }
        val base = rateProbability(rate)
        val source = when (rate) {
            null -> CropRateSource.UNKNOWN
            is CropRate.Assumption -> CropRateSource.ASSUMPTION
            is CropRate.Observation -> CropRateSource.OBSERVATION
        }
        if (target !is CropTarget.Radiant && target !is CropTarget.Variant) {
            return CropAttemptChanceResult(
                event = event,
                source = source,
                probability = base,
                conditionalOnKing = null,
            )
        }

        val radiant = pityCommonCount?.let { evaluateRadiantProbabilities(crop, it, surroundingTagCounts) }
        val conditionalOnKing = when (target) {
            is CropTarget.Variant ->
                radiant?.entries?.firstOrNull { it.mutant.fruitId == target.fruitId }?.overallProb
            is CropTarget.Radiant ->
                radiant?.radiantTriggerProb
            else -> null
        }
        val probability = when {
            base == 0.0 -> 0.0
            base == null || conditionalOnKing == null -> null
            else -> base * conditionalOnKing
        }
        return CropAttemptChanceResult(
            event = event,
            source = source,
            probability = probability,
            conditionalOnKing = conditionalOnKing,
        )
    }

    private data class RawRadiantItem(
        val mutant: CropMutantDef,
        val matchedCount: Int,
        val boosted: Boolean,
        val effectiveWeight: Int,
    )
}
