package com.aliothmoon.maafw.flower

import com.aliothmoon.maafw.flower.FlowerHybrid.EXPANDED_SEARCH_SIDE
import com.aliothmoon.maafw.flower.FlowerHybrid.FastMultiEvalContext
import com.aliothmoon.maafw.flower.FlowerHybrid.MULTI_SEARCH_SIDE
import com.aliothmoon.maafw.flower.FlowerHybrid.createFastMultiEvalContext
import com.aliothmoon.maafw.flower.FlowerHybrid.customSide
import com.aliothmoon.maafw.flower.FlowerHybrid.fastEvaluateMultiGrid
import com.aliothmoon.maafw.flower.FlowerHybrid.flowerBudget
import com.aliothmoon.maafw.flower.FlowerHybrid.getMultiRecipeByproductColors
import com.aliothmoon.maafw.flower.FlowerHybrid.getMultiRecipeTopology
import com.aliothmoon.maafw.flower.FlowerHybrid.isBetterScore
import com.aliothmoon.maafw.flower.FlowerHybrid.resolveSpawnMask
import com.aliothmoon.maafw.flower.FlowerHybrid.summarizeFlowerLayout
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

/**
 * 多配方 / 单配方统一画布阵型搜索求解内核（PR #1796 实证 M3/M1 重写版）。
 *
 * - 淘汰旧 7+1 环绕模式，内置实证种子：2×2 自交块、孤立 1+1 对（2格/1格间隔）、M3 1+4 斜角星、2×n 交错条带；
 * - 支持非对称场地转置归一化（`rows > cols` 时先转置求解再还原）；
 * - 支持星形多配方二元骨架副色优先级分配与 K ≤ 6 配方自同构排列对齐。
 */
internal object FlowerHybridPlanner {
    private fun sampleLargeGarden(indices: List<Int>, area: Int, trialsPerCell: Int, pass: Int): List<Int> {
        val limit = max(1, 800_000 / max(1, area * trialsPerCell))
        if (indices.size <= limit) return indices
        val step = indices.size.toDouble() / limit
        val offset = if (pass % 2 == 0) 0.25 else 0.75
        return List(limit) { i -> indices[floor((i + offset) * step).toInt().coerceIn(0, indices.lastIndex)] }
    }

    private fun hasSpawnSlot(grid: ByteArray, idx: Int, ctx: FastMultiEvalContext): Boolean {
        val r = idx / ctx.cols
        val c = idx % ctx.cols
        return resolveSpawnMask(r, c) { nr, nc ->
            if (nr < 0 || nr >= ctx.rows || nc < 0 || nc >= ctx.cols) ctx.openGrass
            else grid[nr * ctx.cols + nc].toInt() == 0
        } != 0
    }

    private fun transposeGrid(grid: ByteArray, rows: Int, cols: Int): ByteArray {
        val out = ByteArray(rows * cols)
        for (r in 0 until rows) {
            for (c in 0 until cols) {
                out[c * rows + r] = grid[r * cols + c]
            }
        }
        return out
    }

    private fun transposeBoolArray(arr: BooleanArray, rows: Int, cols: Int): BooleanArray {
        val out = BooleanArray(rows * cols)
        for (r in 0 until rows) {
            for (c in 0 until cols) {
                out[c * rows + r] = arr[r * cols + c]
            }
        }
        return out
    }

    /** PR #1796：对于 K ≤ 6 且存在多档目标优先级的阵型，枚举保留配方关系且满足库存上限的颜色置换以对齐高优目标。 */
    private fun applyRecipeAutomorphisms(
        grid: ByteArray,
        ctx: FastMultiEvalContext,
        maxPerColor: IntArray,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
    ): ByteArray {
        val K = ctx.numColors
        if (K !in 2..6 || ctx.rankCount <= 1) return grid
        val stride = ctx.stride
        val pairRel = ctx.pairRel
        val counts = IntArray(K + 1)
        for (b in grid) {
            val v = b.toInt()
            if (v in 1..K) counts[v]++
        }

        val perm = IntArray(K + 1)
        val used = BooleanArray(K + 1)
        var bestGrid = grid
        var bestScore = fastEvaluateMultiGrid(grid, ctx)
        val trialGrid = ByteArray(grid.size)

        fun dfs(colorIdx: Int) {
            if (colorIdx > K) {
                for (i in grid.indices) {
                    val v = grid[i].toInt()
                    trialGrid[i] = if (v in 1..K) perm[v].toByte() else grid[i]
                }
                val sc = fastEvaluateMultiGrid(trialGrid, ctx)
                if (isBetterScore(sc, bestScore, strictNoByproduct, objective)) {
                    bestScore = sc
                    bestGrid = trialGrid.copyOf()
                }
                return
            }
            for (targetColor in 1..K) {
                if (used[targetColor]) continue
                if (counts[colorIdx] > maxPerColor[targetColor]) continue
                var ok = pairRel[colorIdx * stride + colorIdx] == pairRel[targetColor * stride + targetColor]
                var prev = 1
                while (ok && prev < colorIdx) {
                    if (pairRel[colorIdx * stride + prev] != pairRel[targetColor * stride + perm[prev]]) {
                        ok = false
                    }
                    prev++
                }
                if (!ok) continue
                perm[colorIdx] = targetColor
                used[targetColor] = true
                dfs(colorIdx + 1)
                used[targetColor] = false
            }
        }
        dfs(1)
        return bestGrid
    }

