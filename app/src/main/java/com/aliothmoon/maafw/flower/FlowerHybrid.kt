package com.aliothmoon.maafw.flower

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

/**
 * 花朵杂交网格评估、拓扑分析与多配方统一求解引擎（对应上游 `flowerHybrid.ts`）。
 *
 * 排阵模型（#965）：
 * - 每株花与周围 8 格（含斜角）同花系亲本配对；
 * - 出苗优先使用上下左右 4 格空位；四向全堵时兜底使用四个斜角空位；
 *   仅当周围 8 格均无有效空位时记为受阻（不发起判定，但仍可作为邻株的配对亲本）。
 */
object FlowerHybrid {

    // 前 4 个为正交方向（低 4 位），后 4 个为斜角方向（高 4 位）
    internal val NEIGHBOR_DR8 = intArrayOf(-1, 0, 0, 1, -1, -1, 1, 1)
    internal val NEIGHBOR_DC8 = intArrayOf(0, -1, 1, 0, -1, 1, -1, 1)

    internal val SPAWN_COUNT = IntArray(256).apply {
        for (mask in 1 until 256) this[mask] = this[mask shr 1] + (mask and 1)
    }

    internal const val MULTI_SEARCH_SIDE = 28
    internal const val EXPANDED_SEARCH_SIDE = 48
    internal fun customSide(side: Int): Int = side.coerceIn(CUSTOM_GARDEN_MIN_SIZE, CUSTOM_GARDEN_MAX_SIZE)

    /**
     * PR #1638：开放草地外仍有出苗位，仅不限空间的无障碍自动阵型可按实际花株占地外接框判断是否在 15×15 自动摆放上限内。
     */
    fun canTrimForPlacement(
        spaceMode: SpaceMode,
        boundaryMode: BoundaryMode,
        obstacleCount: Int,
        boundingBoxRows: Int,
        boundingBoxCols: Int,
    ): Boolean =
        spaceMode == SpaceMode.UNBOUNDED &&
            boundaryMode == BoundaryMode.OPEN_GRASS &&
            obstacleCount == 0 &&
            boundingBoxRows > 0 &&
            boundingBoxCols > 0 &&
            max(boundingBoxRows, boundingBoxCols) <= MAX_PLACEMENT_SIDE

    fun canTrimForPlacement(
        spaceMode: SpaceMode,
        boundaryMode: BoundaryMode,
        evaluation: GardenEvaluation,
    ): Boolean = canTrimForPlacement(
        spaceMode = spaceMode,
        boundaryMode = boundaryMode,
        obstacleCount = evaluation.obstacleCount,
        boundingBoxRows = evaluation.boundingBoxRows,
        boundingBoxCols = evaluation.boundingBoxCols,
    )

    internal fun preferredSpawnMask(empty: Int): Int = if ((empty and 15) != 0) (empty and 15) else empty

    internal inline fun resolveSpawnMask(r: Int, c: Int, isEmpty: (Int, Int) -> Boolean): Int {
        var mask = 0
        for (di in 0 until 8) {
            if (isEmpty(r + NEIGHBOR_DR8[di], c + NEIGHBOR_DC8[di])) mask = mask or (1 shl di)
        }
        return preferredSpawnMask(mask)
    }

    internal fun findMatchingRecipes(
        a: FlowerPlantCell,
        b: FlowerPlantCell,
        trialRoute: String? = null,
    ): List<FlowerRecipe> {
        if (a.family != b.family) return emptyList()
        val trial = FlowerCatalog.trialRecipe(trialRoute)
        if (trial != null && trial.family == a.family &&
            ((a.color == trial.parentA && b.color == trial.parentB) ||
                (a.color == trial.parentB && b.color == trial.parentA))
        ) {
            return listOf(trial)
        }
        return FlowerCatalog.RECIPES.filter { r ->
            r.family == a.family &&
                ((r.parentA == a.color && r.parentB == b.color) ||
                    (r.parentA == b.color && r.parentB == a.color))
        }
    }


    /** 计算整块花田的杂交判定次数、串色副产物与产出分布。 */
    fun evaluateGarden(
        rows: Int,
        cols: Int,
        cells: List<FlowerPlantCell?>,
        options: GardenEvaluationOptions = GardenEvaluationOptions(),
    ): GardenEvaluation = FlowerHybridGenetics.evaluateGarden(rows, cols, cells, options)

