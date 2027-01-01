package com.aliothmoon.maafw.flower

import com.aliothmoon.maafw.flower.FlowerHybrid.FastMultiEvalContext
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DC8
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DR8
import com.aliothmoon.maafw.flower.FlowerHybrid.SPAWN_COUNT
import com.aliothmoon.maafw.flower.FlowerHybrid.findMatchingRecipes
import com.aliothmoon.maafw.flower.FlowerHybrid.resolveSpawnMask
import kotlin.math.max
import kotlin.math.min

/** 花田杂交判定、M3/M1 产量分布估计与评估上下文构建（由 [FlowerHybrid] 统一对外暴露）。 */
internal object FlowerHybridGenetics {

    /** 计算整块花田的杂交判定次数、无效同花系邻株稀释对数、串色副产物与产出分布。 */
    fun evaluateGarden(
        rows: Int,
        cols: Int,
        cells: List<FlowerPlantCell?>,
        options: GardenEvaluationOptions = GardenEvaluationOptions(),
    ): GardenEvaluation {
        val total = rows * cols
        val obstacles = options.obstacles
        val boundaryMode = options.boundaryMode
        val targetColorSet: Set<FlowerColorId>? = when {
            !options.targetColors.isNullOrEmpty() -> options.targetColors.toSet()
            options.targetColor != null -> setOf(options.targetColor)
            else -> null
        }
        val hasTarget = options.targetFamily != null && targetColorSet != null

        val spawnCompetition = IntArray(total)
        val perCell = ArrayList<CellEvalResult>(total)
        var totalJudgments = 0
        var targetJudgments = 0
        var byproductJudgments = 0
        var invalidNeighborPairs = 0
        var plantedCount = 0
        var blockedCount = 0
        var obstacleCount = 0
        var minR = rows
        var maxR = -1
        var minC = cols
        var maxC = -1

        val activeSpawnKeys = HashSet<Long>()
        val outcomeMap = LinkedHashMap<String, OutcomeCount>()

        fun isEmpty(r: Int, c: Int): Boolean {
            if (r < 0 || r >= rows || c < 0 || c >= cols) return boundaryMode == BoundaryMode.OPEN_GRASS
            val idx = r * cols + c
            return (obstacles == null || !obstacles[idx]) && cells[idx] == null
        }

        val emptyCellResult = CellEvalResult(0, 0, 0, 0, 0, false, false, emptyList())

        for (i in 0 until total) {
            if (obstacles != null && obstacles[i]) {
                obstacleCount++
                perCell.add(emptyCellResult)
                continue
            }
            val plant = cells.getOrNull(i)
            if (plant == null) {
                perCell.add(emptyCellResult)
                continue
            }
            plantedCount++
            val r = i / cols
            val c = i % cols
            if (r < minR) minR = r
            if (r > maxR) maxR = r
            if (c < minC) minC = c
            if (c > maxC) maxC = c

            // 统计同花系无效邻株对（即使某端受阻也计入结构性无效相邻，去重仅计 i < nIdx）
            var cellInvalid = 0
            for (di in 0 until 8) {
                val nr = r + NEIGHBOR_DR8[di]
                val nc = c + NEIGHBOR_DC8[di]
                if (nr < 0 || nr >= rows || nc < 0 || nc >= cols) continue
                val nIdx = nr * cols + nc
                if (obstacles != null && obstacles[nIdx]) continue
                val neighbor = cells[nIdx] ?: continue
                if (neighbor.family == plant.family && findMatchingRecipes(plant, neighbor, options.trialRoute).isEmpty()) {
                    cellInvalid++
                    if (i < nIdx) invalidNeighborPairs++
                }
            }

            val mask = resolveSpawnMask(r, c, ::isEmpty)
            val diagonalFallback = mask > 15
            val openCount = SPAWN_COUNT[mask]
            if (openCount == 0) {
                blockedCount++
                perCell.add(CellEvalResult(0, 0, 0, cellInvalid, 0, false, true, emptyList()))
                continue
            }

            var count = 0
            var cellTarget = 0
            var cellByproduct = 0
            val produced = LinkedHashSet<FlowerColorId>()

            for (di in 0 until 8) {
                val nr = r + NEIGHBOR_DR8[di]
                val nc = c + NEIGHBOR_DC8[di]
                if (nr < 0 || nr >= rows || nc < 0 || nc >= cols) continue
                val nIdx = nr * cols + nc
                if (obstacles != null && obstacles[nIdx]) continue
                val neighbor = cells[nIdx] ?: continue
                val matches = findMatchingRecipes(plant, neighbor, options.trialRoute)
                if (matches.isEmpty()) continue
                count++
                totalJudgments++
                var matchedTarget = false
                for (m in matches) {
                    val familyOk = options.targetFamily == null || m.family == options.targetFamily
                    val colorOk = targetColorSet == null || m.result in targetColorSet
                    val isT = !hasTarget || (familyOk && colorOk)
                    if (isT) matchedTarget = true
                    produced.add(m.result)
                    val key = FlowerCatalog.flowerKey(m.family, m.result)
                    val existing = outcomeMap[key]
                    outcomeMap[key] = if (existing != null) {
                        existing.copy(judgments = existing.judgments + 1)
                    } else {
                        OutcomeCount(m.family, m.result, 1, isT)
                    }
                }
                if (matchedTarget) {
                    cellTarget++
                    targetJudgments++
                } else {
                    cellByproduct++
                    byproductJudgments++
                }
            }

            if (count > 0) {
                for (di in 0 until 8) {
                    if ((mask and (1 shl di)) == 0) continue
                    val er = r + NEIGHBOR_DR8[di]
                    val ec = c + NEIGHBOR_DC8[di]
                    if (er in 0 until rows && ec in 0 until cols) {
                        spawnCompetition[er * cols + ec] += count
                    }
                    activeSpawnKeys.add((er.toLong() + 1024L) * 4096L + (ec.toLong() + 1024L))
                }
            }

            perCell.add(
                CellEvalResult(
                    judgments = count,
                    targetJudgments = cellTarget,
                    byproductJudgments = cellByproduct,
                    invalidNeighbors = cellInvalid,
                    openNeighborCount = openCount,
                    diagonalFallback = diagonalFallback,
                    blocked = false,
                    producedColors = produced.toList(),
                ),
            )
        }

        val outcomeCounts = outcomeMap.values.sortedWith(
            compareByDescending<OutcomeCount> { it.isTarget }.thenByDescending { it.judgments },
        )

        return GardenEvaluation(
            totalJudgments = totalJudgments,
            targetJudgments = if (hasTarget) targetJudgments else totalJudgments,
            byproductJudgments = if (hasTarget) byproductJudgments else 0,
            invalidNeighborPairs = invalidNeighborPairs,
            plantedCount = plantedCount,
            blockedCount = blockedCount,
            obstacleCount = obstacleCount,
            playableCount = total - obstacleCount,
            activeSpawnSlots = activeSpawnKeys.size,
            boundingBoxRows = if (maxR >= minR) maxR - minR + 1 else 0,
            boundingBoxCols = if (maxC >= minC) maxC - minC + 1 else 0,
            spawnCompetition = spawnCompetition,
            perCell = perCell,
            outcomeCounts = outcomeCounts,
        )
    }

