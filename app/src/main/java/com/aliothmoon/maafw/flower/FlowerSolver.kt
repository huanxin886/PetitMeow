package com.aliothmoon.maafw.flower

import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow

/**
 * 深度花田排阵求解器（对应上游 `flowerSolver.ts` + `flowerExact.ts` + `flowerAnneal.ts`）：
 * - 小规模固定地形完整精确枚举（`exactFlowerCandidate`）
 * - 确定性模拟退火（`annealFlowerCandidate`，两格互换 / 单格增删改色 / 三格轮换，2 轮降温，#969）
 * - 相邻格对联合精修（`refinePairs`）
 * - 孤立零判定株清理（`#874`，仅移除 8 邻域无花的孤株，保留能给邻株配对的零判定亲本）
 */
object FlowerSolver {

    enum class SolveMode { QUICK, DEEP }

    private const val MAX_ANNEAL_CELLS = 260

    private data class Field(
        val rows: Int,
        val cols: Int,
        val cells: List<FlowerPlantCell?>,
        val obstacles: BooleanArray,
        val boundaryMode: BoundaryMode,
    )

    private data class Inspection(
        val score: CandidateScore,
        val checks: IntArray,
        val isolated: List<Int>,
        val blocked: Int,
        val side: Int,
    )

    private fun <T> transposeList(values: List<T>, rows: Int, cols: Int): List<T> =
        List(rows * cols) { i -> values[(i % rows) * cols + (i / rows)] }

    private fun transposeBool(values: BooleanArray, rows: Int, cols: Int): BooleanArray =
        BooleanArray(rows * cols) { i -> values[(i % rows) * cols + (i / rows)] }

    private fun encode(params: SolveMultiRecipeParams, field: Field): Pair<FlowerHybrid.FastMultiEvalContext, ByteArray> {
        val topology = FlowerHybrid.getMultiRecipeTopology(params.recipes)
        val ctx = FlowerHybrid.createFastMultiEvalContext(
            rows = field.rows,
            cols = field.cols,
            openGrass = field.boundaryMode == BoundaryMode.OPEN_GRASS,
            family = params.family,
            parentColors = topology.parentColors,
            targetColorSet = topology.targetColors.toSet(),
            effectiveRate = params.effectiveRate,
            targetRanks = params.targetRanks,
            trialRoute = params.recipes.firstOrNull()?.id,
        )
        val grid = ByteArray(field.cells.size) { i ->
            when {
                field.obstacles[i] -> -1
                field.cells[i] != null -> (topology.parentColors.indexOf(field.cells[i]!!.color) + 1).toByte()
                else -> 0
            }
        }
        return ctx to grid
    }

    private fun inspect(params: SolveMultiRecipeParams, field: Field, scoreOpt: CandidateScore? = null): Inspection {
        val targetColors = FlowerHybrid.getMultiRecipeTopology(params.recipes).targetColors
        val score = scoreOpt ?: run {
            val (ctx, grid) = encode(params, field)
            FlowerHybrid.fastEvaluateMultiGrid(grid, ctx)
        }
        val garden = FlowerHybrid.evaluateGarden(
            rows = field.rows,
            cols = field.cols,
            cells = field.cells,
            options = GardenEvaluationOptions(
                obstacles = field.obstacles,
                boundaryMode = field.boundaryMode,
                targetFamily = params.family,
                targetColors = targetColors,
                trialRoute = params.recipes.firstOrNull()?.id,
            ),
        )
        val checks = IntArray(targetColors.size) { idx ->
            val color = targetColors[idx]
            garden.outcomeCounts.find { it.color == color }?.judgments ?: 0
        }
        val isolated = ArrayList<Int>()
        for (i in field.cells.indices) {
            if (field.cells[i] == null || garden.perCell[i].judgments > 0) continue
            val row = i / field.cols
            val col = i % field.cols
            var alone = true
            for (r in max(0, row - 1)..min(field.rows - 1, row + 1)) {
                if (!alone) break
                for (c in max(0, col - 1)..min(field.cols - 1, col + 1)) {
                    val ni = r * field.cols + c
                    if (ni != i && field.cells[ni] != null) {
                        alone = false
                        break
                    }
                }
            }
            if (alone) isolated.add(i)
        }
        return Inspection(score, checks, isolated, garden.blockedCount, max(field.rows, field.cols))
    }

