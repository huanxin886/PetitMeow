package com.aliothmoon.maafw.flower

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow

import com.aliothmoon.maafw.flower.FlowerYield.ComponentPlant
import com.aliothmoon.maafw.flower.FlowerYield.EXACT_MIXED_STATE_LIMIT
import com.aliothmoon.maafw.flower.FlowerYield.EXACT_PURE_MAX_FRONTIER
import com.aliothmoon.maafw.flower.FlowerYield.EXACT_PURE_WORK_LIMIT
import com.aliothmoon.maafw.flower.FlowerYield.SeededRng
import com.aliothmoon.maafw.flower.FlowerYield.alignPositiveYield
import com.aliothmoon.maafw.flower.FlowerYield.buildBinomialCdf
import com.aliothmoon.maafw.flower.FlowerYield.buildLocalSubsetPmf
import com.aliothmoon.maafw.flower.FlowerYield.buildRareEventFallbackPmf
import com.aliothmoon.maafw.flower.FlowerYield.normalizePmf
import com.aliothmoon.maafw.flower.FlowerYield.sampleBinomial
import com.aliothmoon.maafw.flower.FlowerYield.tiltPmfToMean

/** 连通分量前沿精确 DP 与确定性蒙特卡洛产量求解器（由 [FlowerYield] 调度）。 */
internal object FlowerYieldSolvers {
    private fun orderPlantsForFrontier(plants: List<ComponentPlant>, slotCount: Int): List<ComponentPlant> {
        val n = plants.size
        if (n <= 2) return plants
        val remDegree = IntArray(slotCount)
        for (p in plants) for (s in p.localSlots) remDegree[s]++
        val used = BooleanArray(n)
        val active = BooleanArray(slotCount)
        var activeCount = 0
        val ordered = ArrayList<ComponentPlant>(n)

        repeat(n) {
            var bestIdx = -1
            var bestPeak = Int.MAX_VALUE
            var bestNext = Int.MAX_VALUE
            var bestNew = Int.MAX_VALUE
            for (i in 0 until n) {
                if (used[i]) continue
                val p = plants[i]
                var added = 0
                var retired = 0
                for (s in p.localSlots) {
                    if (!active[s]) added++
                    if (remDegree[s] == 1) retired++
                }
                val peak = activeCount + added
                val next = peak - retired
                if (peak < bestPeak ||
                    (peak == bestPeak && (next < bestNext || (next == bestNext && added < bestNew)))
                ) {
                    bestPeak = peak
                    bestNext = next
                    bestNew = added
                    bestIdx = i
                }
            }
            used[bestIdx] = true
            val chosen = plants[bestIdx]
            ordered.add(chosen)
            for (s in chosen.localSlots) {
                if (!active[s]) {
                    active[s] = true
                    activeCount++
                }
                remDegree[s]--
                if (remDegree[s] == 0 && active[s]) {
                    active[s] = false
                    activeCount--
                }
            }
        }
        return ordered
    }