    /** 估算当前阵型在 M3/M1 实证模型下的次日目标产出期望、克隆量、分布与 4 档品质统计。 */
    fun estimateYieldDistribution(
        rows: Int,
        cols: Int,
        cells: List<FlowerPlantCell?>,
        options: GardenEvaluationOptions = GardenEvaluationOptions(),
        baseRate: Double = (FlowerYield.MODEL_DEFAULT_BASE_RATE_PCT[options.breedingModel] ?: 28.0) / 100.0,
        guestWaterCount: Int = 0,
        npcWaterCount: Int = 0,
        seed: Int = FlowerYield.DEFAULT_YIELD_SEED,
        sampleCount: Int = FlowerYield.DEFAULT_YIELD_SAMPLE_COUNT,
        newColorShare: Double = FlowerYield.EMPIRICAL_NEW_COLOR_SHARE,
    ): YieldEstimate {
        val boundaryMode = options.boundaryMode
        val obstacles = options.obstacles
        val breedingModel = options.breedingModel
        val guestBonusPct = FlowerCatalog.getWaterBonusPct(isGuest = true, count = guestWaterCount)
        val npcBonusPct = FlowerCatalog.getWaterBonusPct(isGuest = false, count = npcWaterCount)
        val effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(baseRate, guestWaterCount, npcWaterCount)
        val evalResult = evaluateGarden(rows, cols, cells, options)
        val targetColorSet: Set<FlowerColorId>? = when {
            !options.targetColors.isNullOrEmpty() -> options.targetColors.toSet()
            options.targetColor != null -> setOf(options.targetColor)
            else -> null
        }
        val hasTarget = options.targetFamily != null && targetColorSet != null

        fun isEmpty(r: Int, c: Int): Boolean {
            if (r < 0 || r >= rows || c < 0 || c >= cols) return boundaryMode == BoundaryMode.OPEN_GRASS
            val idx = r * cols + c
            return (obstacles == null || !obstacles[idx]) && cells[idx] == null
        }

        val targetOutcomes = evalResult.outcomeCounts.filter { it.isTarget }
        val targetKeyToIdx = HashMap<String, Int>(targetOutcomes.size * 2)
        val targetGradesPresent = BooleanArray(4)
        for (i in targetOutcomes.indices) {
            targetKeyToIdx[FlowerCatalog.flowerKey(targetOutcomes[i].family, targetOutcomes[i].color)] = i
            targetGradesPresent[FlowerCatalog.getFlowerQualityIndex(targetOutcomes[i].family, targetOutcomes[i].color)] = true
        }
        if (options.targetFamily != null && targetColorSet != null) {
            for (tc in targetColorSet) {
                targetGradesPresent[FlowerCatalog.getFlowerQualityIndex(options.targetFamily, tc)] = true
            }
        }

        // 建立所有成熟花株（含受阻株，因为受阻株仍可被未受阻邻株抽中配对）的连续索引
        val total = rows * cols
        val cellToPlantIdx = IntArray(total) { -1 }
        val plantCellIndices = ArrayList<Int>(evalResult.plantedCount)
        for (i in 0 until total) {
            if (obstacles != null && obstacles[i]) continue
            if (cells.getOrNull(i) != null) {
                cellToPlantIdx[i] = plantCellIndices.size
                plantCellIndices.add(i)
            }
        }

        val slotKeyToId = LinkedHashMap<Long, Int>()
        fun getSlotId(r: Int, c: Int): Int {
            val key = (r.toLong() + 1024L) * 4096L + (c.toLong() + 1024L)
            return slotKeyToId.getOrPut(key) { slotKeyToId.size }
        }

        val empiricalPlants = ArrayList<FlowerYield.EmpiricalPlantInput>(plantCellIndices.size)
        for (cellIdx in plantCellIndices) {
            val plant = cells[cellIdx]!!
            val r = cellIdx / cols
            val c = cellIdx % cols

            val orthoList = ArrayList<Int>(4)
            val diagList = ArrayList<Int>(4)
            for (di in 0 until 4) {
                val er = r + NEIGHBOR_DR8[di]
                val ec = c + NEIGHBOR_DC8[di]
                if (isEmpty(er, ec)) orthoList.add(getSlotId(er, ec))
            }
            for (di in 4 until 8) {
                val er = r + NEIGHBOR_DR8[di]
                val ec = c + NEIGHBOR_DC8[di]
                if (isEmpty(er, ec)) diagList.add(getSlotId(er, ec))
            }

            val neighbors = ArrayList<FlowerYield.EmpiricalNeighborEdge>(8)
            for (di in 0 until 8) {
                val nr = r + NEIGHBOR_DR8[di]
                val nc = c + NEIGHBOR_DC8[di]
                if (nr < 0 || nr >= rows || nc < 0 || nc >= cols) continue
                val nCellIdx = nr * cols + nc
                val partnerIdx = cellToPlantIdx[nCellIdx]
                if (partnerIdx < 0) continue
                val neighbor = cells[nCellIdx] ?: continue
                if (neighbor.family != plant.family) continue

                val matches = findMatchingRecipes(plant, neighbor, options.trialRoute)
                if (matches.isEmpty()) {
                    // 无效同花系邻株仍参与抽签并稀释有效配对概率
                    neighbors.add(
                        FlowerYield.EmpiricalNeighborEdge(
                            partnerIdx = partnerIdx,
                            recipeKind = 0,
                            targetIdx = -1,
                            resultQuality = 0,
                        ),
                    )
                    continue
                }

                val primary = matches.firstOrNull { m ->
                    val familyOk = options.targetFamily == null || m.family == options.targetFamily
                    val colorOk = targetColorSet == null || m.result in targetColorSet
                    !hasTarget || (familyOk && colorOk)
                } ?: matches[0]
                val familyOk = options.targetFamily == null || primary.family == options.targetFamily
                val colorOk = targetColorSet == null || primary.result in targetColorSet
                val isT = !hasTarget || (familyOk && colorOk)
                val tIdx = if (isT) {
                    targetKeyToIdx[FlowerCatalog.flowerKey(primary.family, primary.result)] ?: -1
                } else {
                    -1
                }
                neighbors.add(
                    FlowerYield.EmpiricalNeighborEdge(
                        partnerIdx = partnerIdx,
                        recipeKind = if (isT) 1 else 2,
                        targetIdx = tIdx,
                        resultQuality = FlowerCatalog.getFlowerQualityIndex(primary.family, primary.result),
                    ),
                )
            }

            empiricalPlants.add(
                FlowerYield.EmpiricalPlantInput(
                    orthoSlots = orthoList.toIntArray(),
                    diagSlots = diagList.toIntArray(),
                    plantQuality = FlowerCatalog.getFlowerQualityIndex(plant.family, plant.color),
                    neighbors = neighbors,
                ),
            )
        }

        val distRes = FlowerYield.computeEmpiricalYieldDistribution(
            plants = empiricalPlants,
            totalSlots = slotKeyToId.size,
            targetCount = targetOutcomes.size,
            effectiveRate = effectiveRate,
            breedingModel = breedingModel,
            newColorShare = newColorShare,
            seed = seed,
            sampleCount = sampleCount,
            targetGradesPresent = targetGradesPresent,
        )

        val pmf = distRes.pmf
        val maxYield = max(0, pmf.size - 1)
        val maxExplicit = min(5, maxYield)
        val distribution = ArrayList<YieldDistributionBin>(maxExplicit + 1)
        for (k in 0 until maxExplicit) {
            distribution.add(YieldDistributionBin(k, "$k", pmf.getOrElse(k) { 0.0 }))
        }
        var tailProb = 0.0
        for (k in maxExplicit until pmf.size) tailProb += pmf[k]
        distribution.add(
            YieldDistributionBin(
                count = maxExplicit,
                label = if (maxYield > maxExplicit) "$maxExplicit+" else "$maxExplicit",
                prob = tailProb,
            ),
        )

        val perTargetYields = targetOutcomes.mapIndexed { idx, o ->
            PerTargetYield(
                family = o.family,
                color = o.color,
                judgments = o.judgments,
                expectedYield = distRes.perTargetExpected.getOrElse(idx) { 0.0 },
            )
        }

        return YieldEstimate(
            breedingModel = breedingModel,
            baseRate = baseRate,
            guestBonusPct = guestBonusPct,
            npcBonusPct = npcBonusPct,
            effectiveRate = effectiveRate,
            newColorShare = newColorShare,
            effectiveTargetAttempts = distRes.effectiveTargetAttempts,
            rawExpectedTarget = distRes.effectiveTargetAttempts * effectiveRate * newColorShare,
            expectedTargetYield = distRes.expectedTargetYield,
            expectedByproductYield = distRes.expectedByproductYield,
            expectedCloneYield = distRes.expectedCloneYield,
            expectedTotalOffspring = distRes.expectedTotalOffspring,
            atLeastOneProb = distRes.atLeastOneProb,
            activeSpawnSlots = evalResult.activeSpawnSlots,
            maxPossibleYield = distRes.maxPossibleYield,
            estimationMethod = distRes.estimationMethod,
            sampleCount = distRes.sampleCount,
            pmf = pmf,
            distribution = distribution,
            perTargetYields = perTargetYields,
            byQuality = distRes.byQuality,
        )
    }

