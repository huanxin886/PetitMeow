package com.aliothmoon.maafw.flower

import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

/**
 * 花卉杂交次日目标产量概率分布引擎（PR #1796 实证 M3/M1 顺序结算模型，对应上游 `flowerYield.ts`）。
 *
 * 1. 支持 **M3（发起锁）** 与 **M1（双亲锁）** 两种官方/实测杂交结算模型；
 * 2. 孤立 1+1 配对（所有亲本邻株数 ≤ 1 且有效出苗槽位互不相交）走零误差解析快路径（`EXACT`）；
 * 3. 其余任意拓扑执行固定种子 xorshift32 顺序蒙特卡洛抽样（支持动态斜角回退、同花系无效邻株稀释与 4 档品质联合分布）。
 */
object FlowerYield {

    val DEFAULT_BREEDING_MODEL: BreedingModel = BreedingModel.M3
    const val EMPIRICAL_NEW_COLOR_SHARE: Double = 0.280876
    const val DEFAULT_YIELD_SEED: Int = 0x517cc1b7
    const val DEFAULT_YIELD_SAMPLE_COUNT: Int = 4096

    val MODEL_DEFAULT_BASE_RATE_PCT: Map<BreedingModel, Double> = mapOf(
        BreedingModel.M3 to 28.0,
        BreedingModel.M1 to 41.7,
    )

    val QUALITY_GRADE_NAMES: List<String> = listOf("common", "blue", "purple", "gold")

    /** 切换 M3/M1 模型时，若基础概率仍处于原模型默认值则自动联动切至新模型默认值，否则保留用户自定义值。 */
    fun switchBreedingModel(
        currentModel: BreedingModel,
        nextModel: BreedingModel,
        currentBaseRatePct: Double,
    ): Double {
        if (currentModel == nextModel) return currentBaseRatePct
        val curDefault = MODEL_DEFAULT_BASE_RATE_PCT[currentModel] ?: 28.0
        val nextDefault = MODEL_DEFAULT_BASE_RATE_PCT[nextModel] ?: 28.0
        return if (abs(currentBaseRatePct - curDefault) < 0.05) nextDefault else currentBaseRatePct
    }

    /** 单条 8 邻域同花系配对边：`recipeKind` 0=无效配对（稀释抽签概率）, 1=目标新色, 2=副产物新色。 */
    data class EmpiricalNeighborEdge(
        val partnerIdx: Int,
        val recipeKind: Int,
        val targetIdx: Int,
        val resultQuality: Int,
    )

    data class EmpiricalPlantInput(
        val orthoSlots: IntArray,
        val diagSlots: IntArray,
        val plantQuality: Int,
        val neighbors: List<EmpiricalNeighborEdge>,
    )

    data class EmpiricalYieldDistributionResult(
        val effectiveTargetAttempts: Double,
        val expectedTargetYield: Double,
        val expectedByproductYield: Double,
        val expectedCloneYield: Double,
        val expectedTotalOffspring: Double,
        val atLeastOneProb: Double,
        val maxPossibleYield: Int,
        val estimationMethod: YieldEstimationMethod,
        val sampleCount: Int? = null,
        val pmf: DoubleArray,
        val perTargetExpected: DoubleArray,
        val byQuality: List<QualityYieldBreakdown>,
    )

    /** 确定性 xorshift32 伪随机数生成器 */
    internal class SeededRng(seed: Int) {
        private var state: Int = if (seed != 0) seed else 0x6d2b79f5
        fun nextDouble(): Double {
            var x = state
            x = x xor (x shl 13)
            x = x xor (x ushr 17)
            x = x xor (x shl 5)
            state = x
            return (x.toLong() and 0xffffffffL).toDouble() / 4294967296.0
        }
    }

    private fun trimTrailingZeros(arr: DoubleArray): DoubleArray {
        var end = arr.size - 1
        while (end > 0 && arr[end] <= 1e-15) end--
        return arr.copyOf(end + 1)
    }

    private fun convolveBernoulli(pmf: DoubleArray, p: Double): DoubleArray {
        if (p <= 0.0) return pmf
        val q = 1.0 - p
        val out = DoubleArray(pmf.size + 1)
        for (k in pmf.indices) {
            val v = pmf[k]
            if (v == 0.0) continue
            out[k] += v * q
            out[k + 1] += v * p
        }
        return out
    }