    private fun betterScore(params: SolveMultiRecipeParams, next: CandidateScore, prior: CandidateScore): Boolean {
        if (next.byproductJudgments > prior.byproductJudgments) return false
        if (params.objective == SolveObjective.MAX_EXPECTED && next.expectedYield < prior.expectedYield - 1e-6) return false
        if (params.objective == SolveObjective.MAX_JUDGMENTS && next.targetJudgments < prior.targetJudgments) return false
        return FlowerHybrid.isBetterScore(next, prior, params.strictNoByproduct, params.objective)
    }

    private fun preservesLayout(next: Inspection, prior: Inspection): Boolean {
        if (prior.side <= MAX_PLACEMENT_SIDE && next.side > MAX_PLACEMENT_SIDE) return false
        if (next.blocked > prior.blocked || next.isolated.size > prior.isolated.size) return false
        for (i in prior.checks.indices) {
            val minReq = if (prior.checks.size > 1) prior.checks[i] else min(prior.checks[i], 1)
            if (next.checks[i] < minReq) return false
        }
        return true
    }

    private fun fitsExactBudget(free: Int, caps: IntArray, total: Int, limit: Int): Boolean {
        val ways = DoubleArray(total + 1)
        ways[0] = 1.0
        var states = 1.0
        for (cap in caps) {
            for (t in total - 1 downTo 0) {
                if (ways[t] == 0.0) continue
                var choices = 1.0
                for (k in 1..min(cap, total - t)) {
                    choices = (choices * (free - t - k + 1)) / k
                    val added = ways[t] * choices
                    states += added
                    if (states > limit) return false
                    ways[t + k] += added
                }
            }
        }
        return true
    }

    /** 固定地形完整精确枚举（预算内保证全局最优） */
    fun exactFlowerCandidate(
        params: SolveMultiRecipeParams,
        mode: SolveMode,
        accept: ((ByteArray, CandidateScore) -> Boolean)? = null,
    ): List<FlowerPlantCell?>? {
        if (params.spaceMode != SpaceMode.CUSTOM || params.recipes.isEmpty()) return null
        val rows = params.rows
        val cols = params.cols
        val grid = ByteArray(rows * cols)
        val free = ArrayList<Int>(rows * cols)
        for (i in grid.indices) {
            if (params.obstacles?.getOrNull(i) == true) grid[i] = -1 else free.add(i)
        }
        val topology = FlowerHybrid.getMultiRecipeTopology(params.recipes)
        val parentColors = topology.parentColors
        val total = if (params.quantityMode == QuantityMode.AUTO_SPLIT) min(free.size, params.totalCount) else free.size
        if (total < 2) return null
        val caps = IntArray(parentColors.size) { c ->
            if (params.quantityMode == QuantityMode.FIXED_PAIR) params.colorCounts[parentColors[c]] ?: 4 else total
        }

        val limit = min(15_000, 180_000 / max(1, grid.size)) * (if (mode == SolveMode.DEEP) 10 else 1)
        if (!fitsExactBudget(free.size, caps, total, limit)) return null

        val ctx = FlowerHybrid.createFastMultiEvalContext(
            rows = rows,
            cols = cols,
            openGrass = params.boundaryMode == BoundaryMode.OPEN_GRASS,
            family = params.family,
            parentColors = parentColors,
            targetColorSet = topology.targetColors.toSet(),
            effectiveRate = params.effectiveRate,
            targetRanks = params.targetRanks,
            trialRoute = params.recipes.firstOrNull()?.id,
        )
        val best = grid.copyOf()
        var bestScore = FlowerHybrid.fastEvaluateMultiGrid(grid, ctx)
        val trialChecks = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null

        fun visit(start: Int, planted: Int) {
            if (planted >= 2) {
                val score = FlowerHybrid.fastEvaluateMultiGrid(grid, ctx, trialChecks)
                if (FlowerHybrid.isBetterScore(score, bestScore, params.strictNoByproduct, params.objective) &&
                    (accept == null || accept(grid, score))
                ) {
                    bestScore = if (trialChecks != null) score.copy(checksByRank = trialChecks.copyOf()) else score
                    grid.copyInto(best)
                }
            }
            if (planted >= total) return
            for (i in start until free.size) {
                val idx = free[i]
                for (c in caps.indices) {
                    if (caps[c] <= 0) continue
                    grid[idx] = (c + 1).toByte()
                    caps[c]--
                    visit(i + 1, planted + 1)
                    caps[c]++
                }
                grid[idx] = 0
            }
        }
        visit(0, 0)
        if (bestScore.targetJudgments <= 0) return null
        return List(best.size) { idx ->
            val v = best[idx].toInt()
            if (v > 0) FlowerPlantCell(params.family, parentColors[v - 1]) else null
        }
    }

