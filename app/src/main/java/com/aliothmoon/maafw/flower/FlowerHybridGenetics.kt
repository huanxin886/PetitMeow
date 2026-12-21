package com.aliothmoon.maafw.flower

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

import com.aliothmoon.maafw.flower.FlowerHybrid.FastMultiEvalContext
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DC8
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DR8
import com.aliothmoon.maafw.flower.FlowerHybrid.SPAWN_COUNT
import com.aliothmoon.maafw.flower.FlowerHybrid.SlotBuffer
import com.aliothmoon.maafw.flower.FlowerHybrid.findMatchingRecipes
import com.aliothmoon.maafw.flower.FlowerHybrid.preferredSpawnMask
import com.aliothmoon.maafw.flower.FlowerHybrid.resolveSpawnMask

/** 花田杂交判定、产量分布估计与快速网格评估内核（由 [FlowerHybrid] 统一对外暴露）。 */
internal object FlowerHybridGenetics {
    /** 计算整块花田的杂交判定次数、串色副产物与产出分布。 */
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

        val emptyCellResult = CellEvalResult(0, 0, 0, 0, false, false, emptyList())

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

            val mask = resolveSpawnMask(r, c, ::isEmpty)
            val diagonalFallback = mask > 15
            val openCount = SPAWN_COUNT[mask]
            if (openCount == 0) {
                blockedCount++
                perCell.add(CellEvalResult(0, 0, 0, 0, false, true, emptyList()))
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

    /** 估算当前阵型在给定参考概率与浇水加成下的次日目标花色产出期望与概率分布。 */
    fun estimateYieldDistribution(
        rows: Int,
        cols: Int,
        cells: List<FlowerPlantCell?>,
        options: GardenEvaluationOptions = GardenEvaluationOptions(),
        baseRate: Double = 0.08,
        guestWaterCount: Int = 0,
        npcWaterCount: Int = 0,
        seed: Int = FlowerYield.DEFAULT_YIELD_SEED,
        sampleCount: Int = FlowerYield.DEFAULT_YIELD_SAMPLE_COUNT,
    ): YieldEstimate {
        val boundaryMode = options.boundaryMode
        val obstacles = options.obstacles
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
        for (i in targetOutcomes.indices) {
            targetKeyToIdx[FlowerCatalog.flowerKey(targetOutcomes[i].family, targetOutcomes[i].color)] = i
        }

        val slotKeyToId = LinkedHashMap<Long, Int>()
        val yieldPlants = ArrayList<FlowerYield.YieldPlantInput>()

        for (i in 0 until rows * cols) {
            val info = evalResult.perCell[i]
            if (info.blocked || info.judgments <= 0 || info.openNeighborCount <= 0) continue
            val plant = cells[i] ?: continue
            val r = i / cols
            val c = i % cols
            val mask = resolveSpawnMask(r, c, ::isEmpty)
            val slotIds = ArrayList<Int>(4)
            for (di in 0 until 8) {
                if ((mask and (1 shl di)) == 0) continue
                val er = r + NEIGHBOR_DR8[di]
                val ec = c + NEIGHBOR_DC8[di]
                val key = (er.toLong() + 1024L) * 4096L + (ec.toLong() + 1024L)
                val sid = slotKeyToId.getOrPut(key) { slotKeyToId.size }
                slotIds.add(sid)
            }
            if (slotIds.isEmpty()) continue

            val targetCheckCounts = LinkedHashMap<Int, Int>()
            if (info.targetJudgments > 0) {
                for (di in 0 until 8) {
                    val nr = r + NEIGHBOR_DR8[di]
                    val nc = c + NEIGHBOR_DC8[di]
                    if (nr < 0 || nr >= rows || nc < 0 || nc >= cols) continue
                    val nIdx = nr * cols + nc
                    if (obstacles != null && obstacles[nIdx]) continue
                    val neighbor = cells[nIdx] ?: continue
                    val matches = findMatchingRecipes(plant, neighbor, options.trialRoute)
                    for (m in matches) {
                        val familyOk = options.targetFamily == null || m.family == options.targetFamily
                        val colorOk = targetColorSet == null || m.result in targetColorSet
                        val isT = !hasTarget || (familyOk && colorOk)
                        if (!isT) continue
                        val idx = targetKeyToIdx[FlowerCatalog.flowerKey(m.family, m.result)] ?: continue
                        targetCheckCounts[idx] = (targetCheckCounts[idx] ?: 0) + 1
                    }
                }
            }

            yieldPlants.add(
                FlowerYield.YieldPlantInput(
                    slots = slotIds.toIntArray(),
                    targetChecks = targetCheckCounts.map { (k, v) -> FlowerYield.YieldTargetCheck(k, v) },
                    totalTargetChecks = info.targetJudgments,
                    byproductChecks = info.byproductJudgments,
                ),
            )
        }

        val distRes = FlowerYield.computeMutuallyExclusiveYieldDistribution(
            plants = yieldPlants,
            totalSlots = slotKeyToId.size,
            targetCount = targetOutcomes.size,
            effectiveRate = effectiveRate,
            seed = seed,
            sampleCount = sampleCount,
        )

        val expectedTargetYield = distRes.expectedTargetYield
        val rawExpectedTarget = evalResult.targetJudgments * effectiveRate
        val collisionLoss = max(0.0, rawExpectedTarget - expectedTargetYield)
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
            baseRate = baseRate,
            guestBonusPct = guestBonusPct,
            npcBonusPct = npcBonusPct,
            effectiveRate = effectiveRate,
            rawExpectedTarget = rawExpectedTarget,
            expectedTargetYield = expectedTargetYield,
            collisionLoss = collisionLoss,
            atLeastOneProb = distRes.atLeastOneProb,
            activeSpawnSlots = evalResult.activeSpawnSlots,
            maxPossibleYield = distRes.maxPossibleYield,
            estimationMethod = distRes.estimationMethod,
            sampleCount = distRes.sampleCount,
            pmf = pmf,
            distribution = distribution,
            perTargetYields = perTargetYields,
        )
    }