    private fun convolveQualityJoint(
        pmf: DoubleArray,
        targetMass: DoubleArray,
        pTotal: Double,
        pTarget: Double,
    ): Pair<DoubleArray, DoubleArray> {
        if (pTotal <= 0.0) return pmf to targetMass
        val pZero = (1.0 - pTotal).coerceAtLeast(0.0)
        val nextPmf = DoubleArray(pmf.size + 1)
        val nextMass = DoubleArray(pmf.size + 1)
        for (n in pmf.indices) {
            val pv = pmf[n]
            val mv = targetMass[n]
            if (pv != 0.0) {
                nextPmf[n] += pv * pZero
                nextPmf[n + 1] += pv * pTotal
                nextMass[n + 1] += pv * pTarget
            }
            if (mv != 0.0) {
                nextMass[n] += mv * pZero
                nextMass[n + 1] += mv * pTotal
            }
        }
        return nextPmf to nextMass
    }

    private data class IsolatedActivePair(
        val u: Int,
        val v: Int,
        val edge: EmpiricalNeighborEdge,
    )

    private fun trySolveExactIsolatedPairs(
        plants: List<EmpiricalPlantInput>,
        targetCount: Int,
        pSpawn: Double,
        qNew: Double,
        targetGradesPresent: BooleanArray,
    ): EmpiricalYieldDistributionResult? {
        if (plants.any { it.neighbors.size > 1 }) return null

        val activePairs = ArrayList<IsolatedActivePair>()
        val usedSlots = HashSet<Int>()

        for (u in plants.indices) {
            val pU = plants[u]
            val edge = pU.neighbors.firstOrNull() ?: continue
            val v = edge.partnerIdx
            if (u >= v) continue
            val pV = plants[v]

            val slotsU = if (pU.orthoSlots.isNotEmpty()) pU.orthoSlots else pU.diagSlots
            val slotsV = if (pV.orthoSlots.isNotEmpty()) pV.orthoSlots else pV.diagSlots
            if (slotsU.isEmpty() && slotsV.isEmpty()) continue
            if (edge.recipeKind == 0) continue

            // 不同活跃孤立对之间若共享潜在出苗空位，可能产生槽位争抢，需回退至顺序蒙特卡洛。
            val pairSlots = HashSet<Int>(slotsU.size + slotsV.size)
            for (s in slotsU) pairSlots.add(s)
            for (s in slotsV) pairSlots.add(s)
            for (s in pairSlots) {
                if (!usedSlots.add(s)) return null
            }

            activePairs.add(IsolatedActivePair(u, v, edge))
        }

        val pNew = pSpawn * qNew
        val pCloneHalf = pSpawn * (1.0 - qNew) * 0.5

        var targetPmf = doubleArrayOf(1.0)
        val perTargetExpected = DoubleArray(targetCount)
        var effectiveTargetAttempts = 0.0
        var expectedTargetYield = 0.0
        var expectedByproductYield = 0.0
        var expectedCloneYield = 0.0
        var expectedTotalOffspring = 0.0

        val qPmf = Array(4) { doubleArrayOf(1.0) }
        val qMass = Array(4) { doubleArrayOf(0.0) }
        val qTargetExp = DoubleArray(4)
        val qByprodExp = DoubleArray(4)
        val qCloneExp = DoubleArray(4)

        for (pair in activePairs) {
            val e = pair.edge
            val qU = plants[pair.u].plantQuality.coerceIn(0, 3)
            val qV = plants[pair.v].plantQuality.coerceIn(0, 3)
            val qRes = e.resultQuality.coerceIn(0, 3)

            expectedTotalOffspring += pSpawn
            expectedCloneYield += pSpawn * (1.0 - qNew)
            if (e.recipeKind == 1) {
                effectiveTargetAttempts += 1.0
                expectedTargetYield += pNew
                targetPmf = convolveBernoulli(targetPmf, pNew)
                if (e.targetIdx in 0 until targetCount) {
                    perTargetExpected[e.targetIdx] += pNew
                }
                qTargetExp[qRes] += pNew
            } else if (e.recipeKind == 2) {
                expectedByproductYield += pNew
                qByprodExp[qRes] += pNew
            }
            qCloneExp[qU] += pCloneHalf
            qCloneExp[qV] += pCloneHalf

            for (q in 0 until 4) {
                val pT = if (e.recipeKind == 1 && qRes == q) pNew else 0.0
                val pOther = (if (e.recipeKind == 2 && qRes == q) pNew else 0.0) +
                    (if (qU == q) pCloneHalf else 0.0) +
                    (if (qV == q) pCloneHalf else 0.0)
                val pTot = pT + pOther
                if (pTot > 0.0) {
                    val (nextP, nextM) = convolveQualityJoint(qPmf[q], qMass[q], pTot, pT)
                    qPmf[q] = nextP
                    qMass[q] = nextM
                }
            }
        }

        val trimmedPmf = trimTrailingZeros(targetPmf)
        val atLeastOne = (1.0 - trimmedPmf.getOrElse(0) { 1.0 }).coerceIn(0.0, 1.0)
        val byQuality = List(4) { q ->
            val pTrim = trimTrailingZeros(qPmf[q])
            val mTrim = qMass[q].copyOf(pTrim.size)
            QualityYieldBreakdown(
                qualityIndex = q,
                gradeKey = QUALITY_GRADE_NAMES[q],
                hasTargetGrade = targetGradesPresent[q],
                expectedTarget = qTargetExp[q],
                expectedByproduct = qByprodExp[q],
                expectedClone = qCloneExp[q],
                expectedTotal = qTargetExp[q] + qByprodExp[q] + qCloneExp[q],
                pmfTotal = pTrim,
                targetMassByTotal = mTrim,
            )
        }

        return EmpiricalYieldDistributionResult(
            effectiveTargetAttempts = effectiveTargetAttempts,
            expectedTargetYield = expectedTargetYield,
            expectedByproductYield = expectedByproductYield,
            expectedCloneYield = expectedCloneYield,
            expectedTotalOffspring = expectedTotalOffspring,
            atLeastOneProb = atLeastOne,
            maxPossibleYield = max(0, trimmedPmf.size - 1),
            estimationMethod = YieldEstimationMethod.EXACT,
            sampleCount = null,
            pmf = trimmedPmf,
            perTargetExpected = perTargetExpected,
            byQuality = byQuality,
        )
    }

