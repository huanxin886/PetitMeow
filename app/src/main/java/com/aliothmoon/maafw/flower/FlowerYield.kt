package com.aliothmoon.maafw.flower

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow

/**
 * 花卉杂交次日目标产量概率分布引擎（保留同一次判定的互斥关系，对应上游 `flowerYield.ts` / #1081）。
 *
 * 1. 按空位解析计算每个空位与每个目标花色的精确期望产出；
 * 2. 将（相关花株、目标可达空位）二分图拆分为连通分量；
 * 3. 对每个分量优先执行精确前沿 DP（纯目标位掩码 / 含副产物计数）；超出预算时回退至固定种子
 *    xorshift32 确定性蒙特卡洛抽样，并用对数空间指数倾斜对齐精确均值。
 */
object FlowerYield {

    const val DEFAULT_YIELD_SEED: Int = 0x517cc1b7
    const val DEFAULT_YIELD_SAMPLE_COUNT: Int = 4096

    internal const val EXACT_PURE_MAX_FRONTIER = 11
    internal const val EXACT_PURE_WORK_LIMIT = 400_000
    internal const val EXACT_MIXED_STATE_LIMIT = 4096

    data class YieldTargetCheck(val targetIdx: Int, val count: Int)

    data class YieldPlantInput(
        val slots: IntArray,
        val targetChecks: List<YieldTargetCheck>,
        val totalTargetChecks: Int,
        val byproductChecks: Int,
    )

    data class YieldDistributionResult(
        val expectedTargetYield: Double,
        val atLeastOneProb: Double,
        val maxPossibleYield: Int,
        val activeTargetSpawnSlots: Int,
        val estimationMethod: YieldEstimationMethod,
        val sampleCount: Int? = null,
        val pmf: DoubleArray,
        val perTargetExpected: DoubleArray,
    )