    /** PR #1796：星形拓扑二元骨架（1=中心亲本, 2=副亲本）按副位贡献度将高优副色分配到最优空位。 */
    private fun assignStarSecondaryColors(
        binaryGrid: ByteArray,
        binCtx: FastMultiEvalContext,
        fullCtx: FastMultiEvalContext,
        secondaryBudgets: IntArray,
        isUnlimited: Boolean,
        minPerSecondary: Int = 0,
    ): ByteArray {
        val spots = FlowerEmpiricalEval.computeSecondarySpotContributions(binaryGrid, binCtx, hubColorIdx = 1)
        val out = binaryGrid.copyOf()
        val numSecondary = fullCtx.numColors - 1
        if (spots.isEmpty() || numSecondary <= 0) return out

        val stride = fullCtx.stride
        val secOrder = (2..fullCtx.numColors).sortedWith(
            compareByDescending<Int> { fullCtx.pairRanks[1 * stride + it] }
                .thenBy { if (isUnlimited) 0 else secondaryBudgets[it - 2] },
        )

        val remaining = IntArray(numSecondary) { idx ->
            if (isUnlimited) {
                max(1, ceil(spots.size.toDouble() / numSecondary.toDouble()).toInt())
            } else {
                secondaryBudgets[idx]
            }
        }
        val floorPasses = max(1, minPerSecondary)
        var spotIdx = 0
        // 优先轮询确保每种有预算的副色满足保底配额（至少 1 株），再按目标优先级顺序填充余位
        var round = 0
        while (round < floorPasses && spotIdx < spots.size) {
            var placedInRound = false
            for (color in secOrder) {
                val sIdx = color - 2
                if (remaining[sIdx] > 0 && spotIdx < spots.size) {
                    out[spots[spotIdx++].cellIdx] = color.toByte()
                    remaining[sIdx]--
                    placedInRound = true
                }
            }
            if (!placedInRound) break
            round++
        }
        for (color in secOrder) {
            val sIdx = color - 2
            while (remaining[sIdx] > 0 && spotIdx < spots.size) {
                out[spots[spotIdx++].cellIdx] = color.toByte()
                remaining[sIdx]--
            }
        }
        // 未能分到预算的溢出副位清零
        while (spotIdx < spots.size) {
            out[spots[spotIdx++].cellIdx] = 0
        }
        return out
    }

    private fun buildEmpiricalSeeds(
        rows: Int,
        cols: Int,
        baseGrid: ByteArray,
        ctx: FastMultiEvalContext,
        quantityMode: QuantityMode,
        maxPerColor: IntArray,
        effMaxTotal: Int,
        isUnlimited: Boolean,
    ): List<ByteArray> {
        val K = ctx.numColors
        val stride = ctx.stride
        val pairRel = ctx.pairRel
        val seeds = ArrayList<ByteArray>()

        // 1. 单色自交：2×2 独立块，支持 (dr=4, dc=4) 与 (dr=3, dc=3) 间隔
        if (K == 1 && pairRel[1 * stride + 1].toInt() == 1) {
            val cap = if (isUnlimited) rows * cols else min(maxPerColor[1], effMaxTotal)
            for (step in intArrayOf(4, 3)) {
                val g = baseGrid.copyOf()
                var placed = 0
                var r = 0
                while (r < rows && placed < cap) {
                    var c = 0
                    while (c < cols && placed < cap) {
                        val block = intArrayOf(
                            r * cols + c,
                            if (c + 1 < cols) r * cols + (c + 1) else -1,
                            if (r + 1 < rows) (r + 1) * cols + c else -1,
                            if (r + 1 < rows && c + 1 < cols) (r + 1) * cols + (c + 1) else -1,
                        )
                        for (idx in block) {
                            if (idx >= 0 && g[idx].toInt() == 0 && placed < cap) {
                                g[idx] = 1
                                placed++
                            }
                        }
                        c += step
                    }
                    r += step
                }
                if (placed > 0) seeds.add(g)
            }
            return seeds
        }

        // 2. 双色异交实证种子（孤立 1+1、M3 1+4 斜角星、交错 2×n 条带）
        if (K == 2 && pairRel[1 * stride + 2].toInt() == 1) {
            val cap1 = if (isUnlimited) rows * cols else maxPerColor[1]
            val cap2 = if (isUnlimited) rows * cols else maxPerColor[2]

            // 2a. 孤立 1+1 对：2 格间距 (dy=3, dx=4) 与 1 格间距 (dy=2, dx=3)
            for ((dy, dx) in listOf(3 to 4, 2 to 3)) {
                val g = baseGrid.copyOf()
                var u1 = 0
                var u2 = 0
                var r = 0
                while (r < rows && u1 < cap1 && u2 < cap2 && u1 + u2 + 2 <= effMaxTotal) {
                    var c = 0
                    while (c + 1 < cols && u1 < cap1 && u2 < cap2 && u1 + u2 + 2 <= effMaxTotal) {
                        val i1 = r * cols + c
                        val i2 = r * cols + c + 1
                        if (g[i1].toInt() == 0 && g[i2].toInt() == 0) {
                            g[i1] = 1
                            g[i2] = 2
                            u1++
                            u2++
                        }
                        c += dx
                    }
                    r += dy
                }
                if (u1 > 0 && u2 > 0) seeds.add(g)
            }

            // 2b. M3 偏斜库存 1+4 斜角星（四个同色角互不相邻，零无效邻株稀释）
            if (ctx.breedingModel == BreedingModel.M3 && rows >= 3 && cols >= 3) {
                val scarceCol = if (cap1 <= cap2) 1 else 2
                val abundCol = if (scarceCol == 1) 2 else 1
                val scarceCap = if (scarceCol == 1) cap1 else cap2
                val abundCap = if (abundCol == 1) cap1 else cap2
                if (scarceCap > 0 && abundCap >= 2 * scarceCap) {
                    for (step in intArrayOf(5, 4)) {
                        for (balancedShare in booleanArrayOf(true, false)) {
                            val g = baseGrid.copyOf()
                            var uS = 0
                            var uA = 0
                            val perStarLimit = if (balancedShare) min(4, max(1, abundCap / scarceCap)) else 4
                            var r = 1
                            while (r < rows - 1 && uS < scarceCap && uS + uA < effMaxTotal) {
                                var c = 1
                                while (c < cols - 1 && uS < scarceCap && uS + uA < effMaxTotal) {
                                    val center = r * cols + c
                                    if (g[center].toInt() == 0) {
                                        val corners = intArrayOf(
                                            (r - 1) * cols + (c - 1),
                                            (r - 1) * cols + (c + 1),
                                            (r + 1) * cols + (c - 1),
                                            (r + 1) * cols + (c + 1),
                                        )
                                        val availCorners = corners.filter { g[it].toInt() == 0 }
                                        val take = min(perStarLimit, min(availCorners.size, min(abundCap - uA, effMaxTotal - uS - uA - 1)))
                                        if (take >= 1) {
                                            g[center] = scarceCol.toByte()
                                            uS++
                                            for (k in 0 until take) {
                                                g[availCorners[k]] = abundCol.toByte()
                                                uA++
                                            }
                                        }
                                    }
                                    c += step
                                }
                                r += step
                            }
                            if (uS > 0 && uA > 0) seeds.add(g)
                        }
                    }
                }
            }

            // 2c. 紧凑 2×n 交错条带（ABAB / BABA，行间留 1 格出苗走道）
            if (rows >= 2 && cols >= 2) {
                for (stripeStep in intArrayOf(3, 4)) {
                    val g = baseGrid.copyOf()
                    var u1 = 0
                    var u2 = 0
                    var r = 0
                    while (r < rows && u1 + u2 < effMaxTotal) {
                        for (dr in 0..1) {
                            val rr = r + dr
                            if (rr >= rows) break
                            for (c in 0 until cols) {
                                val idx = rr * cols + c
                                if (g[idx].toInt() != 0 || u1 + u2 >= effMaxTotal) continue
                                val want = if ((rr + c) % 2 == 0) 1 else 2
                                if (want == 1 && u1 < cap1) {
                                    g[idx] = 1
                                    u1++
                                } else if (want == 2 && u2 < cap2) {
                                    g[idx] = 2
                                    u2++
                                }
                            }
                        }
                        r += stripeStep
                    }
                    if (u1 > 0 && u2 > 0) seeds.add(g)
                }
            }
        }
        return seeds
    }