    /** 估算当前阵型在给定参考概率、杂交模型（M3/M1）与浇水加成下的次日产出期望、克隆量与品质分布。 */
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
    ): YieldEstimate = FlowerHybridGenetics.estimateYieldDistribution(
        rows = rows,
        cols = cols,
        cells = cells,
        options = options,
        baseRate = baseRate,
        guestWaterCount = guestWaterCount,
        npcWaterCount = npcWaterCount,
        seed = seed,
        sampleCount = sampleCount,
        newColorShare = newColorShare,
    )

    fun isBetterScore(
        a: CandidateScore,
        b: CandidateScore,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
    ): Boolean = FlowerEmpiricalEval.isBetterScore(a, b, strictNoByproduct, objective)

    internal class FastMultiEvalContext(
        val rows: Int,
        val cols: Int,
        val openGrass: Boolean,
        val numColors: Int,
        val stride: Int,
        val pairRel: ByteArray,
        val pairRanks: IntArray,
        val rankCount: Int,
        val breedingModel: BreedingModel,
        val newColorShare: Double,
        val buf: FlowerEmpiricalEval.EmpiricalEvalBuffers,
    )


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
    ): FastMultiEvalContext = FlowerHybridGenetics.createFastMultiEvalContext(
        rows = rows,
        cols = cols,
        openGrass = openGrass,
        family = family,
        parentColors = parentColors,
        targetColorSet = targetColorSet,
        effectiveRate = effectiveRate,
        targetRanks = targetRanks,
        trialRoute = trialRoute,
        breedingModel = breedingModel,
        newColorShare = newColorShare,
    )

    internal fun fastEvaluateMultiGrid(
        grid: ByteArray,
        ctx: FastMultiEvalContext,
        rankChecks: IntArray? = if (ctx.rankCount > 1) IntArray(ctx.rankCount) else null,
    ): CandidateScore = FlowerEmpiricalEval.fastEvaluateMultiGrid(grid, ctx, rankChecks)

    /** 分析多条目标配方的亲本连接拓扑（单配方 / 星形 / 链式 / 非连通） */
    fun getMultiRecipeTopology(recipes: List<FlowerRecipe>): MultiRecipeTopology {
        if (recipes.isEmpty()) return MultiRecipeTopology(MultiRecipeTopologyKind.SINGLE, null, emptyList(), emptyList())
        val targetColors = recipes.map { it.result }.distinct()
        if (recipes.size == 1) {
            val r = recipes[0]
            val parents = if (r.parentA == r.parentB) listOf(r.parentA) else listOf(r.parentA, r.parentB)
            return MultiRecipeTopology(MultiRecipeTopologyKind.SINGLE, null, parents, targetColors)
        }

        val degree = LinkedHashMap<FlowerColorId, Int>()
        val adj = LinkedHashMap<FlowerColorId, MutableSet<FlowerColorId>>()
        fun addNode(c: FlowerColorId) {
            adj.getOrPut(c) { LinkedHashSet() }
            degree[c] = (degree[c] ?: 0) + 1
        }
        for (r in recipes) {
            addNode(r.parentA)
            if (r.parentB != r.parentA) {
                addNode(r.parentB)
                adj[r.parentA]!!.add(r.parentB)
                adj[r.parentB]!!.add(r.parentA)
            }
        }

        val parentColors = adj.keys.sortedByDescending { degree[it] ?: 0 }
        val hasSelfCross = recipes.any { it.parentA == it.parentB }
        if (!hasSelfCross) {
            for (hub in parentColors) {
                if (recipes.all { it.parentA == hub || it.parentB == hub }) {
                    return MultiRecipeTopology(
                        kind = MultiRecipeTopologyKind.STAR,
                        hubColor = hub,
                        parentColors = listOf(hub) + parentColors.filter { it != hub },
                        targetColors = targetColors,
                    )
                }
            }
        }

        val visited = HashSet<FlowerColorId>()
        val queue = ArrayDeque<FlowerColorId>()
        queue.addLast(parentColors[0])
        visited.add(parentColors[0])
        while (queue.isNotEmpty()) {
            val cur = queue.removeFirst()
            for (next in adj[cur].orEmpty()) {
                if (visited.add(next)) queue.addLast(next)
            }
        }
        return MultiRecipeTopology(
            kind = if (visited.size == parentColors.size) MultiRecipeTopologyKind.CHAIN else MultiRecipeTopologyKind.DISCONNECTED,
            hubColor = null,
            parentColors = parentColors,
            targetColors = targetColors,
        )
    }

    /** 判断候选配方能否加入当前已选配方集合并保持亲本连通 */
    fun canToggleMultiRecipe(selectedRecipes: List<FlowerRecipe>, candidate: FlowerRecipe): Boolean {
        if (selectedRecipes.isEmpty()) return true
        if (selectedRecipes.any { it.id == candidate.id }) {
            if (selectedRecipes.size <= 1) return false
            val remaining = selectedRecipes.filter { it.id != candidate.id }
            return getMultiRecipeTopology(remaining).kind != MultiRecipeTopologyKind.DISCONNECTED
        }
        if (selectedRecipes[0].family != candidate.family) return false
        val parentSet = HashSet<FlowerColorId>()
        for (r in selectedRecipes) {
            parentSet.add(r.parentA)
            parentSet.add(r.parentB)
        }
        return candidate.parentA in parentSet || candidate.parentB in parentSet
    }

    fun getMultiRecipeByproductColors(recipes: List<FlowerRecipe>, trialRoute: String? = null): List<FlowerColorId> {
        if (recipes.isEmpty()) return emptyList()
        val family = recipes[0].family
        val targetSet = recipes.map { it.result }.toSet()
        val parents = recipes.flatMap { listOf(it.parentA, it.parentB) }.distinct()
        val candidate = FlowerCatalog.trialRecipe(trialRoute)
        val possible = if (candidate != null && candidate.family == family) {
            FlowerCatalog.RECIPES.filterNot { r ->
                r.family == family &&
                    ((r.parentA == candidate.parentA && r.parentB == candidate.parentB) ||
                        (r.parentA == candidate.parentB && r.parentB == candidate.parentA))
            } + candidate
        } else {
            FlowerCatalog.RECIPES
        }
        val byproducts = LinkedHashSet<FlowerColorId>()
        for (i in parents.indices) {
            for (j in i until parents.size) {
                val c1 = parents[i]
                val c2 = parents[j]
                for (r in possible) {
                    if (r.family == family &&
                        ((r.parentA == c1 && r.parentB == c2) || (r.parentA == c2 && r.parentB == c1)) &&
                        r.result !in targetSet
                    ) {
                        byproducts.add(r.result)
                    }
                }
            }
        }
        return byproducts.toList()
    }

    fun minimumFlowerParents(recipes: List<FlowerRecipe>): Int {
        val parents = HashSet<FlowerColorId>()
        val selfCrosses = HashSet<FlowerColorId>()
        for (r in recipes) {
            parents.add(r.parentA)
            parents.add(r.parentB)
            if (r.parentA == r.parentB) selfCrosses.add(r.parentA)
        }
        return parents.size + selfCrosses.size
    }

    data class BudgetedParams(
        val params: SolveMultiRecipeParams,
        val insufficient: Boolean,
    )

    fun flowerBudget(input: SolveMultiRecipeParams): BudgetedParams {
        val quantityMode = if (input.spaceMode == SpaceMode.UNBOUNDED && input.quantityMode == QuantityMode.UNLIMITED) {
            QuantityMode.FIXED_PAIR
        } else {
            input.quantityMode
        }
        val totalCount = input.totalCount.coerceAtLeast(0)
        val parentColors = getMultiRecipeTopology(input.recipes).parentColors
        val colorCounts = LinkedHashMap<FlowerColorId, Int>()
        for (color in parentColors) {
            colorCounts[color] = (input.colorCounts[color] ?: 4).coerceAtLeast(0)
        }
        val recipes = if (quantityMode == QuantityMode.FIXED_PAIR) {
            input.recipes.filter { r ->
                if (r.parentA == r.parentB) (colorCounts[r.parentA] ?: 0) >= 2
                else (colorCounts[r.parentA] ?: 0) > 0 && (colorCounts[r.parentB] ?: 0) > 0
            }
        } else {
            input.recipes
        }
        val insufficient = quantityMode == QuantityMode.AUTO_SPLIT && totalCount < minimumFlowerParents(recipes)
        return BudgetedParams(
            params = input.copy(
                quantityMode = quantityMode,
                totalCount = totalCount,
                colorCounts = colorCounts,
                recipes = recipes,
            ),
            insufficient = insufficient,
        )
    }

    data class LayoutSummary(
        val parentColors: List<FlowerColorId>,
        val usedByColor: Map<FlowerColorId, Int>,
        val unusedByColor: Map<FlowerColorId, Int>,
        val totalUsed: Int,
        val totalUnused: Int,
        val bestSplitByColor: Map<FlowerColorId, Int>?,
    )

    fun summarizeFlowerLayout(params: SolveMultiRecipeParams, cells: List<FlowerPlantCell?>): LayoutSummary {
        val parentColors = getMultiRecipeTopology(params.recipes).parentColors
        val usedByColor = LinkedHashMap<FlowerColorId, Int>()
        val unusedByColor = LinkedHashMap<FlowerColorId, Int>()
        for (c in parentColors) usedByColor[c] = 0
        var totalUsed = 0
        for (cell in cells) {
            if (cell == null) continue
            usedByColor[cell.color] = (usedByColor[cell.color] ?: 0) + 1
            totalUsed++
        }
        val auto = params.quantityMode == QuantityMode.AUTO_SPLIT
        var totalUnused = if (auto) params.totalCount - totalUsed else 0
        for (c in parentColors) {
            val remaining = if (params.quantityMode == QuantityMode.FIXED_PAIR) {
                (params.colorCounts[c] ?: 4) - (usedByColor[c] ?: 0)
            } else {
                0
            }
            unusedByColor[c] = remaining
            totalUnused += remaining
        }
        return LayoutSummary(
            parentColors = parentColors,
            usedByColor = usedByColor,
            unusedByColor = unusedByColor,
            totalUsed = totalUsed,
            totalUnused = totalUnused,
            bestSplitByColor = if (auto) LinkedHashMap(usedByColor) else null,
        )
    }

    /** 多配方 / 单配方统一快速阵型求解器 */
    fun solveMultiRecipeFlowerLayout(
        input: SolveMultiRecipeParams,
        expanded: Boolean = false,
    ): SolveMultiRecipeResult = FlowerHybridPlanner.solveMultiRecipeFlowerLayout(input, expanded)
}