    internal data class ComponentPlant(
        val localSlots: IntArray,
        val degree: Int,
        val targetChecks: Int,
        val byproductChecks: Int,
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

    private fun poissonBinomialByDegree(
        counts: IntArray,
        p: Double,
        scratch: DoubleArray? = null,
    ): Pair<DoubleArray, Int> {
        var total = 0
        for (d in 1..4) total += counts[d]
        val dp = if (scratch != null && scratch.size >= total + 1) scratch else DoubleArray(total + 1)
        dp[0] = 1.0
        var len = 1
        for (d in 1..4) {
            val n = counts[d]
            if (n <= 0) continue
            val q = min(1.0, p / d)
            val oneMinus = 1.0 - q
            repeat(n) {
                dp[len] = dp[len - 1] * q
                for (k in len - 1 downTo 1) {
                    dp[k] = dp[k] * oneMinus + dp[k - 1] * q
                }
                dp[0] *= oneMinus
                len++
            }
        }
        return dp to len
    }

    /**
     * 计算单个出苗空位在按度分组的目标判定次数 `targetByDeg[1..4]` 与总判定次数 `totalByDeg[1..4]`
     * 下的精确目标胜出概率 `E[kT / (kT + kB)]`。
     */
    fun computeExactSlotTargetProb(
        totalByDeg: IntArray,
        targetByDeg: IntArray,
        p: Double,
        dpScratch: DoubleArray? = null,
        reducedScratch: IntArray? = null,
    ): Double {
        var sumTot = 0
        var sumTgt = 0
        for (d in 1..4) {
            sumTot += totalByDeg[d]
            sumTgt += targetByDeg[d]
        }
        if (sumTgt <= 0 || sumTot <= 0 || p <= 0.0) return 0.0

        if (sumTgt == sumTot) {
            var noHit = 1.0
            for (d in 1..4) {
                val n = totalByDeg[d]
                if (n <= 0) continue
                val base = 1.0 - min(1.0, p / d)
                noHit *= when (n) {
                    1 -> base
                    2 -> base * base
                    else -> base.pow(n)
                }
            }
            return (1.0 - noHit).coerceIn(0.0, 1.0)
        }

        val reduced = if (reducedScratch != null && reducedScratch.size >= 5) reducedScratch else IntArray(5)
        var slotProb = 0.0
        for (d in 1..4) {
            val td = targetByDeg[d]
            if (td <= 0) continue
            for (k in 1..4) reduced[k] = totalByDeg[k]
            reduced[d]--
            val (dpOther, len) = poissonBinomialByDegree(reduced, p, dpScratch)
            var invExp = 0.0
            for (k in 0 until len) {
                invExp += dpOther[k] / (k + 1)
            }
            slotProb += td * min(1.0, p / d) * invExp
        }
        return slotProb.coerceIn(0.0, 1.0)
    }

    internal fun buildLocalSubsetPmf(degree: Int, checks: Int, p: Double): DoubleArray {
        val size = 1 shl degree
        var cur = DoubleArray(size)
        var next = DoubleArray(size)
        cur[0] = 1.0
        val stay = 1.0 - p
        val hitEach = p / degree
        repeat(checks) {
            next.fill(0.0)
            for (mask in 0 until size) {
                val prob = cur[mask]
                if (prob == 0.0) continue
                next[mask] += prob * stay
                for (bit in 0 until degree) {
                    next[mask or (1 shl bit)] += prob * hitEach
                }
            }
            val tmp = cur
            cur = next
            next = tmp
        }
        return cur
    }

    internal fun buildBinomialCdf(n: Int, p: Double): DoubleArray {
        val cdf = DoubleArray(n + 1)
        if (n <= 0 || p <= 0.0) {
            cdf.fill(1.0)
            return cdf
        }
        if (p >= 1.0) {
            cdf[n] = 1.0
            return cdf
        }
        val pmf = DoubleArray(n + 1)
        pmf[0] = 1.0
        val oneMinus = 1.0 - p
        for (i in 1..n) {
            for (k in i downTo 1) {
                pmf[k] = pmf[k] * oneMinus + pmf[k - 1] * p
            }
            pmf[0] *= oneMinus
        }
        var acc = 0.0
        for (k in 0..n) {
            acc += pmf[k]
            cdf[k] = if (k == n) 1.0 else min(1.0, acc)
        }
        return cdf
    }

    internal fun sampleBinomial(cdf: DoubleArray, u: Double): Int {
        for (k in 0 until cdf.size - 1) {
            if (u < cdf[k]) return k
        }
        return cdf.size - 1
    }

    private fun convolvePmf(a: DoubleArray, b: DoubleArray): DoubleArray {
        val out = DoubleArray(a.size + b.size - 1)
        for (i in a.indices) {
            val ai = a[i]
            if (ai == 0.0) continue
            for (j in b.indices) {
                val bj = b[j]
                if (bj == 0.0) continue
                out[i + j] += ai * bj
            }
        }
        return out
    }

    internal fun normalizePmf(pmf: DoubleArray): DoubleArray {
        var sum = 0.0
        for (i in pmf.indices) {
            if (pmf[i] < 0.0) pmf[i] = 0.0
            sum += pmf[i]
        }
        if (sum > 0.0 && abs(sum - 1.0) > 1e-15) {
            for (i in pmf.indices) pmf[i] /= sum
        } else if (sum == 0.0 && pmf.isNotEmpty()) {
            pmf[0] = 1.0
        }
        return pmf
    }

    internal fun tiltPmfToMean(pmf: DoubleArray, targetMean: Double): DoubleArray {
        val n = pmf.size
        if (n <= 1) return doubleArrayOf(1.0)
        var minK = -1
        var maxK = -1
        var curMean = 0.0
        for (k in 0 until n) {
            if (pmf[k] > 0.0) {
                if (minK == -1) minK = k
                maxK = k
                curMean += k * pmf[k]
            }
        }
        if (abs(curMean - targetMean) <= 1e-11) return normalizePmf(pmf.copyOf())

        val work = pmf.copyOf()
        if (targetMean <= minK || targetMean >= maxK) {
            val loIdx = floor(targetMean).toInt().coerceIn(0, n - 1)
            val hiIdx = ceil(targetMean).toInt().coerceIn(0, n - 1)
            if (loIdx == hiIdx) {
                val out = DoubleArray(n)
                out[loIdx] = 1.0
                return out
            }
            if (work[loIdx] <= 0.0) work[loIdx] = 1e-6
            if (work[hiIdx] <= 0.0) work[hiIdx] = 1e-6
            minK = if (minK == -1) loIdx else min(minK, loIdx)
            maxK = max(maxK, hiIdx)
        }

        fun evalMean(theta: Double): Double {
            var maxLog = Double.NEGATIVE_INFINITY
            for (k in minK..maxK) {
                if (work[k] <= 0.0) continue
                val v = ln(work[k]) + theta * k
                if (v > maxLog) maxLog = v
            }
            var sumW = 0.0
            var sumKW = 0.0
            for (k in minK..maxK) {
                if (work[k] <= 0.0) continue
                val w = exp(ln(work[k]) + theta * k - maxLog)
                sumW += w
                sumKW += k * w
            }
            return sumKW / sumW
        }

        var lo = -1.0
        var hi = 1.0
        while (evalMean(lo) > targetMean && lo > -60.0) lo *= 2.0
        while (evalMean(hi) < targetMean && hi < 60.0) hi *= 2.0

        repeat(60) {
            val mid = 0.5 * (lo + hi)
            val m = evalMean(mid)
            if (abs(m - targetMean) <= 1e-12) {
                lo = mid
                hi = mid
                return@repeat
            }
            if (m < targetMean) lo = mid else hi = mid
        }

        val theta = 0.5 * (lo + hi)
        var maxLog = Double.NEGATIVE_INFINITY
        for (k in minK..maxK) {
            if (work[k] <= 0.0) continue
            val v = ln(work[k]) + theta * k
            if (v > maxLog) maxLog = v
        }
        val out = DoubleArray(n)
        var sumW = 0.0
        for (k in minK..maxK) {
            if (work[k] <= 0.0) continue
            val w = exp(ln(work[k]) + theta * k - maxLog)
            out[k] = w
            sumW += w
        }
        for (k in minK..maxK) out[k] /= sumW
        return out
    }

    internal fun alignPositiveYield(weights: DoubleArray, p0: Double, mean: Double): DoubleArray {
        val positive = 1.0 - p0
        val out = DoubleArray(weights.size)
        out[0] = p0
        if (positive <= 0.0 || weights.size <= 1) return out
        val tail = weights.copyOfRange(1, weights.size)
        if (tail.none { it > 0.0 }) tail[0] = 1.0
        val conditional = tiltPmfToMean(normalizePmf(tail), max(0.0, mean / positive - 1.0))
        for (i in conditional.indices) out[i + 1] = positive * conditional[i]
        return out
    }

    internal fun buildRareEventFallbackPmf(
        plants: List<ComponentPlant>,
        maxYield: Int,
        p: Double,
        exactMean: Double,
        hasByproduct: Boolean,
    ): DoubleArray? {
        if (hasByproduct || maxYield <= 0) return null
        var totalTargetChecks = 0
        for (pl in plants) totalTargetChecks += pl.targetChecks
        if (totalTargetChecks <= 0) return null
        val p0 = (1.0 - p).pow(totalTargetChecks)
        val pAtLeast1 = (1.0 - p0).coerceIn(0.0, 1.0)
        if (pAtLeast1 <= 0.0) {
            val out = DoubleArray(maxYield + 1)
            out[0] = 1.0
            return out
        }
        val condMean = exactMean / pAtLeast1
        if (condMean > 1.25 || maxYield < 1) return null

        val out = DoubleArray(maxYield + 1)
        out[0] = p0
        if (maxYield == 1 || condMean <= 1.0 + 1e-12) {
            out[1] = pAtLeast1
            out[0] = max(0.0, 1.0 - out[1])
            return normalizePmf(out)
        }
        var lo = 1e-9
        var hi = max(2.0, condMean * 2.0)
        repeat(50) {
            val mid = 0.5 * (lo + hi)
            val valMean = mid / (1.0 - exp(-mid))
            if (valMean < condMean) lo = mid else hi = mid
        }
        val lambda = 0.5 * (lo + hi)
        val condWeights = DoubleArray(maxYield + 1)
        var term = exp(-lambda) * lambda
        var sumCond = 0.0
        for (k in 1..maxYield) {
            condWeights[k] = term
            sumCond += term
            term = (term * lambda) / (k + 1)
            if (term < 1e-15 * sumCond) break
        }
        if (sumCond <= 0.0) {
            out[1] = pAtLeast1
            out[0] = max(0.0, 1.0 - out[1])
            return normalizePmf(out)
        }
        for (k in 1..maxYield) out[k] = pAtLeast1 * (condWeights[k] / sumCond)
        return alignPositiveYield(out, p0, exactMean)
    }

    fun computeMutuallyExclusiveYieldDistribution(
        plants: List<YieldPlantInput>,
        totalSlots: Int,
        targetCount: Int,
        effectiveRate: Double,
        seed: Int = DEFAULT_YIELD_SEED,
        sampleCount: Int = DEFAULT_YIELD_SAMPLE_COUNT,
    ): YieldDistributionResult {
        val p = effectiveRate.coerceIn(0.0, 1.0)
        val perTargetExpected = DoubleArray(targetCount)
        if (plants.isEmpty() || totalSlots <= 0 || p <= 0.0) {
            return YieldDistributionResult(
                expectedTargetYield = 0.0,
                atLeastOneProb = 0.0,
                maxPossibleYield = 0,
                activeTargetSpawnSlots = 0,
                estimationMethod = YieldEstimationMethod.EXACT,
                pmf = doubleArrayOf(1.0),
                perTargetExpected = perTargetExpected,
            )
        }

        val slotTotalByDeg = Array(totalSlots) { IntArray(5) }
        val slotTargetByDeg = Array(totalSlots) { IntArray(5) }
        val slotPerTargetByDeg = Array(totalSlots) { HashMap<Int, IntArray>() }
        val slotHasTarget = BooleanArray(totalSlots)

        for (pl in plants) {
            val d = pl.slots.size
            if (d !in 1..4) continue
            val totalChecks = pl.totalTargetChecks + pl.byproductChecks
            if (totalChecks <= 0) continue
            for (s in pl.slots) {
                slotTotalByDeg[s][d] += totalChecks
                if (pl.totalTargetChecks > 0) {
                    slotHasTarget[s] = true
                    slotTargetByDeg[s][d] += pl.totalTargetChecks
                    val map = slotPerTargetByDeg[s]
                    for (tc in pl.targetChecks) {
                        val arr = map.getOrPut(tc.targetIdx) { IntArray(5) }
                        arr[d] += tc.count
                    }
                }
            }
        }

        val slotExactTargetProb = DoubleArray(totalSlots)
        var activeTargetSpawnSlots = 0
        var expectedTargetYield = 0.0

        for (s in 0 until totalSlots) {
            if (!slotHasTarget[s]) continue
            activeTargetSpawnSlots++
            val tot = slotTotalByDeg[s]
            val tgt = slotTargetByDeg[s]
            val perMap = slotPerTargetByDeg[s]

            var sumTot = 0
            var sumTgt = 0
            for (d in 1..4) {
                sumTot += tot[d]
                sumTgt += tgt[d]
            }

            if (sumTgt == sumTot && perMap.size == 1) {
                var noHit = 1.0
                for (d in 1..4) {
                    if (tot[d] > 0) noHit *= (1.0 - min(1.0, p / d)).pow(tot[d])
                }
                val prob = (1.0 - noHit).coerceIn(0.0, 1.0)
                slotExactTargetProb[s] = prob
                expectedTargetYield += prob
                val onlyIdx = perMap.keys.first()
                perTargetExpected[onlyIdx] += prob
                continue
            }

            val weightByDeg = DoubleArray(5)
            val reduced = IntArray(5)
            val dpScratch = DoubleArray(sumTot + 1)
            for (d in 1..4) {
                if (tgt[d] <= 0) continue
                for (k in 1..4) reduced[k] = tot[k]
                reduced[d]--
                val (dpOther, len) = poissonBinomialByDegree(reduced, p, dpScratch)
                var invExp = 0.0
                for (k in 0 until len) invExp += dpOther[k] / (k + 1)
                weightByDeg[d] = min(1.0, p / d) * invExp
            }

            var slotProb = 0.0
            for ((targetIdx, arr) in perMap) {
                var tExp = 0.0
                for (d in 1..4) {
                    if (arr[d] > 0) tExp += arr[d] * weightByDeg[d]
                }
                perTargetExpected[targetIdx] += tExp
                slotProb += tExp
            }
            slotExactTargetProb[s] = slotProb.coerceIn(0.0, 1.0)
            expectedTargetYield += slotExactTargetProb[s]
        }

        if (activeTargetSpawnSlots == 0) {
            return YieldDistributionResult(
                expectedTargetYield = 0.0,
                atLeastOneProb = 0.0,
                maxPossibleYield = 0,
                activeTargetSpawnSlots = 0,
                estimationMethod = YieldEstimationMethod.EXACT,
                pmf = doubleArrayOf(1.0),
                perTargetExpected = perTargetExpected,
            )
        }

        val targetSlotToDense = IntArray(totalSlots) { -1 }
        val denseToOrigSlot = ArrayList<Int>(activeTargetSpawnSlots)
        for (s in 0 until totalSlots) {
            if (slotHasTarget[s]) {
                targetSlotToDense[s] = denseToOrigSlot.size
                denseToOrigSlot.add(s)
            }
        }

        data class RelPlant(
            val denseSlots: IntArray,
            val degree: Int,
            val targetChecks: Int,
            val byproductChecks: Int,
        )

        val relevantPlants = ArrayList<RelPlant>()
        val slotToPlants = Array(denseToOrigSlot.size) { ArrayList<Int>() }
        for (pl in plants) {
            val dsList = ArrayList<Int>(pl.slots.size)
            for (s in pl.slots) {
                val mapped = targetSlotToDense[s]
                if (mapped != -1) dsList.add(mapped)
            }
            if (dsList.isEmpty()) continue
            val pIdx = relevantPlants.size
            val dsArr = dsList.toIntArray()
            relevantPlants.add(RelPlant(dsArr, pl.slots.size, pl.totalTargetChecks, pl.byproductChecks))
            for (ds in dsArr) slotToPlants[ds].add(pIdx)
        }

        val visitedPlant = BooleanArray(relevantPlants.size)
        val visitedSlot = BooleanArray(denseToOrigSlot.size)
        val clampedSamples = sampleCount.coerceIn(256, 65536)

        var totalPmf = doubleArrayOf(1.0)
        var usedMonteCarlo = false
        var compIndex = 0

        for (startSlot in denseToOrigSlot.indices) {
            if (visitedSlot[startSlot]) continue
            val compDenseSlots = ArrayList<Int>()
            val compPlantIds = ArrayList<Int>()
            val queue = ArrayDeque<Int>()
            queue.addLast(startSlot)
            visitedSlot[startSlot] = true

            while (queue.isNotEmpty()) {
                val ds = queue.removeLast()
                compDenseSlots.add(ds)
                for (pIdx in slotToPlants[ds]) {
                    if (visitedPlant[pIdx]) continue
                    visitedPlant[pIdx] = true
                    compPlantIds.add(pIdx)
                    for (ns in relevantPlants[pIdx].denseSlots) {
                        if (!visitedSlot[ns]) {
                            visitedSlot[ns] = true
                            queue.addLast(ns)
                        }
                    }
                }
            }

            val denseToLocal = HashMap<Int, Int>(compDenseSlots.size * 2)
            var compExactMean = 0.0
            for (i in compDenseSlots.indices) {
                val ds = compDenseSlots[i]
                denseToLocal[ds] = i
                compExactMean += slotExactTargetProb[denseToOrigSlot[ds]]
            }

            var compTargetChecks = 0
            var compByproductChecks = 0
            val compPlants = compPlantIds.map { pIdx ->
                val rp = relevantPlants[pIdx]
                compTargetChecks += rp.targetChecks
                compByproductChecks += rp.byproductChecks
                ComponentPlant(
                    localSlots = IntArray(rp.denseSlots.size) { denseToLocal[rp.denseSlots[it]]!! },
                    degree = rp.degree,
                    targetChecks = rp.targetChecks,
                    byproductChecks = rp.byproductChecks,
                )
            }

            val compMaxYield = min(compTargetChecks, compDenseSlots.size)
            var compPmf = if (compByproductChecks == 0) {
                FlowerYieldSolvers.solvePureComponentExact(compPlants, compDenseSlots.size, compMaxYield, p)
            } else {
                FlowerYieldSolvers.solveMixedComponentExact(compPlants, compDenseSlots.size, compMaxYield, p)
            }

            if (compPmf == null) {
                usedMonteCarlo = true
                val compSeed = seed xor ((compIndex + 1) * 0x9e3779b1.toInt())
                compPmf = FlowerYieldSolvers.solveComponentMonteCarlo(
                    plants = compPlants,
                    slotCount = compDenseSlots.size,
                    maxYield = compMaxYield,
                    p = p,
                    exactMean = compExactMean,
                    sampleCount = clampedSamples,
                    seed = compSeed,
                )
            }

            totalPmf = convolvePmf(totalPmf, compPmf)
            compIndex++
        }

        totalPmf = normalizePmf(totalPmf)
        val maxPossibleYield = totalPmf.size - 1
        val atLeastOneProb = if (totalPmf.size > 1) (1.0 - totalPmf[0]).coerceIn(0.0, 1.0) else 0.0

        return YieldDistributionResult(
            expectedTargetYield = expectedTargetYield,
            atLeastOneProb = atLeastOneProb,
            maxPossibleYield = maxPossibleYield,
            activeTargetSpawnSlots = activeTargetSpawnSlots,
            estimationMethod = if (usedMonteCarlo) YieldEstimationMethod.MONTE_CARLO else YieldEstimationMethod.EXACT,
            sampleCount = if (usedMonteCarlo) clampedSamples else null,
            pmf = totalPmf,
            perTargetExpected = perTargetExpected,
        )
    }
}