    private fun hashGrid(
        grid: ByteArray,
        rows: Int,
        cols: Int,
        choices: Int,
        objective: SolveObjective,
        strictNoByproduct: Boolean,
    ): Int {
        var h = 2166136261L.toInt()
        h = (h xor rows) * 16777619
        h = (h xor cols) * 16777619
        h = (h xor choices) * 16777619
        h = (h xor if (objective == SolveObjective.MAX_EXPECTED) 1 else 2) * 16777619
        h = (h xor if (strictNoByproduct) 3 else 4) * 16777619
        for (v in grid) h = (h xor (v.toInt() + 2)) * 16777619
        return h
    }

    private fun scalarEnergy(
        score: CandidateScore,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
        maxByproduct: Int,
    ): Double {
        val excessByproduct = max(0, score.byproductJudgments - maxByproduct)
        val byproductPenalty = if (strictNoByproduct) 25.0 else 0.5
        val excessPenalty = excessByproduct * 25.0
        return if (objective == SolveObjective.MAX_EXPECTED) {
            score.expectedYield * 10.0 + score.targetJudgments * 0.01 -
                score.byproductJudgments * byproductPenalty - excessPenalty
        } else {
            score.targetJudgments + score.expectedYield * 0.05 -
                score.byproductJudgments * byproductPenalty - excessPenalty
        }
    }