    internal fun solvePureComponentExact(
        plants: List<ComponentPlant>,
        slotCount: Int,
        maxYield: Int,
        p: Double,
    ): DoubleArray? {
        val ordered = orderPlantsForFrontier(plants, slotCount)
        val lastUse = IntArray(slotCount) { -1 }
        for (i in ordered.indices) {
            for (s in ordered[i].localSlots) lastUse[s] = i
        }

        var simFrontier = ArrayList<Int>()
        var simFinalized = 0
        var estWork = 0L
        for (i in ordered.indices) {
            val plant = ordered[i]
            val expanded = ArrayList(simFrontier)
            for (s in plant.localSlots) {
                if (s !in expanded) expanded.add(s)
            }
            if (expanded.size > EXACT_PURE_MAX_FRONTIER) return null
            val statesBefore = (1L shl simFrontier.size) * (min(simFinalized, maxYield) + 1)
            estWork += statesBefore * (1L shl plant.localSlots.size)
            if (estWork > EXACT_PURE_WORK_LIMIT) return null
            val nextFrontier = ArrayList<Int>()
            for (s in expanded) {
                if (lastUse[s] > i) nextFrontier.add(s) else simFinalized++
            }
            simFrontier = nextFrontier
        }

        var frontier = ArrayList<Int>()
        var curMaxK = 0
        var dp = doubleArrayOf(1.0)

        for (i in ordered.indices) {
            val plant = ordered[i]
            val expanded = ArrayList(frontier)
            val plantBitInExpanded = IntArray(plant.localSlots.size)
            for (b in plant.localSlots.indices) {
                val s = plant.localSlots[b]
                var pos = expanded.indexOf(s)
                if (pos == -1) {
                    pos = expanded.size
                    expanded.add(s)
                }
                plantBitInExpanded[b] = 1 shl pos
            }

            val localSize = 1 shl plant.localSlots.size
            val localPmf = buildLocalSubsetPmf(plant.degree, plant.targetChecks, p)
            val localToExpanded = IntArray(localSize)
            for (sm in 1 until localSize) {
                var em = 0
                for (b in plant.localSlots.indices) {
                    if ((sm and (1 shl b)) != 0) em = em or plantBitInExpanded[b]
                }
                localToExpanded[sm] = em
            }

            val nextFrontier = ArrayList<Int>()
            val keepBits = ArrayList<Int>()
            var retireMask = 0
            var retiringCount = 0
            for (pos in expanded.indices) {
                val s = expanded[pos]
                if (lastUse[s] > i) {
                    keepBits.add(pos)
                    nextFrontier.add(s)
                } else {
                    retireMask = retireMask or (1 shl pos)
                    retiringCount++
                }
            }

            val expSize = 1 shl expanded.size
            val compressMask = IntArray(expSize)
            val gainedCount = IntArray(expSize)
            for (em in 0 until expSize) {
                gainedCount[em] = Integer.bitCount(em and retireMask)
                var nm = 0
                for (j in keepBits.indices) {
                    if ((em and (1 shl keepBits[j])) != 0) nm = nm or (1 shl j)
                }
                compressMask[em] = nm
            }

            val oldStride = curMaxK + 1
            val nextMaxK = min(maxYield, curMaxK + retiringCount)
            val nextStride = nextMaxK + 1
            val nextDp = DoubleArray((1 shl nextFrontier.size) * nextStride)
            val oldMaskCount = 1 shl frontier.size

            for (om in 0 until oldMaskCount) {
                val baseOff = om * oldStride
                for (k in 0..curMaxK) {
                    val prob = dp[baseOff + k]
                    if (prob == 0.0) continue
                    for (sm in 0 until localSize) {
                        val lp = localPmf[sm]
                        if (lp == 0.0) continue
                        val em = om or localToExpanded[sm]
                        val nm = compressMask[em]
                        val nk = k + gainedCount[em]
                        nextDp[nm * nextStride + nk] += prob * lp
                    }
                }
            }

            frontier = nextFrontier
            curMaxK = nextMaxK
            dp = nextDp
        }

        val out = DoubleArray(maxYield + 1)
        for (k in 0 until min(out.size, dp.size)) out[k] = dp[k]
        return normalizePmf(out)
    }

