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

    private const val MULTI_SEARCH_SIDE = 28
    private const val EXPANDED_SEARCH_SIDE = 48

    internal fun customSide(side: Int): Int = side.coerceIn(CUSTOM_GARDEN_MIN_SIZE, CUSTOM_GARDEN_MAX_SIZE)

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

    internal class SlotBuffer(size: Int, rate: Double) {
        val rate: Double = rate.coerceIn(0.005, 0.95)
        val total = IntArray(size)
        val target = IntArray(size)
        val touched = IntArray(size)
        val totalByDegree = IntArray(5)
        val targetByDegree = IntArray(5)
        val dp = DoubleArray(57)
        val reduced = IntArray(5)
        val cache = HashMap<Long, Double>(1024)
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

    internal class FastMultiEvalContext(
        val rows: Int,
        val cols: Int,
        val openGrass: Boolean,
        val numColors: Int,
        val stride: Int,
        val pairRel: ByteArray,
        val pairRanks: IntArray,
        val rankCount: Int,
        val neighborRanks: IntArray,
        val padCols: Int,
        val slots: SlotBuffer,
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

    private fun sampleLargeGarden(indices: List<Int>, area: Int, trialsPerCell: Int, pass: Int): List<Int> {
        val limit = max(1, 1_200_000 / max(1, area * trialsPerCell))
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

    private fun solveMultiColorOnCanvas(
        ctx: FastMultiEvalContext,
        obstacles: BooleanArray,
        quantityMode: QuantityMode,
        perColorBudget: IntArray,
        totalBudget: Int,
        strictNoByproduct: Boolean,
        objective: SolveObjective,
        expanded: Boolean,
        balancedGrid: ByteArray? = null,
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
            axisMode: Int, // 0=col, 1=row, 2=diag, 3=interleave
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

        val candidates = ArrayList<ByteArray>()
        if (balancedGrid != null) candidates.add(balancedGrid)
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

        return globalBestGrid to globalBestScore
    }

    /** 多配方 / 单配方统一快速阵型求解器 */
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
        val perColorBudget = IntArray(parentColors.size) { params.colorCounts[parentColors[it]] ?: 4 }
        val targetTotal = if (params.quantityMode == QuantityMode.AUTO_SPLIT) params.totalCount else perColorBudget.sum()

        val openGrass = if (unbounded) true else params.boundaryMode == BoundaryMode.OPEN_GRASS
        val byproductRisks = getMultiRecipeByproductColors(recipes, recipes.firstOrNull()?.id)
        val needsSparse = params.strictNoByproduct && byproductRisks.isNotEmpty()
        val areaFactor = when {
            needsSparse -> 2.6
            params.objective == SolveObjective.MAX_EXPECTED -> 2.2
            else -> 1.8
        }
        val maxSide = if (expanded) EXPANDED_SEARCH_SIDE else MULTI_SEARCH_SIDE
        val baseSide = min(maxSide, ceil(sqrt(targetTotal * areaFactor)).toInt() + 3)
        val workRows = if (unbounded) max(6, baseSide) else customSide(params.rows)
        val workCols = if (unbounded) max(7, baseSide) else customSide(params.cols)
        val workObstacles = if (unbounded) {
            BooleanArray(workRows * workCols)
        } else {
            BooleanArray(workRows * workCols) { params.obstacles?.getOrNull(it) == true }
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
        )

        val balancedGrid = if (ctx.rankCount > 1) {
            val balCtx = FastMultiEvalContext(
                ctx.rows, ctx.cols, ctx.openGrass, ctx.numColors, ctx.stride,
                ctx.pairRel, ctx.pairRanks, 1, ctx.neighborRanks, ctx.padCols,
                SlotBuffer((ctx.rows + 2) * ctx.padCols, params.effectiveRate),
            )
            solveMultiColorOnCanvas(
                balCtx, workObstacles, params.quantityMode, perColorBudget, targetTotal,
                params.strictNoByproduct, params.objective, expanded, null,
            ).first
        } else {
            null
        }

        val (solGrid, _) = solveMultiColorOnCanvas(
            ctx, workObstacles, params.quantityMode, perColorBudget, targetTotal,
            params.strictNoByproduct, params.objective, expanded, balancedGrid,
        )

        val outRows: Int
        val outCols: Int
        val outCells: List<FlowerPlantCell?>
        val outObstacles: BooleanArray

        if (unbounded) {
            var minR = workRows
            var maxR = -1
            var minC = workCols
            var maxC = -1
            for (r in 0 until workRows) {
                for (c in 0 until workCols) {
                    if (solGrid[r * workCols + c] > 0) {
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
                        val v = solGrid[r * workCols + c].toInt()
                        if (v in 1..parentColors.size) {
                            arr[(r - minR + padTop) * outCols + (c - minC + padLeft)] =
                                FlowerPlantCell(params.family, parentColors[v - 1])
                        }
                    }
                }
            }
            outCells = arr.toList()
        } else {
            outRows = workRows
            outCols = workCols
            outObstacles = workObstacles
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