    internal fun createFastMultiEvalContext(
        rows: Int,
        cols: Int,
        openGrass: Boolean,
        family: FlowerFamilyId,
        parentColors: List<FlowerColorId>,
        targetColorSet: Set<FlowerColorId>,
        effectiveRate: Double,
        targetRanks: Map<FlowerColorId, Int> = emptyMap(),
        trialRoute: String? = null,
        breedingModel: BreedingModel = FlowerYield.DEFAULT_BREEDING_MODEL,
        newColorShare: Double = FlowerYield.EMPIRICAL_NEW_COLOR_SHARE,
    ): FastMultiEvalContext {
        val numColors = parentColors.size
        val stride = numColors + 1
        val pairRel = ByteArray(stride * stride)
        val pairRanks = IntArray(stride * stride)
        val levels = targetColorSet.map { targetRanks[it] ?: 0 }.distinct().sorted()
        val famRecipes = ArrayList(FlowerCatalog.getFamilyRecipes(family))
        FlowerCatalog.trialRecipe(trialRoute)?.takeIf { it.family == family }?.let { famRecipes.add(0, it) }

        for (i in 0 until numColors) {
            for (j in i until numColors) {
                val c1 = parentColors[i]
                val c2 = parentColors[j]
                var rel: Byte = 0
                for (r in famRecipes) {
                    if ((r.parentA == c1 && r.parentB == c2) || (r.parentA == c2 && r.parentB == c1)) {
                        if (r.result in targetColorSet) {
                            rel = 1
                            val rank = levels.indexOf(targetRanks[r.result] ?: 0).coerceAtLeast(0)
                            pairRanks[(i + 1) * stride + (j + 1)] = rank
                            pairRanks[(j + 1) * stride + (i + 1)] = rank
                            break
                        }
                        rel = 2
                    }
                }
                pairRel[(i + 1) * stride + (j + 1)] = rel
                pairRel[(j + 1) * stride + (i + 1)] = rel
            }
        }
        return FastMultiEvalContext(
            rows = rows,
            cols = cols,
            openGrass = openGrass,
            numColors = numColors,
            stride = stride,
            pairRel = pairRel,
            pairRanks = pairRanks,
            rankCount = max(1, levels.size),
            breedingModel = breedingModel,
            newColorShare = newColorShare,
            buf = FlowerEmpiricalEval.EmpiricalEvalBuffers(rows, cols, effectiveRate),
        )
    }
}