    internal fun solveMixedComponentExact(
        plants: List<ComponentPlant>,
        slotCount: Int,
        maxYield: Int,
        p: Double,
    ): DoubleArray? {
        val ordered = orderPlantsForFrontier(plants, slotCount)
        val slotHasByproduct = BooleanArray(slotCount)
        val lastUse = IntArray(slotCount) { -1 }
        for (i in ordered.indices) {
            val plant = ordered[i]
            for (s in plant.localSlots) {
                lastUse[s] = i
                if (plant.byproductChecks > 0) slotHasByproduct[s] = true
            }
        }

        var frontier = ArrayList<Int>()
        var states = HashMap<String, Double>().apply { put("0|", 1.0) }

        fun decodeState(key: String): Pair<Int, IntArray> {
            val sep = key.indexOf('|')
            val k = key.substring(0, sep).toInt()
            val rest = key.substring(sep + 1)
            val vals = if (rest.isEmpty()) IntArray(0) else rest.split(',').map { it.toInt() }.toIntArray()
            return k to vals
        }

        fun encodeState(k: Int, vals: IntArray): String =
            if (vals.isEmpty()) "$k|" else "$k|${vals.joinToString(",")}"

        for (i in ordered.indices) {
            val plant = ordered[i]
            val expanded = ArrayList(frontier)
            val slotPosInExpanded = IntArray(plant.localSlots.size)
            for (j in plant.localSlots.indices) {
                val s = plant.localSlots[j]
                var pos = expanded.indexOf(s)
                if (pos == -1) {
                    pos = expanded.size
                    expanded.add(s)
                }
                slotPosInExpanded[j] = pos
            }

            val oldLen = frontier.size
            val addedSlots = expanded.size - oldLen
            if (addedSlots > 0) {
                val expandedStates = HashMap<String, Double>(states.size * 2)
                val suffix = List(addedSlots) { "0" }.joinToString(",")
                for ((key, prob) in states) {
                    val nextKey = if (oldLen == 0) "$key$suffix" else "$key,$suffix"
                    expandedStates[nextKey] = prob
                }
                states = expandedStates
            }

            val hitProb = p / plant.degree
            val unmodeledSlots = plant.degree - plant.localSlots.size
            val stayProb = 1.0 - p + unmodeledSlots * hitProb

            repeat(plant.targetChecks) {
                val nextStates = HashMap<String, Double>(states.size * 2)
                for ((key, prob) in states) {
                    if (prob == 0.0) continue
                    if (stayProb > 0.0) nextStates[key] = (nextStates[key] ?: 0.0) + prob * stayProb
                    if (hitProb > 0.0) {
                        val (k, vals) = decodeState(key)
                        for (j in plant.localSlots.indices) {
                            val s = plant.localSlots[j]
                            val pos = slotPosInExpanded[j]
                            val prevVal = vals[pos]
                            vals[pos] = if (slotHasByproduct[s]) prevVal + 256 else 1
                            val nk = encodeState(k, vals)
                            nextStates[nk] = (nextStates[nk] ?: 0.0) + prob * hitProb
                            vals[pos] = prevVal
                        }
                    }
                }
                if (nextStates.size > EXACT_MIXED_STATE_LIMIT) return null
                states = nextStates
            }

            repeat(plant.byproductChecks) {
                val nextStates = HashMap<String, Double>(states.size * 2)
                for ((key, prob) in states) {
                    if (prob == 0.0) continue
                    if (stayProb > 0.0) nextStates[key] = (nextStates[key] ?: 0.0) + prob * stayProb
                    if (hitProb > 0.0) {
                        val (k, vals) = decodeState(key)
                        for (j in plant.localSlots.indices) {
                            val pos = slotPosInExpanded[j]
                            val prevVal = vals[pos]
                            vals[pos] = prevVal + 1
                            val nk = encodeState(k, vals)
                            nextStates[nk] = (nextStates[nk] ?: 0.0) + prob * hitProb
                            vals[pos] = prevVal
                        }
                    }
                }
                if (nextStates.size > EXACT_MIXED_STATE_LIMIT) return null
                states = nextStates
            }

            val nextFrontier = ArrayList<Int>()
            val keepPos = ArrayList<Int>()
            val retirePos = ArrayList<Int>()
            for (pos in expanded.indices) {
                if (lastUse[expanded[pos]] > i) {
                    nextFrontier.add(expanded[pos])
                    keepPos.add(pos)
                } else {
                    retirePos.add(pos)
                }
            }

            if (retirePos.isNotEmpty()) {
                val retiredStates = HashMap<String, Double>(states.size)
                for ((key, prob) in states) {
                    if (prob == 0.0) continue
                    val (k, vals) = decodeState(key)
                    val keptVals = IntArray(keepPos.size) { vals[keepPos[it]] }
                    var deltaProbs = doubleArrayOf(1.0)
                    for (pos in retirePos) {
                        val s = expanded[pos]
                        val v = vals[pos]
                        val winProb = if (!slotHasByproduct[s]) {
                            if (v > 0) 1.0 else 0.0
                        } else {
                            val kT = v ushr 8
                            val kB = v and 0xff
                            if (kT > 0) (if (kB == 0) 1.0 else kT.toDouble() / (kT + kB)) else 0.0
                        }
                        if (winProb == 0.0) continue
                        val nextDelta = DoubleArray(deltaProbs.size + 1)
                        val loseProb = 1.0 - winProb
                        for (d in deltaProbs.indices) {
                            nextDelta[d] += deltaProbs[d] * loseProb
                            nextDelta[d + 1] += deltaProbs[d] * winProb
                        }
                        deltaProbs = nextDelta
                    }
                    for (d in deltaProbs.indices) {
                        val dpVal = deltaProbs[d]
                        if (dpVal == 0.0) continue
                        val nk = encodeState(k + d, keptVals)
                        retiredStates[nk] = (retiredStates[nk] ?: 0.0) + prob * dpVal
                    }
                }
                states = retiredStates
            }
            frontier = nextFrontier
        }

        val out = DoubleArray(maxYield + 1)
        for ((key, prob) in states) {
            val (k, _) = decodeState(key)
            if (k in 0..maxYield) out[k] += prob
        }
        return normalizePmf(out)
    }