    /** 候选阵型优劣比较（支持严格防串色、目标优先级分档、期望产出、紧凑度） */
    fun isBetterScore(
        a: CandidateScore,
        b: CandidateScore,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
    ): Boolean {
        if (strictNoByproduct) {
            val aValid = a.byproductJudgments == 0
            val bValid = b.byproductJudgments == 0
            if (aValid != bValid) return aValid
            if (!aValid && a.byproductJudgments != b.byproductJudgments) {
                return a.byproductJudgments < b.byproductJudgments
            }
        }
        val differentYield = abs(a.expectedYield - b.expectedYield) > 1e-6
        if (objective == SolveObjective.MAX_EXPECTED && differentYield) return a.expectedYield > b.expectedYield
        if (a.targetJudgments != b.targetJudgments) return a.targetJudgments > b.targetJudgments
        if (a.byproductJudgments != b.byproductJudgments) return a.byproductJudgments < b.byproductJudgments
        val ra = a.checksByRank
        val rb = b.checksByRank
        if (ra != null && rb != null && ra.size == rb.size) {
            for (i in ra.size - 1 downTo 1) {
                if (ra[i] != rb[i]) return ra[i] > rb[i]
            }
        }
        if (differentYield) return a.expectedYield > b.expectedYield
        if (a.planted != b.planted) return a.planted < b.planted
        if (a.bboxArea != b.bboxArea) return a.bboxArea < b.bboxArea
        if (a.bboxPerim != b.bboxPerim) return a.bboxPerim < b.bboxPerim
        return false
    }

    private fun addSlotChecks(
        buf: SlotBuffer,
        startCount: Int,
        r: Int,
        c: Int,
        stride: Int,
        startMask: Int,
        degree: Int,
        targets: Int,
        others: Int,
    ): Int {
        var count = startCount
        var mask = startMask
        val shift = (degree - 1) * 6
        while (mask != 0) {
            val di = Integer.numberOfTrailingZeros(mask)
            mask = mask and (mask - 1)
            val index = (r + 1 + NEIGHBOR_DR8[di]) * stride + c + 1 + NEIGHBOR_DC8[di]
            if (buf.total[index] == 0) buf.touched[count++] = index
            buf.total[index] += (targets + others) shl shift
            buf.target[index] += targets shl shift
        }
        return count
    }

