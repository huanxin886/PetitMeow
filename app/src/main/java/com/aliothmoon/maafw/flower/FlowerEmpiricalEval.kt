package com.aliothmoon.maafw.flower

import com.aliothmoon.maafw.flower.FlowerHybrid.FastMultiEvalContext
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DC8
import com.aliothmoon.maafw.flower.FlowerHybrid.NEIGHBOR_DR8
import com.aliothmoon.maafw.flower.FlowerHybrid.SPAWN_COUNT
import com.aliothmoon.maafw.flower.FlowerHybrid.preferredSpawnMask
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.ln
import kotlin.math.min

/**
 * PR #1796 `O(N)` 实证 M3/M1 确定性代理评估器（对应上游 `flowerEmpiricalEval.ts`）。
 *
 * 相比旧版逐邻独立空位 DP，该代理模型通过三趟扫描（邻株度与出苗槽 -> 锁定压力 -> 容量缩放与空位碰撞）
 * 精确刻画 M3（发起锁）与 M1（双亲锁）的稀释与竞争效应，用于指导求解器搜索与星形副色分配。
 */
internal object FlowerEmpiricalEval {

    private val INV_DEG = DoubleArray(9) { d -> if (d > 0) 1.0 / d.toDouble() else 0.0 }
    private val INV_SPAWN = DoubleArray(9) { d -> if (d > 0) 1.0 / d.toDouble() else 0.0 }

    // M3 定向权重表：M3_W_DIR[du * 9 + dv] = 1 / (du + 1 + 0.12 * min(du - 1, dv - 1))
    private val M3_W_DIR = DoubleArray(81).apply {
        for (du in 1..8) {
            for (dv in 1..8) {
                this[du * 9 + dv] = 1.0 / (du.toDouble() + 1.0 + 0.12 * min(du - 1, dv - 1).toDouble())
            }
        }
    }

    internal class EmpiricalEvalBuffers(
        rows: Int,
        cols: Int,
        rate: Double,
    ) {
        val padRows: Int = rows + 2
        val padCols: Int = cols + 2
        val padSize: Int = padRows * padCols
        val rate: Double = rate.coerceIn(0.005, 0.95)
        val padded = ByteArray(padSize)
        val cellMask = IntArray(padSize)
        val cellDeg = IntArray(padSize)
        val empLock = DoubleArray(padSize)
        val empScale = DoubleArray(padSize)
        val plantedCells = IntArray(rows * cols)
        val slotMiss = DoubleArray(padSize) { 1.0 }
        val slotTotalW = DoubleArray(padSize)
        val slotTargetW = DoubleArray(padSize)
        val touchedSlots = IntArray(padSize)
    }

    /** 候选阵型优劣比较（对齐 PR #1796 `isBetterScore`：使用 `effectiveAttempts` 替代原始邻接数）。 */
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
        val aAttempts = a.effectiveAttempts ?: a.targetJudgments.toDouble()
        val bAttempts = b.effectiveAttempts ?: b.targetJudgments.toDouble()
        val differentAttempts = abs(aAttempts - bAttempts) > 1e-6

        if (objective == SolveObjective.MAX_EXPECTED) {
            if (differentYield) return a.expectedYield > b.expectedYield
        } else {
            if (differentAttempts) return aAttempts > bAttempts
        }