    private fun solveMultiColorOnCanvas(
        ctx: FastMultiEvalContext,
        obstacles: BooleanArray,
        quantityMode: QuantityMode,
        perColorBudget: IntArray,
        totalBudget: Int,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
        expanded: Boolean,
        extraSeeds: List<ByteArray> = emptyList(),
    ): Pair<ByteArray, CandidateScore> {
        val rows = ctx.rows
        val cols = ctx.cols
        val K = ctx.numColors
        val pairRel = ctx.pairRel
        val stride = ctx.stride
        val total = rows * cols

        val trialChecks = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null
        fun improvedScore(grid: ByteArray, best: CandidateScore?, goal: SolveObjective = objective): CandidateScore? {
            val score = fastEvaluateMultiGrid(grid, ctx, trialChecks)
            if (best != null && !isBetterScore(score, best, strictNoByproduct, goal)) return null
            return if (trialChecks != null) score.copy(checksByRank = trialChecks.copyOf()) else score
        }

        val playable = ArrayList<Int>(total)
        val baseGrid = ByteArray(total)
        for (i in 0 until total) {
            if (obstacles[i]) baseGrid[i] = -1 else playable.add(i)
        }

        val isUnlimited = quantityMode == QuantityMode.UNLIMITED
        val isAutoSplit = quantityMode == QuantityMode.AUTO_SPLIT
        val effMaxTotal = when {
            isUnlimited -> playable.size
            isAutoSplit -> min(playable.size, max(K, totalBudget))
            else -> min(playable.size, perColorBudget.sumOf { max(0, it) })
        }

        val minPerColor = IntArray(K + 1)
        val maxPerColor = IntArray(K + 1)
        if (isUnlimited) {
            val floorEach = if (playable.size >= K * 3) max(1, playable.size / (K * 3)) else 0
            for (c in 1..K) {
                minPerColor[c] = floorEach
                maxPerColor[c] = playable.size
            }
        } else if (isAutoSplit) {
            val floorEach = if (effMaxTotal >= K) max(1, effMaxTotal / (K * 2)) else 0
            val capEach = max(1, effMaxTotal - floorEach * (K - 1))
            for (c in 1..K) {
                minPerColor[c] = floorEach
                maxPerColor[c] = capEach
            }
        } else {
            for (c in 1..K) {
                minPerColor[c] = 0
                maxPerColor[c] = min(playable.size, max(0, perColorBudget.getOrElse(c - 1) { 0 }))
            }
        }

        if (playable.isEmpty() || effMaxTotal == 0) {
            return baseGrid to fastEvaluateMultiGrid(baseGrid, ctx)
        }

        var centerR = 0.0
        var centerC = 0.0
        for (idx in playable) {
            centerR += idx / cols
            centerC += idx % cols
        }
        centerR /= playable.size
        centerC /= playable.size
        val playableSortedCenter = playable.sortedBy { idx ->
            hypot(idx / cols - centerR, idx % cols - centerC)
        }

        fun countAll(g: ByteArray): Pair<IntArray, Int> {
            val cnt = IntArray(K + 1)
            var sum = 0
            for (i in 0 until total) {
                val v = g[i].toInt()
                if (v in 1..K) {
                    cnt[v]++
                    sum++
                }
            }
            return cnt to sum
        }

        val targetDeg = IntArray(K + 1)
        for (c1 in 1..K) {
            for (c2 in 1..K) {
                if (c1 != c2 && pairRel[c1 * stride + c2].toInt() == 1) targetDeg[c1]++
            }
        }
        var bfsRoot = 1
        for (c in 1..K) {
            if (targetDeg[c] == 1) {
                bfsRoot = c
                break
            }
        }
        val sideOf = IntArray(K + 1) { -1 }
        val side0 = ArrayList<Int>()
        val side1 = ArrayList<Int>()
        for (start in 0..K) {
            val root = if (start == 0) bfsRoot else start
            if (root !in 1..K || sideOf[root] != -1) continue
            sideOf[root] = 0
            side0.add(root)
            val q = ArrayDeque<Int>()
            q.addLast(root)
            while (q.isNotEmpty()) {
                val u = q.removeFirst()
                for (v in 1..K) {
                    if (v == u || pairRel[u * stride + v].toInt() != 1 || sideOf[v] != -1) continue
                    sideOf[v] = if (sideOf[u] == 0) 1 else 0
                    if (sideOf[v] == 0) side0.add(v) else side1.add(v)
                    q.addLast(v)
                }
            }
        }
        if (side1.isEmpty() && side0.size > 1) side1.add(side0.removeAt(side0.lastIndex))

        val seedTargetBudget = IntArray(K + 1)
        if (isAutoSplit || isUnlimited) {
            val weights = DoubleArray(K + 1)
            var weightSum = 0.0
            for (c in 1..K) {
                weights[c] = max(1, targetDeg[c] + if (pairRel[c * stride + c].toInt() == 1) 1 else 0).toDouble()
                weightSum += weights[c]
            }
            var assigned = 0
            for (c in 1..K) {
                val share = max(minPerColor[c], floor(effMaxTotal * weights[c] / weightSum).toInt())
                seedTargetBudget[c] = share
                assigned += share
            }
            var idxC = 1
            while (assigned < effMaxTotal) {
                seedTargetBudget[idxC]++
                assigned++
                idxC = (idxC % K) + 1
            }
            while (assigned > effMaxTotal) {
                var bestC = -1
                for (c in 1..K) {
                    if (seedTargetBudget[c] > minPerColor[c] &&
                        (bestC == -1 || seedTargetBudget[c] > seedTargetBudget[bestC])
                    ) {
                        bestC = c
                    }
                }
                if (bestC == -1) break
                seedTargetBudget[bestC]--
                assigned--
            }
        } else {
            for (c in 1..K) seedTargetBudget[c] = maxPerColor[c]
        }

        val side0Budget = side0.sumOf { seedTargetBudget[it] }
        val side1Budget = side1.sumOf { seedTargetBudget[it] }

        fun mapBinarySkeleton(
            isEmptyFn: (Int, Int) -> Boolean,
            groupFn: (Int, Int) -> Int,
            axisMode: Int,
        ): ByteArray {
            val g = baseGrid.copyOf()
            val cells0 = ArrayList<Int>()
            val cells1 = ArrayList<Int>()
            for (idx in playableSortedCenter) {
                val r = idx / cols
                val c = idx % cols
                if (isEmptyFn(r, c)) continue
                if (groupFn(r, c) == 1) cells0.add(idx) else cells1.add(idx)
            }
            val kept0 = if (isUnlimited) cells0 else cells0.take(side0Budget)
            val kept1 = if (isUnlimited) cells1 else cells1.take(side1Budget)

            fun assignGroup(cellsList: List<Int>, colors: List<Int>) {
                if (cellsList.isEmpty() || colors.isEmpty()) return
                if (colors.size == 1) {
                    val col = colors[0].toByte()
                    val lim = if (isUnlimited) cellsList.size else min(cellsList.size, seedTargetBudget[colors[0]])
                    for (i in 0 until lim) g[cellsList[i]] = col
                    return
                }
                val ordered = if (axisMode == 3) cellsList else cellsList.sortedBy { idx ->
                    val r = idx / cols
                    val c = idx % cols
                    when (axisMode) {
                        0 -> c * rows + r
                        1 -> idx
                        else -> (r + c) * cols + c
                    }
                }
                val totalDesired = max(1, colors.sumOf { seedTargetBudget[it] })
                if (axisMode == 3) {
                    val rem = HashMap<Int, Int>()
                    for (col in colors) {
                        rem[col] = if (isUnlimited) {
                            max(1, (cellsList.size.toDouble() * seedTargetBudget[col] / totalDesired).roundToInt())
                        } else {
                            seedTargetBudget[col]
                        }
                    }
                    var cursor = 0
                    for (idx in ordered) {
                        var chosen = 0
                        for (tries in colors.indices) {
                            val col = colors[(cursor + tries) % colors.size]
                            if ((rem[col] ?: 0) > 0) {
                                chosen = col
                                rem[col] = (rem[col] ?: 0) - 1
                                cursor = (cursor + tries + 1) % colors.size
                                break
                            }
                        }
                        if (chosen == 0) chosen = colors[cursor++ % colors.size]
                        g[idx] = chosen.toByte()
                    }
                } else {
                    var offset = 0
                    for (ci in colors.indices) {
                        val col = colors[ci]
                        val quota = if (ci == colors.lastIndex) {
                            ordered.size - offset
                        } else if (isUnlimited) {
                            (ordered.size.toDouble() * seedTargetBudget[col] / totalDesired).roundToInt()
                        } else {
                            min(seedTargetBudget[col], ordered.size - offset)
                        }
                        val take = quota.coerceIn(0, ordered.size - offset)
                        for (k in 0 until take) g[ordered[offset + k]] = col.toByte()
                        offset += take
                    }
                }
            }
            assignGroup(kept0, side0)
            assignGroup(kept1, side1)
            return g
        }

        fun buildGreedySeed(stepObjective: SolveObjective): ByteArray {
            val g = baseGrid.copyOf()
            val cnt = IntArray(K + 1)
            var firstCol = 1
            for (c in 1..K) {
                if (seedTargetBudget[c] > 0 && (targetDeg[c] > targetDeg[firstCol] || seedTargetBudget[firstCol] == 0)) {
                    firstCol = c
                }
            }
            val startIdx = playableSortedCenter[0]
            g[startIdx] = firstCol.toByte()
            cnt[firstCol] = 1
            var planted = 1
            var bestGrid = g.copyOf()
            var bestScore = fastEvaluateMultiGrid(g, ctx)
            val nearMark = BooleanArray(total)
            fun markNear(idx: Int) {
                val r = idx / cols
                val c = idx % cols
                for (nr in max(0, r - 2)..min(rows - 1, r + 2)) {
                    val ro = nr * cols
                    for (nc in max(0, c - 2)..min(cols - 1, c + 2)) nearMark[ro + nc] = true
                }
            }
            markNear(startIdx)
            val maxSteps = min(playable.size, effMaxTotal)
            for (step in 1 until maxSteps) {
                val tryColors = (1..K).filter { c ->
                    val lim = if (isAutoSplit) seedTargetBudget[c] else maxPerColor[c]
                    cnt[c] < lim
                }
                if (tryColors.isEmpty() || planted >= effMaxTotal) break
                val pool = playableSortedCenter.filter { g[it].toInt() == 0 && nearMark[it] }
                val cellsToTry = pool.ifEmpty { playableSortedCenter }
                var chosenIdx = -1
                var chosenCol = 0
                var chosenSc: CandidateScore? = null
                for (idx in cellsToTry) {
                    if (g[idx].toInt() != 0) continue
                    for (col in tryColors) {
                        g[idx] = col.toByte()
                        val sc = improvedScore(g, chosenSc, stepObjective)
                        g[idx] = 0
                        if (sc != null) {
                            chosenSc = sc
                            chosenIdx = idx
                            chosenCol = col
                        }
                    }
                }
                if (chosenIdx == -1 || chosenSc == null) break
                g[chosenIdx] = chosenCol.toByte()
                cnt[chosenCol]++
                planted++
                markNear(chosenIdx)
                if (isBetterScore(chosenSc, bestScore, strictNoByproduct, objective)) {
                    bestScore = chosenSc
                    bestGrid = g.copyOf()
                }
            }
            return bestGrid
        }

        fun isFeasibleExtraSeed(g: ByteArray): Boolean {
            if (g.size != total) return false
            val (cnt, sum) = countAll(g)
            if (sum > effMaxTotal) return false
            for (c in 1..K) {
                if (cnt[c] > maxPerColor[c]) return false
                if (isAutoSplit && cnt[c] < minPerColor[c]) return false
            }
            return true
        }

        val candidates = ArrayList<ByteArray>()
        for (seed in extraSeeds) {
            if (isFeasibleExtraSeed(seed)) candidates.add(seed)
        }
        candidates.addAll(buildEmpiricalSeeds(rows, cols, baseGrid, ctx, quantityMode, maxPerColor, effMaxTotal, isUnlimited))
        if (!isUnlimited && effMaxTotal <= 36) {
            candidates.add(buildGreedySeed(objective))
            if (objective == SolveObjective.MAX_EXPECTED) candidates.add(buildGreedySeed(SolveObjective.MAX_JUDGMENTS))
        }
        val mainOff = floor(centerC - centerR - 0.5).toInt()
        val skeletons: List<Triple<(Int, Int) -> Boolean, (Int, Int) -> Int, IntArray>> = listOf(
            Triple({ r, c -> val d = c - r - mainOff; d < 0 || d > 1 }, { r, _ -> if (r % 2 == 0) 1 else 2 }, intArrayOf(2, 3)),
            Triple({ r, c -> Math.floorMod(c - r - mainOff + 1, 3) == 0 }, { r, _ -> if (r % 2 == 0) 1 else 2 }, intArrayOf(0, 2, 3)),
            Triple({ r, c -> (2 * r + c) % 5 == 0 }, { _, c -> if (c % 2 == 0) 1 else 2 }, intArrayOf(0, 1, 3)),
            Triple({ r, c -> (r + 2 * c) % 5 == 0 }, { r, _ -> if (r % 2 == 0) 1 else 2 }, intArrayOf(0, 1, 3)),
            Triple({ r, c -> (r + c) % 2 == 0 }, { r, _ -> if (r % 2 == 0) 1 else 2 }, intArrayOf(0, 1, 3)),
            Triple({ r, c -> (r + c) % 2 == 1 }, { r, _ -> if (r % 2 == 0) 1 else 2 }, intArrayOf(0, 3)),
        )
        for ((isEmptyFn, groupFn, axes) in skeletons) {
            for (ax in axes) candidates.add(mapBinarySkeleton(isEmptyFn, groupFn, ax))
        }

        val maxSeeds = when {
            effMaxTotal <= 36 -> 8
            effMaxTotal <= 48 -> 4
            effMaxTotal <= 120 -> 3
            else -> 2
        }
        val maxPasses = when {
            effMaxTotal <= 48 -> 5
            effMaxTotal <= 120 -> 3
            else -> 2
        }

        val scoredSeeds = candidates.map { g -> g to fastEvaluateMultiGrid(g, ctx) }
            .sortedWith { a, b ->
                when {
                    isBetterScore(a.second, b.second, strictNoByproduct, objective) -> -1
                    isBetterScore(b.second, a.second, strictNoByproduct, objective) -> 1
                    else -> 0
                }
            }

        val seenKeys = HashSet<String>()
        val topSeeds = ArrayList<Pair<ByteArray, CandidateScore>>(maxSeeds)
        for (item in scoredSeeds) {
            val key = item.first.contentToString()
            if (seenKeys.add(key)) {
                topSeeds.add(item)
                if (topSeeds.size >= maxSeeds) break
            }
        }

        var globalBestGrid = topSeeds[0].first
        var globalBestScore = topSeeds[0].second
        val activeMark = BooleanArray(total)

        for ((seedGrid, seedScore) in topSeeds) {
            val cur = seedGrid.copyOf()
            var curScore = seedScore
            val (cnt, initSum) = countAll(cur)
            var curTotal = initSum

            for (pass in 0 until maxPasses) {
                var improved = false
                val edits = if (total > MULTI_SEARCH_SIDE * MULTI_SEARCH_SIDE) {
                    sampleLargeGarden(playableSortedCenter, total, K, pass)
                } else {
                    playableSortedCenter
                }

                // 移动 1：单格增删改色
                for (idx in edits) {
                    val orig = cur[idx].toInt()
                    var bestVal = orig
                    var localBest = curScore
                    for (v in 0..K) {
                        if (v == orig) continue
                        if (orig > 0 && cnt[orig] - 1 < minPerColor[orig]) continue
                        if (v > 0 && cnt[v] + 1 > maxPerColor[v]) continue
                        val nextTotal = curTotal - (if (orig > 0) 1 else 0) + (if (v > 0) 1 else 0)
                        if (nextTotal > effMaxTotal) continue
                        cur[idx] = v.toByte()
                        val sc = improvedScore(cur, localBest)
                        if (sc != null) {
                            localBest = sc
                            bestVal = v
                        }
                    }
                    cur[idx] = bestVal.toByte()
                    if (bestVal != orig) {
                        if (orig > 0) { cnt[orig]--; curTotal-- }
                        if (bestVal > 0) { cnt[bestVal]++; curTotal++ }
                        curScore = localBest
                        improved = true
                    }
                }

                // 移动 2：位置挪动
                if (!isUnlimited) {
                    val plantedList = ArrayList<Int>()
                    activeMark.fill(false)
                    for (idx in playableSortedCenter) {
                        if (cur[idx] > 0) {
                            plantedList.add(idx)
                            val pr = idx / cols
                            val pc = idx % cols
                            for (nr in max(0, pr - 2)..min(rows - 1, pr + 2)) {
                                val ro = nr * cols
                                for (nc in max(0, pc - 2)..min(cols - 1, pc + 2)) activeMark[ro + nc] = true
                            }
                        }
                    }
                    val activeEmpties = playableSortedCenter.filter { cur[it].toInt() == 0 && activeMark[it] }
                    if (plantedList.size * activeEmpties.size <= 2000) {
                        for (fromIdx in plantedList) {
                            val col = cur[fromIdx]
                            if (col <= 0) continue
                            var bestTo = -1
                            var localBest = curScore
                            cur[fromIdx] = 0
                            for (toIdx in activeEmpties) {
                                if (cur[toIdx].toInt() != 0) continue
                                cur[toIdx] = col
                                val sc = improvedScore(cur, localBest)
                                cur[toIdx] = 0
                                if (sc != null) {
                                    localBest = sc
                                    bestTo = toIdx
                                }
                            }
                            if (bestTo != -1) {
                                cur[bestTo] = col
                                curScore = localBest
                                improved = true
                            } else {
                                cur[fromIdx] = col
                            }
                        }
                    } else if (plantedList.size <= 160 || expanded) {
                        val origins = if (plantedList.size <= 160) plantedList else sampleLargeGarden(plantedList, total, 24, pass)
                        for (fromIdx in origins) {
                            val col = cur[fromIdx]
                            if (col <= 0) continue
                            val fr = fromIdx / cols
                            val fc = fromIdx % cols
                            var bestTo = -1
                            var localBest = curScore
                            cur[fromIdx] = 0
                            for (nr in max(0, fr - 2)..min(rows - 1, fr + 2)) {
                                val ro = nr * cols
                                for (nc in max(0, fc - 2)..min(cols - 1, fc + 2)) {
                                    val toIdx = ro + nc
                                    if (toIdx == fromIdx || cur[toIdx].toInt() != 0) continue
                                    cur[toIdx] = col
                                    val sc = improvedScore(cur, localBest)
                                    cur[toIdx] = 0
                                    if (sc != null) {
                                        localBest = sc
                                        bestTo = toIdx
                                    }
                                }
                            }
                            if (bestTo != -1) {
                                cur[bestTo] = col
                                curScore = localBest
                                improved = true
                            } else {
                                cur[fromIdx] = col
                            }
                        }
                    }
                }

                // 移动 3：两株异色互换
                val plantedAll = playableSortedCenter.filter { cur[it] > 0 }
                if (plantedAll.size * plantedAll.size <= 1200) {
                    for (i in plantedAll.indices) {
                        val i1 = plantedAll[i]
                        val c1 = cur[i1]
                        if (c1 <= 0) continue
                        var bestJ = -1
                        var localBest = curScore
                        for (j in i + 1 until plantedAll.size) {
                            val i2 = plantedAll[j]
                            val c2 = cur[i2]
                            if (c2 <= 0 || c2 == c1) continue
                            cur[i1] = c2
                            cur[i2] = c1
                            val sc = improvedScore(cur, localBest)
                            cur[i1] = c1
                            cur[i2] = c2
                            if (sc != null) {
                                localBest = sc
                                bestJ = i2
                            }
                        }
                        if (bestJ != -1) {
                            val c2 = cur[bestJ]
                            cur[i1] = c2
                            cur[bestJ] = c1
                            curScore = localBest
                            improved = true
                        }
                    }
                }

                if (!improved) break
            }

            if (isUnlimited) {
                for (idx in playableSortedCenter) {
                    val orig = cur[idx].toInt()
                    if (orig <= 0 || cnt[orig] - 1 < minPerColor[orig]) continue
                    if (!hasSpawnSlot(cur, idx, ctx)) {
                        cur[idx] = 0
                        val sc = improvedScore(cur, curScore)
                        if (sc != null) {
                            curScore = sc
                            cnt[orig]--
                            curTotal--
                        } else {
                            cur[idx] = orig.toByte()
                        }
                    }
                }
            }

            if (isBetterScore(curScore, globalBestScore, strictNoByproduct, objective)) {
                globalBestScore = curScore
                globalBestGrid = cur.copyOf()
            }
        }

        val alignedGrid = applyRecipeAutomorphisms(globalBestGrid, ctx, maxPerColor, strictNoByproduct, objective)
        val alignedScore = if (alignedGrid === globalBestGrid) globalBestScore else fastEvaluateMultiGrid(alignedGrid, ctx)
        return alignedGrid to alignedScore
    }