    /** 确定性模拟退火深度优化（#969） */
    fun annealFlowerCandidate(
        params: SolveMultiRecipeParams,
        field: SolveMultiRecipeResult,
        onImprove: (ByteArray, CandidateScore) -> Boolean,
    ) {
        val rows = field.rows
        val cols = field.cols
        val parentColors = field.parentColors
        val cellCount = rows * cols
        if (cellCount > MAX_ANNEAL_CELLS || parentColors.isEmpty()) return

        val targetColors = FlowerHybrid.getMultiRecipeTopology(params.recipes).targetColors
        val ctx = FlowerHybrid.createFastMultiEvalContext(
            rows = rows,
            cols = cols,
            openGrass = field.boundaryMode == BoundaryMode.OPEN_GRASS,
            family = params.family,
            parentColors = parentColors,
            targetColorSet = targetColors.toSet(),
            effectiveRate = params.effectiveRate,
            targetRanks = params.targetRanks,
            trialRoute = params.recipes.firstOrNull()?.id,
        )

        val grid = ByteArray(cellCount) { i ->
            when {
                field.obstacles[i] -> -1
                field.cells[i] != null -> (parentColors.indexOf(field.cells[i]!!.color) + 1).toByte()
                else -> 0
            }
        }
        val free = (0 until cellCount).filter { grid[it] >= 0 }
        if (free.size < 4) return

        val choices = parentColors.size + 1
        val unlimitedCap = 1_000_000
        val remaining = IntArray(choices) { idx ->
            when {
                idx == 0 -> unlimitedCap
                params.quantityMode == QuantityMode.FIXED_PAIR -> field.unusedByColor[parentColors[idx - 1]] ?: 0
                else -> unlimitedCap
            }
        }
        var spare = if (params.quantityMode == QuantityMode.AUTO_SPLIT) field.totalUnused else unlimitedCap

        val trialChecks = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null
        var bestScore = FlowerHybrid.fastEvaluateMultiGrid(grid, ctx, trialChecks).let {
            if (trialChecks != null) it.copy(checksByRank = trialChecks.copyOf()) else it
        }
        var maxByproduct = bestScore.byproductJudgments
        var curEnergy = scalarEnergy(bestScore, params.strictNoByproduct, params.objective, maxByproduct)

        val bestGrid = grid.copyOf()
        val bestRemaining = remaining.copyOf()
        var bestSpare = spare

        val rng = FlowerYield.SeededRng(
            hashGrid(grid, rows, cols, choices, params.objective, params.strictNoByproduct),
        )
        val totalSteps = min(18_000, max(3_000, 720_000 / cellCount))
        val cycles = 2
        val stepsPerCycle = totalSteps / cycles
        val baseTemp = if (params.objective == SolveObjective.MAX_EXPECTED) 1.8 else 2.2
        val endTemp = 0.02
        var temp = baseTemp

        fun tryAccept(revert: () -> Unit) {
            val nextScore = FlowerHybrid.fastEvaluateMultiGrid(grid, ctx, trialChecks)
            if (nextScore.byproductJudgments > maxByproduct) {
                revert()
                return
            }
            val nextEnergy = scalarEnergy(nextScore, params.strictNoByproduct, params.objective, maxByproduct)
            val delta = nextEnergy - curEnergy
            if (delta < 0.0 && rng.nextDouble() >= exp(delta / temp)) {
                revert()
                return
            }
            if (FlowerHybrid.isBetterScore(nextScore, bestScore, params.strictNoByproduct, params.objective)) {
                val candidateScore = if (trialChecks != null) nextScore.copy(checksByRank = trialChecks.copyOf()) else nextScore
                if (!onImprove(grid, candidateScore)) {
                    revert()
                    return
                }
                bestScore = candidateScore
                maxByproduct = candidateScore.byproductJudgments
                grid.copyInto(bestGrid)
                remaining.copyInto(bestRemaining)
                bestSpare = spare
                curEnergy = scalarEnergy(candidateScore, params.strictNoByproduct, params.objective, maxByproduct)
                return
            }
            curEnergy = nextEnergy
        }

        for (cycle in 0 until cycles) {
            if (cycle > 0) {
                bestGrid.copyInto(grid)
                bestRemaining.copyInto(remaining)
                spare = bestSpare
                curEnergy = scalarEnergy(bestScore, params.strictNoByproduct, params.objective, maxByproduct)
            }
            val startTemp = if (cycle == 0) baseTemp else baseTemp * 0.45
            val cooling = (endTemp / startTemp).pow(1.0 / stepsPerCycle)
            temp = startTemp

            repeat(stepsPerCycle) {
                temp *= cooling
                val moveType = rng.nextDouble()
                if (moveType < 0.60) {
                    val i = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    val j = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    if (i != j && grid[i] != grid[j]) {
                        val a = grid[i]
                        val b = grid[j]
                        grid[i] = b
                        grid[j] = a
                        tryAccept { grid[i] = a; grid[j] = b }
                    }
                } else if (moveType < 0.85) {
                    val i = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    val oldV = grid[i].toInt()
                    val newV = (rng.nextDouble() * choices).toInt().coerceAtMost(choices - 1)
                    if (newV != oldV) {
                        val spareDelta = (if (oldV > 0) 1 else 0) - (if (newV > 0) 1 else 0)
                        if (remaining[newV] > 0 && spare + spareDelta >= 0) {
                            grid[i] = newV.toByte()
                            remaining[oldV]++
                            remaining[newV]--
                            spare += spareDelta
                            tryAccept {
                                grid[i] = oldV.toByte()
                                remaining[newV]++
                                remaining[oldV]--
                                spare -= spareDelta
                            }
                        }
                    }
                } else {
                    val i = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    val j = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    val k = free[(rng.nextDouble() * free.size).toInt().coerceAtMost(free.lastIndex)]
                    if (i != j && j != k && i != k) {
                        val a = grid[i]
                        val b = grid[j]
                        val c = grid[k]
                        if (!(a == b && b == c)) {
                            grid[i] = c
                            grid[j] = a
                            grid[k] = b
                            tryAccept { grid[i] = a; grid[j] = b; grid[k] = c }
                        }
                    }
                }
            }
        }
    }