        if (a.byproductJudgments != b.byproductJudgments) return a.byproductJudgments < b.byproductJudgments
        val ra = a.checksByRank
        val rb = b.checksByRank
        if (ra != null && rb != null && ra.size == rb.size) {
            for (i in ra.size - 1 downTo 1) {
                if (ra[i] != rb[i]) return ra[i] > rb[i]
            }
        }
        if (differentYield) return a.expectedYield > b.expectedYield
        if (differentAttempts) return aAttempts > bAttempts
        if (a.planted != b.planted) return a.planted < b.planted
        if (a.bboxArea != b.bboxArea) return a.bboxArea < b.bboxArea
        if (a.bboxPerim != b.bboxPerim) return a.bboxPerim < b.bboxPerim
        return false
    }

    /** 通用 K 色 `O(N)` 实证代理评估（grid: -1=障碍, 0=空位, 1..K=亲本色索引）。 */
    fun fastEvaluateMultiGrid(
        grid: ByteArray,
        ctx: FastMultiEvalContext,
        checksByRank: IntArray? = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null,
    ): CandidateScore {
        val rows = ctx.rows
        val cols = ctx.cols
        val stride = ctx.stride
        val pairRel = ctx.pairRel
        val pairRanks = ctx.pairRanks
        val buf = ctx.buf
        val padCols = buf.padCols
        val padded = buf.padded
        val cellMask = buf.cellMask
        val cellDeg = buf.cellDeg
        val empLock = buf.empLock
        val empScale = buf.empScale
        val plantedCells = buf.plantedCells

        checksByRank?.fill(0)

        // 填充带 1 格哨兵边框的画布（开放草地=0，封边=-1）
        val borderVal: Byte = if (ctx.openGrass) 0 else -1
        for (c in 0 until padCols) {
            padded[c] = borderVal
            padded[(rows + 1) * padCols + c] = borderVal
        }
        for (r in 0 until rows) {
            val padRow = (r + 1) * padCols
            padded[padRow] = borderVal
            padded[padRow + cols + 1] = borderVal
            System.arraycopy(grid, r * cols, padded, padRow + 1, cols)
        }

        val dOff = intArrayOf(
            -padCols, -1, 1, padCols,
            -padCols - 1, -padCols + 1, padCols - 1, padCols + 1,
        )

        // Pass 1：扫描所有已种花株，统计空位掩码、同花系总邻株度（含无效邻株）与原始判定数
        var planted = 0
        var targetJudgments = 0
        var byproductJudgments = 0
        var minR = rows
        var maxR = -1
        var minC = cols
        var maxC = -1

        for (r in 0 until rows) {
            val padRow = (r + 1) * padCols
            for (c in 0 until cols) {
                val pIdx = padRow + c + 1
                val v = padded[pIdx].toInt()
                if (v <= 0) continue
                plantedCells[planted++] = pIdx
                if (r < minR) minR = r
                if (r > maxR) maxR = r
                if (c < minC) minC = c
                if (c > maxC) maxC = c

                var emptyMask = 0
                var deg = 0
                var cellT = 0
                var cellB = 0
                val vOff = v * stride
                for (di in 0 until 8) {
                    val nv = padded[pIdx + dOff[di]].toInt()
                    if (nv == 0) {
                        emptyMask = emptyMask or (1 shl di)
                    } else if (nv > 0) {
                        deg++
                        val rel = pairRel[vOff + nv].toInt()
                        if (rel == 1) {
                            cellT++
                        } else if (rel == 2) {
                            cellB++
                        }
                    }
                }
                val openMask = preferredSpawnMask(emptyMask)
                cellMask[pIdx] = openMask
                cellDeg[pIdx] = deg
                empLock[pIdx] = 0.0
                if (openMask != 0) {
                    targetJudgments += cellT
                    byproductJudgments += cellB
                    if (checksByRank != null && cellT > 0) {
                        for (di in 0 until 8) {
                            val nv = padded[pIdx + dOff[di]].toInt()
                            if (nv > 0 && pairRel[vOff + nv].toInt() == 1) {
                                checksByRank[pairRanks[vOff + nv]]++
                            }
                        }
                    }
                }
            }
        }

        if (planted == 0) {
            return CandidateScore(
                targetJudgments = 0,
                effectiveAttempts = 0.0,
                checksByRank = checksByRank,
                byproductJudgments = 0,
                expectedYield = 0.0,
                planted = 0,
                bboxArea = 0,
                bboxPerim = 0,
            )
        }

        val isM1 = ctx.breedingModel == BreedingModel.M1

        // Pass 2：累加每株花的锁定压力 empLock
        if (isM1) {
            for (pi in 0 until planted) {
                val u = plantedCells[pi]
                val du = cellDeg[u]
                if (du <= 0) continue
                val unbU = cellMask[u] != 0
                for (di in 0 until 8) {
                    val v = u + dOff[di]
                    if (v <= u || padded[v] <= 0) continue
                    val dv = cellDeg[v]
                    if (dv <= 0) continue
                    val unbV = cellMask[v] != 0
                    if (!unbU && !unbV) continue
                    val w = when {
                        unbU && unbV -> 0.5 * (INV_DEG[du] + INV_DEG[dv])
                        unbU -> INV_DEG[du]
                        else -> INV_DEG[dv]
                    }
                    empLock[u] += w
                    empLock[v] += w
                }
            }
        } else {
            // M3：仅有效配方边 (pairRel != 0) 产生锁定，无效同花系邻株通过增大 du 稀释权重
            for (pi in 0 until planted) {
                val u = plantedCells[pi]
                if (cellMask[u] == 0) continue
                val du = cellDeg[u]
                if (du <= 0) continue
                val uOff = padded[u].toInt() * stride
                for (di in 0 until 8) {
                    val v = u + dOff[di]
                    val nv = padded[v].toInt()
                    if (nv <= 0 || pairRel[uOff + nv].toInt() == 0) continue
                    val dv = cellDeg[v]
                    if (dv <= 0) continue
                    val w = if (cellMask[v] != 0) M3_W_DIR[du * 9 + dv] else INV_DEG[du]
                    empLock[u] += w
                    empLock[v] += w
                }
            }
        }

        // Pass 3：由锁定压力映射容量缩放系数 empScale
        val pSpawn = buf.rate
        val logOneMinusP = ln((1.0 - pSpawn).coerceAtLeast(1e-9))
        for (pi in 0 until planted) {
            val u = plantedCells[pi]
            val load = empLock[u]
            empScale[u] = when {
                load <= 0.0 -> 0.0
                load <= 1.0 -> 1.0
                isM1 -> 1.0 / load
                else -> {
                    val effLoad = 1.0 + 0.88 * (load - 1.0)
                    val cap = 1.0 - exp(logOneMinusP * effLoad)
                    (cap / pSpawn) / load
                }
            }
        }

        // 汇总等效有效配对数并向各可达空位散播命中权重
        val slotMiss = buf.slotMiss
        val slotTotalW = buf.slotTotalW
        val slotTargetW = buf.slotTargetW
        val touchedSlots = buf.touchedSlots
        var touchedCount = 0
        var effectiveAttempts = 0.0
        val qNew = ctx.newColorShare

        for (pi in 0 until planted) {
            val u = plantedCells[pi]
            val maskU = cellMask[u]
            val du = cellDeg[u]
            if (maskU == 0 || du <= 0) continue
            val invSpawn = INV_SPAWN[SPAWN_COUNT[maskU]]
            val scaleU = empScale[u]
            val uOff = padded[u].toInt() * stride

            for (di in 0 until 8) {
                val v = u + dOff[di]
                val nv = padded[v].toInt()
                if (nv <= 0) continue
                val rel = pairRel[uOff + nv].toInt()
                if (rel == 0) continue
                val dv = cellDeg[v]
                if (dv <= 0) continue
                val sMin = min(scaleU, empScale[v])
                val unbV = cellMask[v] != 0
                val effAtt = if (isM1) {
                    val wEdge = if (unbV) 0.5 * (INV_DEG[du] + INV_DEG[dv]) else INV_DEG[du]
                    if (unbV) wEdge * sMin * 0.5 else wEdge * sMin
                } else {
                    (if (unbV) M3_W_DIR[du * 9 + dv] else INV_DEG[du]) * sMin
                }
                if (rel == 1) effectiveAttempts += effAtt

                val slotHit = effAtt * pSpawn * invSpawn
                if (slotHit <= 0.0) continue
                val targetHit = if (rel == 1) slotHit * qNew else 0.0
                val missFactor = 1.0 - min(1.0, slotHit)

                var m = maskU
                while (m != 0) {
                    val sdi = Integer.numberOfTrailingZeros(m)
                    m = m and (m - 1)
                    val sIdx = u + dOff[sdi]
                    if (slotTotalW[sIdx] == 0.0) {
                        touchedSlots[touchedCount++] = sIdx
                    }
                    slotMiss[sIdx] *= missFactor
                    slotTotalW[sIdx] += slotHit
                    slotTargetW[sIdx] += targetHit
                }
            }
        }

        var expectedYield = 0.0
        for (i in 0 until touchedCount) {
            val sIdx = touchedSlots[i]
            val totW = slotTotalW[sIdx]
            val tgtW = slotTargetW[sIdx]
            if (totW > 0.0 && tgtW > 0.0) {
                expectedYield += (1.0 - slotMiss[sIdx]) * (tgtW / totW)
            }
            slotMiss[sIdx] = 1.0
            slotTotalW[sIdx] = 0.0
            slotTargetW[sIdx] = 0.0
        }

        val bboxRows = if (maxR >= minR) maxR - minR + 1 else 0
        val bboxCols = if (maxC >= minC) maxC - minC + 1 else 0

        return CandidateScore(
            targetJudgments = targetJudgments,
            effectiveAttempts = effectiveAttempts,
            checksByRank = checksByRank,
            byproductJudgments = byproductJudgments,
            expectedYield = expectedYield,
            planted = planted,
            bboxArea = bboxRows * bboxCols,
            bboxPerim = bboxRows + bboxCols,
        )
    }

    data class SecondarySpotContribution(
        val cellIdx: Int,
        val effectiveAttempts: Double,
        val yieldContribution: Double,
        val hubChecks: Int,
    )

    /**
     * PR #1796 星形多配方二元骨架副位贡献度排序（用于将高优先级/稀缺副色分配到最优副位）。
     */
    fun computeSecondarySpotContributions(
        binaryGrid: ByteArray,
        ctx: FastMultiEvalContext,
        hubColorIdx: Int = 1,
    ): List<SecondarySpotContribution> {
        val baseScore = fastEvaluateMultiGrid(binaryGrid, ctx)
        val spots = ArrayList<SecondarySpotContribution>()
        val rows = ctx.rows
        val cols = ctx.cols
        val probe = binaryGrid.copyOf()

        for (i in binaryGrid.indices) {
            val v = binaryGrid[i].toInt()
            if (v <= 0 || v == hubColorIdx) continue
            val r = i / cols
            val c = i % cols
            var hubAdj = 0
            for (di in 0 until 8) {
                val nr = r + NEIGHBOR_DR8[di]
                val nc = c + NEIGHBOR_DC8[di]
                if (nr in 0 until rows && nc in 0 until cols && binaryGrid[nr * cols + nc].toInt() == hubColorIdx) {
                    hubAdj++
                }
            }
            probe[i] = 0
            val without = fastEvaluateMultiGrid(probe, ctx)
            probe[i] = v.toByte()
            val effDelta = (baseScore.effectiveAttempts ?: 0.0) - (without.effectiveAttempts ?: 0.0)
            val yieldDelta = baseScore.expectedYield - without.expectedYield
            spots.add(SecondarySpotContribution(i, effDelta, yieldDelta, hubAdj))
        }

        return spots.sortedWith(
            compareByDescending<SecondarySpotContribution> { it.effectiveAttempts }
                .thenByDescending { it.yieldContribution }
                .thenByDescending { it.hubChecks },
        )
    }
}