    /**
     * 计算实证 M3/M1 模型下的次日目标产量分布、亲本克隆量与 4 档共享品质联合分布。
     */
    fun computeEmpiricalYieldDistribution(
        plants: List<EmpiricalPlantInput>,
        totalSlots: Int,
        targetCount: Int,
        effectiveRate: Double,
        breedingModel: BreedingModel = DEFAULT_BREEDING_MODEL,
        newColorShare: Double = EMPIRICAL_NEW_COLOR_SHARE,
        seed: Int = DEFAULT_YIELD_SEED,
        sampleCount: Int = DEFAULT_YIELD_SAMPLE_COUNT,
        targetGradesPresent: BooleanArray = BooleanArray(4),
    ): EmpiricalYieldDistributionResult {
        val pSpawn = effectiveRate.coerceIn(0.0, 1.0)
        val qNew = newColorShare.coerceIn(0.0, 1.0)
        val m = plants.size

        if (m == 0 || totalSlots <= 0 || pSpawn <= 0.0) {
            return EmpiricalYieldDistributionResult(
                effectiveTargetAttempts = 0.0,
                expectedTargetYield = 0.0,
                expectedByproductYield = 0.0,
                expectedCloneYield = 0.0,
                expectedTotalOffspring = 0.0,
                atLeastOneProb = 0.0,
                maxPossibleYield = 0,
                estimationMethod = YieldEstimationMethod.EXACT,
                sampleCount = null,
                pmf = doubleArrayOf(1.0),
                perTargetExpected = DoubleArray(targetCount),
                byQuality = List(4) { q ->
                    QualityYieldBreakdown(
                        qualityIndex = q,
                        gradeKey = QUALITY_GRADE_NAMES[q],
                        hasTargetGrade = targetGradesPresent.getOrElse(q) { false },
                        expectedTarget = 0.0,
                        expectedByproduct = 0.0,
                        expectedClone = 0.0,
                        expectedTotal = 0.0,
                        pmfTotal = doubleArrayOf(1.0),
                        targetMassByTotal = doubleArrayOf(0.0),
                    )
                },
            )
        }

        val exact = trySolveExactIsolatedPairs(plants, targetCount, pSpawn, qNew, targetGradesPresent)
        if (exact != null) return exact

        val samples = sampleCount.coerceIn(256, 65536)
        val isM1 = breedingModel == BreedingModel.M1
        val rng = SeededRng(seed)

        val order = IntArray(m) { it }
        val locked = BooleanArray(m)
        val slotOccupied = BooleanArray(totalSlots)
        val availSlots = IntArray(4)
        val availEdgeIdx = IntArray(8)

        val maxPossible = min(m / 2, totalSlots).coerceAtLeast(1)
        val targetHist = IntArray(maxPossible + 1)
        val perTargetSum = LongArray(targetCount)
        val qTotHist = Array(4) { IntArray(maxPossible + 1) }
        val qTgtMassSum = Array(4) { LongArray(maxPossible + 1) }
        val qTargetSum = LongArray(4)
        val qByprodSum = LongArray(4)
        val qCloneSum = LongArray(4)

        var sumTargetAttempts = 0L
        var sumTarget = 0L
        var sumByproduct = 0L
        var sumClone = 0L
        var sumTotal = 0L

        val trialQTot = IntArray(4)
        val trialQTgt = IntArray(4)

        for (trial in 0 until samples) {
            locked.fill(false)
            slotOccupied.fill(false)
            trialQTot.fill(0)
            trialQTgt.fill(0)
            var trialTarget = 0

            // Fisher-Yates shuffle
            for (i in m - 1 downTo 1) {
                val j = (rng.nextDouble() * (i + 1)).toInt()
                val tmp = order[i]
                order[i] = order[j]
                order[j] = tmp
            }

            for (oi in 0 until m) {
                val u = order[oi]
                if (locked[u]) continue
                val plantU = plants[u]

                // 正交空位优先；正交全满（含当日先出苗占位）时动态回退斜角空位。
                var slotCnt = 0
                for (s in plantU.orthoSlots) {
                    if (!slotOccupied[s]) availSlots[slotCnt++] = s
                }
                if (slotCnt == 0) {
                    for (s in plantU.diagSlots) {
                        if (!slotOccupied[s]) availSlots[slotCnt++] = s
                    }
                }
                // 无可用空位时不锁 u，u 仍可被其他邻株抽中配对。
                if (slotCnt == 0) continue

                val edges = plantU.neighbors
                var edgeCnt = 0
                for (ei in edges.indices) {
                    if (!locked[edges[ei].partnerIdx]) {
                        availEdgeIdx[edgeCnt++] = ei
                    }
                }
                if (edgeCnt == 0) continue

                val chosenEdge = edges[availEdgeIdx[(rng.nextDouble() * edgeCnt).toInt()]]
                val v = chosenEdge.partnerIdx
                val kind = chosenEdge.recipeKind
                if (kind == 0) {
                    locked[u] = true
                    if (isM1) locked[v] = true
                    continue
                }
                if (kind == 1) sumTargetAttempts++

                if (rng.nextDouble() < pSpawn) {
                    locked[u] = true
                    locked[v] = true
                    val pickedSlot = availSlots[(rng.nextDouble() * slotCnt).toInt()]
                    slotOccupied[pickedSlot] = true
                    sumTotal++
                    if (rng.nextDouble() < qNew) {
                        val rq = chosenEdge.resultQuality.coerceIn(0, 3)
                        trialQTot[rq]++
                        if (kind == 1) {
                            trialTarget++
                            sumTarget++
                            trialQTgt[rq]++
                            qTargetSum[rq]++
                            if (chosenEdge.targetIdx in 0 until targetCount) {
                                perTargetSum[chosenEdge.targetIdx]++
                            }
                        } else {
                            sumByproduct++
                            qByprodSum[rq]++
                        }
                    } else {
                        val cq = (if (rng.nextDouble() < 0.5) plantU.plantQuality else plants[v].plantQuality).coerceIn(0, 3)
                        trialQTot[cq]++
                        sumClone++
                        qCloneSum[cq]++
                    }
                } else {
                    locked[u] = true
                    if (isM1) locked[v] = true
                }
            }

            targetHist[min(trialTarget, maxPossible)]++
            for (q in 0 until 4) {
                val n = min(trialQTot[q], maxPossible)
                qTotHist[q][n]++
                qTgtMassSum[q][n] += trialQTgt[q].toLong()
            }
        }

        val inv = 1.0 / samples.toDouble()
        val pmf = trimTrailingZeros(DoubleArray(targetHist.size) { targetHist[it] * inv })
        val perTargetExpected = DoubleArray(targetCount) { perTargetSum[it] * inv }
        val atLeastOne = (1.0 - pmf.getOrElse(0) { 1.0 }).coerceIn(0.0, 1.0)
        val byQuality = List(4) { q ->
            val pArr = trimTrailingZeros(DoubleArray(qTotHist[q].size) { qTotHist[q][it] * inv })
            val mArr = DoubleArray(pArr.size) { qTgtMassSum[q][it] * inv }
            val expT = qTargetSum[q] * inv
            val expB = qByprodSum[q] * inv
            val expC = qCloneSum[q] * inv
            QualityYieldBreakdown(
                qualityIndex = q,
                gradeKey = QUALITY_GRADE_NAMES[q],
                hasTargetGrade = targetGradesPresent.getOrElse(q) { false },
                expectedTarget = expT,
                expectedByproduct = expB,
                expectedClone = expC,
                expectedTotal = expT + expB + expC,
                pmfTotal = pArr,
                targetMassByTotal = mArr,
            )
        }

        return EmpiricalYieldDistributionResult(
            effectiveTargetAttempts = sumTargetAttempts * inv,
            expectedTargetYield = sumTarget * inv,
            expectedByproductYield = sumByproduct * inv,
            expectedCloneYield = sumClone * inv,
            expectedTotalOffspring = sumTotal * inv,
            atLeastOneProb = atLeastOne,
            maxPossibleYield = max(0, pmf.size - 1),
            estimationMethod = YieldEstimationMethod.MONTE_CARLO,
            sampleCount = samples,
            pmf = pmf,
            perTargetExpected = perTargetExpected,
            byQuality = byQuality,
        )
    }
}