    /** 多配方 / 单配方统一快速阵型求解器（M3/M1 实证重写版） */
    fun solveMultiRecipeFlowerLayout(
        input: SolveMultiRecipeParams,
        expanded: Boolean = false,
    ): SolveMultiRecipeResult {
        val budgeted = flowerBudget(input)
        val params = budgeted.params
        val recipes = params.recipes
        if (recipes.isEmpty() || budgeted.insufficient) {
            val r = customSide(params.rows)
            val c = customSide(params.cols)
            return SolveMultiRecipeResult(
                rows = r,
                cols = c,
                cells = List(r * c) { null },
                obstacles = BooleanArray(r * c) { params.obstacles?.getOrNull(it) == true },
                boundaryMode = if (params.spaceMode == SpaceMode.UNBOUNDED) BoundaryMode.OPEN_GRASS else params.boundaryMode,
                parentColors = emptyList(),
                usedByColor = emptyMap(),
                unusedByColor = emptyMap(),
                totalUsed = 0,
                totalUnused = if (budgeted.insufficient) params.totalCount else 0,
            )
        }

        val topology = getMultiRecipeTopology(recipes)
        val parentColors = topology.parentColors
        val targetColorSet = topology.targetColors.toSet()
        val unbounded = params.spaceMode == SpaceMode.UNBOUNDED
        val rawBudget = IntArray(parentColors.size) { params.colorCounts[parentColors[it]] ?: 4 }

        // PR #1796 单配方异交固定配对库存上限裁剪：防止 1+99 偏斜库存无意义拉大画布（M1 至多 2*min，M3 至多 5*min）
        val isSingleHetero = recipes.size == 1 && parentColors.size == 2 && recipes[0].parentA != recipes[0].parentB
        val perColorBudget = if (isSingleHetero && params.quantityMode == QuantityMode.FIXED_PAIR) {
            val minStock = min(rawBudget[0], rawBudget[1])
            val maxPartner = if (params.breedingModel == BreedingModel.M1) minStock else 4 * minStock
            intArrayOf(min(rawBudget[0], maxPartner), min(rawBudget[1], maxPartner))
        } else {
            rawBudget
        }
        val targetTotal = if (params.quantityMode == QuantityMode.AUTO_SPLIT) {
            params.totalCount
        } else if (isSingleHetero && params.quantityMode == QuantityMode.FIXED_PAIR) {
            val minStock = min(rawBudget[0], rawBudget[1])
            val capTotal = if (params.breedingModel == BreedingModel.M1) 2 * minStock else 5 * minStock
            min(perColorBudget.sum(), capTotal)
        } else {
            perColorBudget.sum()
        }

        val openGrass = if (unbounded) true else params.boundaryMode == BoundaryMode.OPEN_GRASS
        val byproductRisks = getMultiRecipeByproductColors(recipes, recipes.firstOrNull()?.id)
        val needsSparse = params.strictNoByproduct && byproductRisks.isNotEmpty()
        val areaFactor = when {
            targetTotal <= 60 -> 3.2
            needsSparse -> 2.6
            else -> 2.2
        }
        val maxSide = if (expanded) EXPANDED_SEARCH_SIDE else MULTI_SEARCH_SIDE
        val baseSide = min(maxSide, ceil(sqrt(targetTotal * areaFactor)).toInt() + 3)

        val origRows = if (unbounded) max(6, baseSide) else customSide(params.rows)
        val origCols = if (unbounded) max(7, baseSide) else customSide(params.cols)
        val shouldTranspose = !unbounded && origRows > origCols
        val workRows = if (shouldTranspose) origCols else origRows
        val workCols = if (shouldTranspose) origRows else origCols
        val origObstacles = if (unbounded) {
            BooleanArray(origRows * origCols)
        } else {
            BooleanArray(origRows * origCols) { params.obstacles?.getOrNull(it) == true }
        }
        val workObstacles = if (shouldTranspose) {
            transposeBoolArray(origObstacles, origRows, origCols)
        } else {
            origObstacles
        }

        val ctx = createFastMultiEvalContext(
            rows = workRows,
            cols = workCols,
            openGrass = openGrass,
            family = params.family,
            parentColors = parentColors,
            targetColorSet = targetColorSet,
            effectiveRate = params.effectiveRate,
            targetRanks = params.targetRanks,
            trialRoute = recipes.firstOrNull()?.id,
            breedingModel = params.breedingModel,
        )

        val extraSeeds = ArrayList<ByteArray>()
        if (ctx.rankCount > 1) {
            val balCtx = FastMultiEvalContext(
                rows = ctx.rows,
                cols = ctx.cols,
                openGrass = ctx.openGrass,
                numColors = ctx.numColors,
                stride = ctx.stride,
                pairRel = ctx.pairRel,
                pairRanks = ctx.pairRanks,
                rankCount = 1,
                breedingModel = ctx.breedingModel,
                newColorShare = ctx.newColorShare,
                buf = FlowerEmpiricalEval.EmpiricalEvalBuffers(ctx.rows, ctx.cols, params.effectiveRate),
            )
            extraSeeds.add(
                solveMultiColorOnCanvas(
                    balCtx, workObstacles, params.quantityMode, perColorBudget, targetTotal,
                    params.strictNoByproduct, params.objective, expanded,
                ).first,
            )
        }

        // PR #1796 星形多配方快速路径：先求 (hub, sec) 二元骨架，再按副位贡献分配各副色
        if (topology.kind == MultiRecipeTopologyKind.STAR && parentColors.size >= 3) {
            val binPairRel = ByteArray(9)
            binPairRel[1 * 3 + 2] = 1
            binPairRel[2 * 3 + 1] = 1
            binPairRel[1 * 3 + 1] = ctx.pairRel[1 * ctx.stride + 1]
            val binCtx = FastMultiEvalContext(
                rows = workRows,
                cols = workCols,
                openGrass = openGrass,
                numColors = 2,
                stride = 3,
                pairRel = binPairRel,
                pairRanks = IntArray(9),
                rankCount = 1,
                breedingModel = params.breedingModel,
                newColorShare = ctx.newColorShare,
                buf = FlowerEmpiricalEval.EmpiricalEvalBuffers(workRows, workCols, params.effectiveRate),
            )
            val isAutoSplit = params.quantityMode == QuantityMode.AUTO_SPLIT
            val isUnlimited = params.quantityMode == QuantityMode.UNLIMITED
            val (starHubBudget, starSecondaryBudgets, starMinPerSecondary) = if (isAutoSplit) {
                // AUTO_SPLIT 严禁读取过期 colorCounts，按与 solveMultiColorOnCanvas 一致的 [floorEach, capEach] 分配副色
                val activeSpots = workObstacles.count { !it }
                val colorCount = parentColors.size
                val effTotal = min(activeSpots, max(colorCount, targetTotal))
                val floorEach = if (effTotal >= colorCount) max(1, effTotal / (2 * colorCount)) else 0
                val capEach = max(1, effTotal - (colorCount - 1) * floorEach)
                Triple(capEach, IntArray(colorCount - 1) { capEach }, floorEach)
            } else {
                Triple(
                    perColorBudget[0],
                    perColorBudget.copyOfRange(1, perColorBudget.size),
                    0,
                )
            }
            val secBudgetSum = starSecondaryBudgets.sum()
            val binGrid = solveMultiColorOnCanvas(
                binCtx,
                workObstacles,
                params.quantityMode,
                intArrayOf(starHubBudget, secBudgetSum),
                targetTotal,
                params.strictNoByproduct,
                params.objective,
                expanded,
            ).first
            extraSeeds.add(
                assignStarSecondaryColors(
                    binaryGrid = binGrid,
                    binCtx = binCtx,
                    fullCtx = ctx,
                    secondaryBudgets = starSecondaryBudgets,
                    isUnlimited = isUnlimited,
                    minPerSecondary = starMinPerSecondary,
                ),
            )
        }

        val (solvedWorkGrid, _) = solveMultiColorOnCanvas(
            ctx, workObstacles, params.quantityMode, perColorBudget, targetTotal,
            params.strictNoByproduct, params.objective, expanded, extraSeeds,
        )
        val solGrid = if (shouldTranspose) transposeGrid(solvedWorkGrid, workRows, workCols) else solvedWorkGrid

        val outRows: Int
        val outCols: Int
        val outCells: List<FlowerPlantCell?>
        val outObstacles: BooleanArray

        if (unbounded) {
            var minR = origRows
            var maxR = -1
            var minC = origCols
            var maxC = -1
            for (r in 0 until origRows) {
                for (c in 0 until origCols) {
                    if (solGrid[r * origCols + c] > 0) {
                        if (r < minR) minR = r
                        if (r > maxR) maxR = r
                        if (c < minC) minC = c
                        if (c > maxC) maxC = c
                    }
                }
            }
            val rawR = if (maxR >= minR) maxR - minR + 1 else 3
            val rawC = if (maxC >= minC) maxC - minC + 1 else 3
            outRows = max(2, rawR)
            outCols = max(2, rawC)
            val padTop = (outRows - rawR) / 2
            val padLeft = (outCols - rawC) / 2
            val arr = arrayOfNulls<FlowerPlantCell>(outRows * outCols)
            outObstacles = BooleanArray(outRows * outCols)
            if (maxR >= minR) {
                for (r in minR..maxR) {
                    for (c in minC..maxC) {
                        val v = solGrid[r * origCols + c].toInt()
                        if (v in 1..parentColors.size) {
                            arr[(r - minR + padTop) * outCols + (c - minC + padLeft)] =
                                FlowerPlantCell(params.family, parentColors[v - 1])
                        }
                    }
                }
            }
            outCells = arr.toList()
        } else {
            outRows = origRows
            outCols = origCols
            outObstacles = origObstacles
            outCells = List(solGrid.size) { idx ->
                val v = solGrid[idx].toInt()
                if (v in 1..parentColors.size) FlowerPlantCell(params.family, parentColors[v - 1]) else null
            }
        }

        val summary = summarizeFlowerLayout(params, outCells)
        return SolveMultiRecipeResult(
            rows = outRows,
            cols = outCols,
            cells = outCells,
            obstacles = outObstacles,
            boundaryMode = if (openGrass) BoundaryMode.OPEN_GRASS else BoundaryMode.WALLED,
            parentColors = summary.parentColors,
            usedByColor = summary.usedByColor,
            unusedByColor = summary.unusedByColor,
            totalUsed = summary.totalUsed,
            totalUnused = summary.totalUnused,
            bestSplitByColor = summary.bestSplitByColor,
        )
    }
}