    private fun refinePairs(
        params: SolveMultiRecipeParams,
        field: SolveMultiRecipeResult,
        accept: (ByteArray, CandidateScore) -> Boolean,
    ) {
        val rows = field.rows
        val cols = field.cols
        val parentColors = field.parentColors
        val (ctx, grid) = encode(params, Field(rows, cols, field.cells, field.obstacles, field.boundaryMode))
        val pairs = ArrayList<Pair<Int, Int>>()
        for (i in grid.indices) {
            if (grid[i] < 0) continue
            if (i % cols + 1 < cols && grid[i + 1] >= 0) pairs.add(i to (i + 1))
            if (i + cols < rows * cols && grid[i + cols] >= 0) pairs.add(i to (i + cols))
        }
        if (pairs.isEmpty()) return
        val choices = parentColors.size + 1
        val denom = max(1, grid.size * (choices * choices - 1))
        val limit = max(1, 1_800_000 / denom)
        val samples = min(pairs.size, limit)
        val unlimitedCap = 1_000_000
        val remaining = IntArray(choices) { idx ->
            when {
                idx == 0 -> unlimitedCap
                params.quantityMode == QuantityMode.FIXED_PAIR -> field.unusedByColor[parentColors[idx - 1]] ?: 0
                else -> unlimitedCap
            }
        }
        var spare = if (params.quantityMode == QuantityMode.AUTO_SPLIT) field.totalUnused else unlimitedCap
        val trialChecks = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null

        for (step in 0 until samples) {
            val (i, j) = pairs[floor((step + 0.5) * pairs.size / samples).toInt().coerceIn(0, pairs.lastIndex)]
            val origA = grid[i].toInt()
            val origB = grid[j].toInt()
            remaining[origA]++
            remaining[origB]++
            spare += (if (origA > 0) 1 else 0) + (if (origB > 0) 1 else 0)
            var bestA = origA
            var bestB = origB
            for (a in 0 until choices) {
                if (remaining[a] <= 0) continue
                for (b in 0 until choices) {
                    if (a == origA && b == origB) continue
                    val needSame = if (a == b) 1 else 0
                    val usedCount = (if (a > 0) 1 else 0) + (if (b > 0) 1 else 0)
                    if (remaining[b] <= needSame || usedCount > spare) continue
                    grid[i] = a.toByte()
                    grid[j] = b.toByte()
                    val evalScore = FlowerHybrid.fastEvaluateMultiGrid(grid, ctx, trialChecks)
                    val scoreToPass = if (trialChecks != null) {
                        evalScore.copy(checksByRank = trialChecks.copyOf())
                    } else {
                        evalScore
                    }
                    if (accept(grid, scoreToPass)) {
                        bestA = a
                        bestB = b
                    }
                }
            }
            grid[i] = bestA.toByte()
            grid[j] = bestB.toByte()
            remaining[bestA]--
            remaining[bestB]--
            spare -= (if (bestA > 0) 1 else 0) + (if (bestB > 0) 1 else 0)
        }
    }