    internal fun solveComponentMonteCarlo(
        plants: List<ComponentPlant>,
        slotCount: Int,
        maxYield: Int,
        p: Double,
        exactMean: Double,
        sampleCount: Int,
        seed: Int,
    ): DoubleArray {
        val hasByproduct = plants.any { it.byproductChecks > 0 }
        if (exactMean * sampleCount < 25.0) {
            buildRareEventFallbackPmf(plants, maxYield, p, exactMean, hasByproduct)?.let { return it }
        }

        val rng = SeededRng(seed)
        val cdfCache = HashMap<Int, DoubleArray>()
        fun getCdf(n: Int): DoubleArray = cdfCache.getOrPut(n) { buildBinomialCdf(n, p) }

        val slotsList = Array(plants.size) { i ->
            val pl = plants[i]
            IntArray(pl.degree) { j -> if (j < pl.localSlots.size) pl.localSlots[j] else -1 }
        }
        val targetCdfs = Array(plants.size) { i ->
            val n = plants[i].targetChecks
            if (n > 0) getCdf(n) else null
        }
        val byproductCdfs = Array(plants.size) { i ->
            val n = plants[i].byproductChecks
            if (n > 0) getCdf(n) else null
        }

        val slotT = IntArray(slotCount)
        val slotB = IntArray(slotCount)
        val touched = IntArray(slotCount)
        val counts = DoubleArray(maxYield + 1)

        repeat(sampleCount) {
            var touchedLen = 0
            for (i in plants.indices) {
                val slots = slotsList[i]
                val deg = slots.size
                val tCdf = targetCdfs[i]
                if (tCdf != null) {
                    val hits = sampleBinomial(tCdf, rng.nextDouble())
                    repeat(hits) {
                        val s = slots[(rng.nextDouble() * deg).toInt().coerceAtMost(deg - 1)]
                        if (s >= 0) {
                            if (slotT[s] == 0 && slotB[s] == 0) touched[touchedLen++] = s
                            slotT[s]++
                        }
                    }
                }
                val bCdf = byproductCdfs[i]
                if (bCdf != null) {
                    val hits = sampleBinomial(bCdf, rng.nextDouble())
                    repeat(hits) {
                        val s = slots[(rng.nextDouble() * deg).toInt().coerceAtMost(deg - 1)]
                        if (s >= 0) {
                            if (slotT[s] == 0 && slotB[s] == 0) touched[touchedLen++] = s
                            slotB[s]++
                        }
                    }
                }
            }
            var yieldCount = 0
            for (t in 0 until touchedLen) {
                val s = touched[t]
                val kt = slotT[s]
                val kb = slotB[s]
                if (kt > 0 && (kb == 0 || rng.nextDouble() * (kt + kb) < kt)) {
                    yieldCount++
                }
                slotT[s] = 0
                slotB[s] = 0
            }
            counts[min(maxYield, yieldCount)] += 1.0
        }

        for (k in 0..maxYield) counts[k] /= sampleCount.toDouble()
        if (!hasByproduct) {
            var exactP0 = 1.0
            for (i in plants.indices) {
                val pl = plants[i]
                if (pl.targetChecks <= 0) continue
                val slots = slotsList[i]
                val deg = slots.size
                if (deg <= 0) continue
                var inComp = 0
                for (s in slots) if (s >= 0) inComp++
                val hitProb = (p * inComp.toDouble() / deg.toDouble()).coerceIn(0.0, 1.0)
                exactP0 *= (1.0 - hitProb).pow(pl.targetChecks)
            }
            return alignPositiveYield(counts, exactP0, exactMean)
        }
        return tiltPmfToMean(counts, exactMean)
    }
}