    private fun sumSlotProbabilities(buf: SlotBuffer, count: Int): Double {
        var expected = 0.0
        for (i in 0 until count) {
            val index = buf.touched[i]
            val total = buf.total[index]
            val target = buf.target[index]
            buf.total[index] = 0
            buf.target[index] = 0
            if (target == 0) continue
            val key = (total.toLong() shl 24) or (target.toLong() and 0xffffffL)
            var prob = buf.cache[key]
            if (prob == null) {
                for (d in 1..4) {
                    buf.totalByDegree[d] = (total ushr (6 * (d - 1))) and 63
                    buf.targetByDegree[d] = (target ushr (6 * (d - 1))) and 63
                }
                prob = FlowerYield.computeExactSlotTargetProb(
                    buf.totalByDegree,
                    buf.targetByDegree,
                    buf.rate,
                    buf.dp,
                    buf.reduced,
                )
                if (buf.cache.size < 8192) buf.cache[key] = prob
            }
            expected += prob
        }
        return expected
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
        val padCols = cols + 2
        return FastMultiEvalContext(
            rows = rows,
            cols = cols,
            openGrass = openGrass,
            numColors = numColors,
            stride = stride,
            pairRel = pairRel,
            pairRanks = pairRanks,
            rankCount = max(1, levels.size),
            neighborRanks = IntArray(8),
            padCols = padCols,
            slots = SlotBuffer((rows + 2) * padCols, effectiveRate),
        )
    }

    /** 通用 K 色高速评估函数（grid: -1=障碍, 0=空位, 1..K=亲本色索引） */
    internal fun fastEvaluateMultiGrid(
        grid: ByteArray,
        ctx: FastMultiEvalContext,
        checksByRank: IntArray? = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null,
    ): CandidateScore {
        val rows = ctx.rows
        val cols = ctx.cols
        val openGrass = ctx.openGrass
        val stride = ctx.stride
        val pairRel = ctx.pairRel
        val pairRanks = ctx.pairRanks
        val neighborRanks = ctx.neighborRanks
        val padCols = ctx.padCols
        val slots = ctx.slots

        checksByRank?.fill(0)
        var targetJudgments = 0
        var byproductJudgments = 0
        var planted = 0
        var minR = rows
        var maxR = -1
        var minC = cols
        var maxC = -1
        var touchedCount = 0

        for (r in 0 until rows) {
            val rowOff = r * cols
            for (c in 0 until cols) {
                val v = grid[rowOff + c].toInt()
                if (v <= 0) continue
                planted++
                if (r < minR) minR = r
                if (r > maxR) maxR = r
                if (c < minC) minC = c
                if (c > maxC) maxC = c

                var emptyMask = 0
                var cellT = 0
                var cellB = 0
                val vOff = v * stride

                for (di in 0 until 8) {
                    val nr = r + NEIGHBOR_DR8[di]
                    val nc = c + NEIGHBOR_DC8[di]
                    val outside = nr < 0 || nr >= rows || nc < 0 || nc >= cols
                    val nv = if (outside) (if (openGrass) 0 else -1) else grid[nr * cols + nc].toInt()
                    if (nv == 0) {
                        emptyMask = emptyMask or (1 shl di)
                    } else if (nv > 0) {
                        val rel = pairRel[vOff + nv].toInt()
                        if (rel == 1) {
                            if (checksByRank != null) neighborRanks[cellT] = pairRanks[vOff + nv]
                            cellT++
                        } else if (rel == 2) {
                            cellB++
                        }
                    }
                }

                val openMask = preferredSpawnMask(emptyMask)
                val openCnt = SPAWN_COUNT[openMask]
                if (openCnt == 0 || (cellT == 0 && cellB == 0)) continue
                if (checksByRank != null) {
                    for (k in 0 until cellT) checksByRank[neighborRanks[k]]++
                }
                targetJudgments += cellT
                byproductJudgments += cellB
                touchedCount = addSlotChecks(slots, touchedCount, r, c, padCols, openMask, openCnt, cellT, cellB)
            }
        }

        val expectedYield = sumSlotProbabilities(slots, touchedCount)
        val bboxRows = if (maxR >= minR) maxR - minR + 1 else 0
        val bboxCols = if (maxC >= minC) maxC - minC + 1 else 0

        return CandidateScore(
            targetJudgments = targetJudgments,
            checksByRank = checksByRank,
            byproductJudgments = byproductJudgments,
            expectedYield = expectedYield,
            planted = planted,
            bboxArea = bboxRows * bboxCols,
            bboxPerim = bboxRows + bboxCols,
        )
    }
}