    /** 深度/快速花田排阵统一入口（确定性，不依赖随机种子） */
    fun solveFlowerPlan(
        input: SolveMultiRecipeParams,
        mode: SolveMode = SolveMode.QUICK,
        baseline: SolveMultiRecipeResult? = null,
    ): SolveMultiRecipeResult {
        val budgeted = FlowerHybrid.flowerBudget(input)
        val params = budgeted.params
        if (budgeted.insufficient || params.recipes.isEmpty()) {
            return FlowerHybrid.solveMultiRecipeFlowerLayout(params)
        }
        var best = baseline ?: if (mode == SolveMode.DEEP) {
            solveFlowerPlan(params, SolveMode.QUICK)
        } else {
            FlowerHybrid.solveMultiRecipeFlowerLayout(params)
        }
        var inspected: Inspection? = null

        fun currentInspection(): Inspection {
            val existing = inspected
            if (existing != null) return existing
            val created = inspect(params, Field(best.rows, best.cols, best.cells, best.obstacles, best.boundaryMode))
            inspected = created
            return created
        }

        fun consider(field: Field, score: CandidateScore? = null): Boolean {
            val summary = FlowerHybrid.summarizeFlowerLayout(params, field.cells)
            if (summary.totalUnused < 0 || summary.parentColors.any { (summary.unusedByColor[it] ?: 0) < 0 }) {
                return false
            }
            for (i in field.cells.indices) {
                val cell = field.cells[i] ?: continue
                if (field.obstacles[i] || cell.family != params.family || cell.color !in summary.parentColors) {
                    return false
                }
            }
            val next = inspect(params, field, score)
            val prior = currentInspection()
            if (!betterScore(params, next.score, prior.score) || !preservesLayout(next, prior)) return false
            best = SolveMultiRecipeResult(
                rows = field.rows,
                cols = field.cols,
                cells = field.cells,
                obstacles = field.obstacles,
                boundaryMode = field.boundaryMode,
                parentColors = summary.parentColors,
                usedByColor = summary.usedByColor,
                unusedByColor = summary.unusedByColor,
                totalUsed = summary.totalUsed,
                totalUnused = summary.totalUnused,
                bestSplitByColor = summary.bestSplitByColor,
            )
            inspected = next
            return true
        }

        fun decode(grid: ByteArray): List<FlowerPlantCell?> = List(grid.size) { idx ->
            val v = grid[idx].toInt()
            if (v > 0) FlowerPlantCell(params.family, best.parentColors[v - 1]) else null
        }

        fun refine() {
            annealFlowerCandidate(params, best) { grid, score ->
                val prior = currentInspection()
                betterScore(params, score, prior.score) &&
                    consider(Field(best.rows, best.cols, decode(grid), best.obstacles, best.boundaryMode), score)
            }
            refinePairs(params, best) { grid, score ->
                val prior = currentInspection()
                betterScore(params, score, prior.score) &&
                    consider(Field(best.rows, best.cols, decode(grid), best.obstacles, best.boundaryMode), score)
            }
            val cur = currentInspection()
            if (cur.isolated.isNotEmpty()) {
                val pruned = best.cells.toMutableList()
                for (idx in cur.isolated) pruned[idx] = null
                consider(Field(best.rows, best.cols, pruned, best.obstacles, best.boundaryMode))
            }
        }

        if (params.spaceMode == SpaceMode.CUSTOM) {
            val terrain = Field(best.rows, best.cols, best.cells, best.obstacles, best.boundaryMode)
            val exact = exactFlowerCandidate(
                params.copy(rows = best.rows, cols = best.cols, obstacles = best.obstacles, boundaryMode = best.boundaryMode),
                mode,
            ) { grid, score ->
                val prior = currentInspection()
                betterScore(params, score, prior.score) &&
                    preservesLayout(inspect(params, terrain.copy(cells = decode(grid)), score), prior)
            }
            if (exact != null) consider(terrain.copy(cells = exact))
            if (mode == SolveMode.DEEP && exact == null) {
                val flipped = transposeBool(best.obstacles, best.rows, best.cols)
                if (best.rows != best.cols || !flipped.contentEquals(best.obstacles)) {
                    val other = FlowerHybrid.solveMultiRecipeFlowerLayout(
                        params.copy(rows = best.cols, cols = best.rows, obstacles = flipped),
                        expanded = true,
                    )
                    consider(terrain.copy(cells = transposeList(other.cells, best.cols, best.rows)))
                } else if (best.totalUsed > 160) {
                    val exp = FlowerHybrid.solveMultiRecipeFlowerLayout(params, expanded = true)
                    consider(Field(exp.rows, exp.cols, exp.cells, exp.obstacles, exp.boundaryMode))
                }
                refine()
            }
            return best
        }

        if (mode == SolveMode.QUICK || best.totalUsed == 0) return best
        val fit: (Int) -> Int = { side -> side.coerceIn(CUSTOM_GARDEN_MIN_SIZE, CUSTOM_GARDEN_MAX_SIZE) }
        val compact = params.copy(
            spaceMode = SpaceMode.CUSTOM,
            rows = fit(best.rows),
            cols = fit(best.cols),
            obstacles = null,
            boundaryMode = BoundaryMode.OPEN_GRASS,
        )
        val initial = best
        if (initial.totalUsed > 160 || initial.totalUnused > 160) {
            val exp = FlowerHybrid.solveMultiRecipeFlowerLayout(params, expanded = true)
            consider(Field(exp.rows, exp.cols, exp.cells, exp.obstacles, exp.boundaryMode))
        }
        val compactSol = FlowerHybrid.solveMultiRecipeFlowerLayout(compact)
        consider(Field(compactSol.rows, compactSol.cols, compactSol.cells, compactSol.obstacles, compactSol.boundaryMode))
        if (params.quantityMode == QuantityMode.FIXED_PAIR && initial.totalUsed <= 160 &&
            initial.parentColors.any { (initial.unusedByColor[it] ?: 0) >= 3 }
        ) {
            val adjusted = HashMap(params.colorCounts)
            for (c in initial.parentColors) {
                val used = initial.usedByColor[c] ?: 0
                if (used > 0) adjusted[c] = used + (initial.unusedByColor[c] ?: 0) / 3
            }
            val adjSol = FlowerHybrid.solveMultiRecipeFlowerLayout(compact.copy(colorCounts = adjusted))
            consider(Field(adjSol.rows, adjSol.cols, adjSol.cells, adjSol.obstacles, adjSol.boundaryMode))
        }
        refine()
        return best
    }
}
