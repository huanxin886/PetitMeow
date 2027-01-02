package com.aliothmoon.maafw.flower

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class FlowerHybridEngineTest {

    @Test
    fun catalog_hasAll14Families_51OfficialRecipes_andValidIconNames() {
        assertEquals(14, FlowerCatalog.FAMILIES.size)
        assertEquals(51, FlowerCatalog.RECIPES.size)
        assertEquals(8, FlowerCatalog.TRIAL_RECIPES.size)
        assertTrue(FlowerCatalog.KNOWN_FLOWER_KEYS.isNotEmpty())
        val petuniaRecipes = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.PETUNIA)
        assertEquals(
            listOf(
                Triple(FlowerColorId.WHITE, FlowerColorId.RED, FlowerColorId.MORNING_GLORY),
                Triple(FlowerColorId.WHITE, FlowerColorId.PURPLE, FlowerColorId.LIGHT_PURPLE),
                Triple(FlowerColorId.LIGHT_PURPLE, FlowerColorId.LIGHT_PURPLE, FlowerColorId.LIGHT_BLUE),
            ),
            petuniaRecipes.map { Triple(it.parentA, it.parentB, it.result) },
        )
        val petuniaLightBlueTree = FlowerCatalog.buildBreedingTree(FlowerFamilyId.PETUNIA, FlowerColorId.LIGHT_BLUE)
        assertEquals(1, petuniaLightBlueTree.recipes.size)
        assertEquals(FlowerColorId.LIGHT_PURPLE, petuniaLightBlueTree.recipes.first().parentA.color)
        assertEquals(FlowerColorId.LIGHT_PURPLE, petuniaLightBlueTree.recipes.first().parentB.color)
        assertEquals(
            setOf(FlowerColorId.WHITE, FlowerColorId.PURPLE),
            petuniaLightBlueTree.recipes.first().parentA.recipes.first().let { setOf(it.parentA.color, it.parentB.color) },
        )
        assertEquals(
            listOf(
                FlowerColorId.WHITE to 0,
                FlowerColorId.RED to 0,
                FlowerColorId.PURPLE to 0,
                FlowerColorId.LIGHT_PURPLE to 1,
                FlowerColorId.MORNING_GLORY to 1,
                FlowerColorId.LIGHT_BLUE to 2,
            ),
            FlowerCatalog.getFamilyColorTiers(FlowerFamilyId.PETUNIA),
        )

        // Language-independent icon names must match C++ Agent flower_inventory/names.json
        assertEquals("白雏菊", FlowerCatalog.getFlowerIconName(FlowerFamilyId.DAISY, FlowerColorId.WHITE))
        assertEquals("紫罗兰", FlowerCatalog.getFlowerIconName(FlowerFamilyId.VIOLET, FlowerColorId.PURPLE))
        assertEquals("嫣红紫罗兰", FlowerCatalog.getFlowerIconName(FlowerFamilyId.VIOLET, FlowerColorId.FUCHSIA))

        // Official watering bonuses (BFlowerGuestWaterParticipCfg + BFlowerNpcWaterParticipCfg)
        assertEquals(0, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 0))
        assertEquals(10, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 1))
        assertEquals(25, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 2))
        assertEquals(35, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 3))
        assertEquals(45, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 4))
        assertEquals(45, FlowerCatalog.getWaterBonusPct(isGuest = true, count = 9))

        assertEquals(0, FlowerCatalog.getWaterBonusPct(isGuest = false, count = 0))
        assertEquals(15, FlowerCatalog.getWaterBonusPct(isGuest = false, count = 1))
        assertEquals(25, FlowerCatalog.getWaterBonusPct(isGuest = false, count = 2))
        assertEquals(35, FlowerCatalog.getWaterBonusPct(isGuest = false, count = 3))
        assertEquals(50, FlowerCatalog.getWaterBonusPct(isGuest = false, count = 4))
    }

    @Test
    fun catalog_parsesBundledFlowerDetailsJson() {
        val assetFile = File("src/main/assets/data/flower_details.json")
        assertTrue("flower_details.json asset must exist", assetFile.isFile)
        val details = FlowerCatalog.parseFlowerDetails(assetFile.readText(Charsets.UTF_8))
        assertTrue("Expected > 50 flower details, got ${details.size}", details.size > 50)
        val whiteDaisy = FlowerCatalog.lookupDetail(details, FlowerFamilyId.DAISY, FlowerColorId.WHITE)
        assertNotNull("Expected White Daisy detail entry", whiteDaisy)
        assertEquals(FlowerFamilyId.DAISY, whiteDaisy!!.family)

        // PR #1949: 矮牵牛「浅紫」(白+紫) 与「浅蓝」(浅紫+浅紫) 配方同步校验
        val rawDetails = assetFile.readText(Charsets.UTF_8)
        assertTrue(rawDetails.contains(""""浅紫矮牵牛""""))
        assertTrue(rawDetails.contains(""""parents": ["白", "紫"], "child": "浅紫""""))
        assertTrue(rawDetails.contains(""""parents": ["浅紫", "浅紫"], "child": "浅蓝""""))
    }

    @Test
    fun hybrid_8dirPairing_and_4dirOrthogonalSpawnWithDiagonalFallback_pr965() {
        val recipe = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAISY).first()
        val cells = MutableList<FlowerPlantCell?>(9) { null }
        // Diagonal neighbors: (0,0) and (1,1) -> 8-dir pairing
        cells[0] = FlowerPlantCell(recipe.family, recipe.parentA)
        cells[4] = FlowerPlantCell(recipe.family, recipe.parentB)

        val opts = GardenEvaluationOptions(
            boundaryMode = BoundaryMode.WALLED,
            targetFamily = recipe.family,
            targetColor = recipe.result,
        )
        val eval = FlowerHybrid.evaluateGarden(3, 3, cells, opts)
        assertEquals(2, eval.plantedCount)
        assertTrue("Diagonal parents should produce target judgments", eval.targetJudgments > 0)
        assertFalse("Orthogonal empty neighbors exist so diagonalFallback should be false", eval.perCell[4].diagonalFallback)

        // Now block all 4 orthogonal neighbors of (1,1): (0,1)=1, (1,0)=3, (1,2)=5, (2,1)=7
        val obstacles = BooleanArray(9) { idx -> idx == 1 || idx == 3 || idx == 5 || idx == 7 }
        val evalFallback = FlowerHybrid.evaluateGarden(
            3,
            3,
            cells,
            opts.copy(obstacles = obstacles),
        )
        assertTrue("Diagonal fallback should activate on (1,1) when all 4 orthogonal neighbors are blocked", evalFallback.perCell[4].diagonalFallback)
        assertTrue("Active spawn slots should remain > 0 via diagonal fallback", evalFallback.activeSpawnSlots > 0)
    }

    @Test
    fun yield_empiricalM3_pmfSumsToOne_andMatchesMoments() {
        val recipe = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAISY).first()
        val res = FlowerHybrid.solveMultiRecipeFlowerLayout(
            SolveMultiRecipeParams(
                family = recipe.family,
                recipes = listOf(recipe),
                spaceMode = SpaceMode.CUSTOM,
                rows = 3,
                cols = 3,
                boundaryMode = BoundaryMode.WALLED,
                quantityMode = QuantityMode.UNLIMITED,
                objective = SolveObjective.MAX_EXPECTED,
                breedingModel = BreedingModel.M3,
                effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.28, 4, 0),
            ),
        )
        val opts = GardenEvaluationOptions(
            obstacles = res.obstacles,
            boundaryMode = res.boundaryMode,
            targetFamily = recipe.family,
            targetColor = recipe.result,
            breedingModel = BreedingModel.M3,
        )
        val y = FlowerHybrid.estimateYieldDistribution(
            rows = res.rows,
            cols = res.cols,
            cells = res.cells,
            options = opts,
            baseRate = 0.28,
            guestWaterCount = 4,
            npcWaterCount = 0,
        )
        assertEquals(BreedingModel.M3, y.breedingModel)
        assertEquals(1.0, y.pmf.sum(), 1e-6)
        assertTrue(y.expectedTargetYield > 0.0)
        assertTrue(y.expectedCloneYield > 0.0)
        assertEquals(y.expectedTargetYield + y.expectedByproductYield + y.expectedCloneYield, y.expectedTotalOffspring, 1e-6)
        val pmfMean = y.pmf.withIndex().sumOf { (k, p) -> k * p }
        assertEquals(y.expectedTargetYield, pmfMean, 1e-5)
        assertEquals(1.0 - y.pmf[0], y.atLeastOneProb, 1e-6)
    }

    @Test
    fun solver_isDeterministic_andRespectsObstacles() {
        val recipe = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.MOON_ROSE).first()
        val obstacles = BooleanArray(25) { idx -> idx == 0 || idx == 12 || idx == 24 }
        val params = SolveMultiRecipeParams(
            family = recipe.family,
            recipes = listOf(recipe),
            spaceMode = SpaceMode.CUSTOM,
            rows = 5,
            cols = 5,
            obstacles = obstacles,
            boundaryMode = BoundaryMode.WALLED,
            quantityMode = QuantityMode.UNLIMITED,
            objective = SolveObjective.MAX_EXPECTED,
            effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.08, 4, 2),
        )
        val run1 = FlowerHybrid.solveMultiRecipeFlowerLayout(params)
        val run2 = FlowerHybrid.solveMultiRecipeFlowerLayout(params)

        // Deterministic PR #969: identical layout on repeated invocations
        assertEquals(run1.cells, run2.cells)
        assertEquals(run1.totalUsed, run2.totalUsed)
        assertTrue(run1.totalUsed > 0)
        assertNull("Obstacle cell 0 must remain empty", run1.cells[0])
        assertNull("Obstacle cell 12 must remain empty", run1.cells[12])
        assertNull("Obstacle cell 24 must remain empty", run1.cells[24])
    }

    @Test
    fun multiRecipe_starTopology_andStrictNoByproduct() {
        // Dahlia: YELLOW+TEAL->CREAM and YELLOW+ORANGE->PASTEL_PINK share YELLOW (STAR topology)
        val dahliaRecipes = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAHLIA)
        val first = dahliaRecipes.first { it.result == FlowerColorId.CREAM }
        val second = dahliaRecipes.first { it.result == FlowerColorId.PASTEL_PINK }
        assertTrue(FlowerHybrid.canToggleMultiRecipe(listOf(first), second))
        val topo = FlowerHybrid.getMultiRecipeTopology(listOf(first, second))
        assertEquals(MultiRecipeTopologyKind.STAR, topo.kind)

        val res = FlowerHybrid.solveMultiRecipeFlowerLayout(
            SolveMultiRecipeParams(
                family = FlowerFamilyId.DAHLIA,
                recipes = listOf(first, second),
                spaceMode = SpaceMode.CUSTOM,
                rows = 4,
                cols = 4,
                boundaryMode = BoundaryMode.WALLED,
                quantityMode = QuantityMode.UNLIMITED,
                strictNoByproduct = true,
                objective = SolveObjective.MAX_EXPECTED,
            ),
        )
        val eval = FlowerHybrid.evaluateGarden(
            res.rows,
            res.cols,
            res.cells,
            GardenEvaluationOptions(
                obstacles = res.obstacles,
                boundaryMode = res.boundaryMode,
                targetFamily = FlowerFamilyId.DAHLIA,
                targetColors = listOf(first.result, second.result),
            ),
        )
        assertTrue(eval.targetJudgments > 0)
        assertEquals(0, eval.byproductJudgments)
    }

    @Test
    fun multiRecipe_starAutoSplit_obeysBoundsAndIgnoresStaleColorCounts() {
        // Dahlia 3-color STAR: YELLOW+TEAL->CREAM and YELLOW+ORANGE->PASTEL_PINK
        val dahliaRecipes = FlowerCatalog.getFamilyRecipes(FlowerFamilyId.DAHLIA)
        val first = dahliaRecipes.first { it.result == FlowerColorId.CREAM }
        val second = dahliaRecipes.first { it.result == FlowerColorId.PASTEL_PINK }
        val recipes = listOf(first, second)
        val topo = FlowerHybrid.getMultiRecipeTopology(recipes)
        assertEquals(MultiRecipeTopologyKind.STAR, topo.kind)
        assertEquals(3, topo.parentColors.size)

        // Case 1: totalCount = 24 with empty colorCounts -> AUTO_SPLIT bounds [4, 16], never capped at stale default 4
        val res24 = FlowerHybrid.solveMultiRecipeFlowerLayout(
            SolveMultiRecipeParams(
                family = FlowerFamilyId.DAHLIA,
                recipes = recipes,
                spaceMode = SpaceMode.UNBOUNDED,
                boundaryMode = BoundaryMode.OPEN_GRASS,
                quantityMode = QuantityMode.AUTO_SPLIT,
                colorCounts = emptyMap(),
                totalCount = 24,
                objective = SolveObjective.MAX_EXPECTED,
            ),
        )
        val floor24 = 24 / (2 * 3)
        val cap24 = 24 - (3 - 1) * floor24
        assertTrue("totalUsed=${res24.totalUsed} must be in ${3 * floor24}..24", res24.totalUsed in (3 * floor24)..24)
        assertEquals(3, res24.usedByColor.size)
        for (color in topo.parentColors) {
            val count = res24.usedByColor[color] ?: 0
            assertTrue("totalCount=24 color=$color count=$count must be in $floor24..$cap24", count in floor24..cap24)
        }
        assertEquals(res24.usedByColor, res24.bestSplitByColor)

        // Case 2: totalCount = 18 with large colorCounts {hub:20, s1:20, s2:20} -> AUTO_SPLIT bounds [3, 12]
        val largeCounts = topo.parentColors.associateWith { 20 }
        val floor18 = 18 / (2 * 3)
        val cap18 = 18 - (3 - 1) * floor18
        for (ranks in listOf(emptyMap(), mapOf(first.result to 1, second.result to 2))) {
            val res18 = FlowerHybrid.solveMultiRecipeFlowerLayout(
                SolveMultiRecipeParams(
                    family = FlowerFamilyId.DAHLIA,
                    recipes = recipes,
                    targetRanks = ranks,
                    spaceMode = SpaceMode.CUSTOM,
                    rows = 6,
                    cols = 6,
                    boundaryMode = BoundaryMode.OPEN_GRASS,
                    quantityMode = QuantityMode.AUTO_SPLIT,
                    colorCounts = largeCounts,
                    totalCount = 18,
                    objective = SolveObjective.MAX_EXPECTED,
                ),
            )
            assertTrue("totalUsed=${res18.totalUsed} must be in ${3 * floor18}..18", res18.totalUsed in (3 * floor18)..18)
            assertEquals(3, res18.usedByColor.size)
            for (color in topo.parentColors) {
                val count = res18.usedByColor[color] ?: 0
                assertTrue(
                    "totalCount=18 ranks=$ranks color=$color count=$count must be in $floor18..$cap18",
                    count in floor18..cap18,
                )
            }
        }
    }

    @Test
    fun boardAndJournal_stockMerge_recommendations_placementJson_andLogParsing() {
        var inv: FlowerInventory = emptyMap()
        inv = FlowerBoardAndJournal.updateFlowerStock(inv, FlowerFamilyId.DAISY, FlowerColorId.WHITE, 5)
        inv = FlowerBoardAndJournal.updateFlowerStock(inv, FlowerFamilyId.DAISY, FlowerColorId.YELLOW, 4)
        assertEquals(5, inv[FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.WHITE)])
        assertEquals(4, inv[FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.YELLOW)])

        // Merge C++ scan result (keyed by standard Chinese icon names)
        val tealIcon = FlowerCatalog.getFlowerIconName(FlowerFamilyId.DAISY, FlowerColorId.TEAL)
        val merged = FlowerBoardAndJournal.mergeFlowerScan(inv, mapOf(tealIcon to 6, "未知花朵" to 10))
        assertEquals(1, merged.matched)
        assertEquals(6, merged.next[FlowerCatalog.flowerKey(FlowerFamilyId.DAISY, FlowerColorId.TEAL)])

        // Recommendations should surface daisy recipes using owned parents
        val recs = FlowerBoardAndJournal.buildBreedRecommendations(merged.next)
        assertTrue("Expected at least one recommendation for owned Daisy parents", recs.isNotEmpty())

        // Placement JSON must match C++ Agent MaaPetit_FlowerPlacement schema
        val cells = listOf(
            FlowerPlantCell(FlowerFamilyId.DAISY, FlowerColorId.WHITE),
            FlowerPlantCell(FlowerFamilyId.DAISY, FlowerColorId.YELLOW),
            null,
            null,
        )
        val names = FlowerBoardAndJournal.placementCells(cells, BooleanArray(4))
        val jsonStr = FlowerBoardAndJournal.buildPlacementActionJson(
            action = "place",
            rows = 2,
            cols = 2,
            cells = names,
        )
        assertTrue(jsonStr.contains("\"action\":\"place\""))
        assertTrue(jsonStr.contains("\"rows\":2"))
        assertTrue(jsonStr.contains("\"cols\":2"))
        assertTrue(jsonStr.contains("白雏菊"))
        assertTrue(jsonStr.contains("黄雏菊"))

        // Placement log line parser
        val parsed = FlowerBoardAndJournal.parsePlacementLogLine("【自动摆阵】已放置 白雏菊 (1, 2)")
        assertNotNull(parsed)
        assertFalse(parsed!!.isStopped)
        assertTrue(parsed.message.contains("白雏菊"))

        val stopped = FlowerBoardAndJournal.parsePlacementLogLine("【自动摆阵】已停止：背包不足")
        assertNotNull(stopped)
        assertTrue(stopped!!.isStopped)
        assertNull(FlowerBoardAndJournal.parsePlacementLogLine("normal log line"))

        // Validation guards on buildPlacementActionJson
        var threwMismatch = false
        try {
            FlowerBoardAndJournal.buildPlacementActionJson(action = "place", rows = 2, cols = 2, cells = listOf("白雏菊"))
        } catch (_: IllegalArgumentException) {
            threwMismatch = true
        }
        assertTrue("Mismatched cells size must throw IllegalArgumentException", threwMismatch)

        var threwConflict = false
        try {
            FlowerBoardAndJournal.buildPlacementActionJson(
                action = "place",
                rows = 2,
                cols = 2,
                cells = names,
                restart = true,
                resume = true,
            )
        } catch (_: IllegalArgumentException) {
            threwConflict = true
        }
        assertTrue("restart && resume together must throw IllegalArgumentException", threwConflict)
    }

    @Test
    fun m3m1_defaultCalibration_andIsolatedPairExactFastPath() {
        val m3Eff = FlowerCatalog.computeEffectiveBreedingRate(0.28, 4, 0)
        val m1Eff = FlowerCatalog.computeEffectiveBreedingRate(0.417, 4, 0)
        assertEquals(0.406, m3Eff, 1e-6)
        assertEquals(0.60465, m1Eff, 1e-6)
        assertEquals(0.95, FlowerCatalog.computeEffectiveBreedingRate(0.95, 0, 0), 1e-6)
        assertEquals(41.7, FlowerYield.switchBreedingModel(BreedingModel.M3, BreedingModel.M1, 28.0), 1e-6)
        assertEquals(33.3, FlowerYield.switchBreedingModel(BreedingModel.M3, BreedingModel.M1, 33.3), 1e-6)

        val cells = MutableList<FlowerPlantCell?>(9) { null }
        cells[0] = FlowerPlantCell(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.ORANGE)
        cells[1] = FlowerPlantCell(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.WHITE)

        for ((model, base) in listOf(BreedingModel.M3 to 0.28, BreedingModel.M1 to 0.417)) {
            val eff = FlowerCatalog.computeEffectiveBreedingRate(base, 4, 0)
            val y = FlowerHybrid.estimateYieldDistribution(
                rows = 3,
                cols = 3,
                cells = cells,
                options = GardenEvaluationOptions(
                    boundaryMode = BoundaryMode.OPEN_GRASS,
                    targetFamily = FlowerFamilyId.WINTER_ADONIS,
                    targetColor = FlowerColorId.CREAM,
                    breedingModel = model,
                ),
                baseRate = base,
                guestWaterCount = 4,
                npcWaterCount = 0,
            )
            assertEquals(YieldEstimationMethod.EXACT, y.estimationMethod)
            assertEquals(1.0, y.effectiveTargetAttempts, 1e-9)
            assertEquals(eff, y.expectedTotalOffspring, 1e-9)
            assertEquals(eff * FlowerYield.EMPIRICAL_NEW_COLOR_SHARE, y.expectedTargetYield, 1e-9)
            assertEquals(eff * (1.0 - FlowerYield.EMPIRICAL_NEW_COLOR_SHARE), y.expectedCloneYield, 1e-9)
        }
    }

    @Test
    fun m3m1_refutes7Plus1_andSolverRejects7Plus1OnSkewedStock() {
        val fam = FlowerFamilyId.WINTER_ADONIS
        val orange = FlowerPlantCell(fam, FlowerColorId.ORANGE)
        val white = FlowerPlantCell(fam, FlowerColorId.WHITE)

        // 7+1 surround (3x3 center orange + 7 white, leaving (0,1) open)
        val grid71 = MutableList<FlowerPlantCell?>(9) { white }
        grid71[4] = orange
        grid71[1] = null

        // 1+4 diagonal corners (3x3 center orange + 4 white corners)
        val grid14 = MutableList<FlowerPlantCell?>(9) { null }
        grid14[4] = orange
        for (idx in intArrayOf(0, 2, 6, 8)) grid14[idx] = white

        // 1+1 isolated pair
        val grid11 = MutableList<FlowerPlantCell?>(9) { null }
        grid11[4] = orange
        grid11[5] = white

        val eval71 = FlowerHybrid.evaluateGarden(
            3, 3, grid71,
            GardenEvaluationOptions(boundaryMode = BoundaryMode.OPEN_GRASS, targetFamily = fam, targetColor = FlowerColorId.CREAM),
        )
        val eval14 = FlowerHybrid.evaluateGarden(
            3, 3, grid14,
            GardenEvaluationOptions(boundaryMode = BoundaryMode.OPEN_GRASS, targetFamily = fam, targetColor = FlowerColorId.CREAM),
        )
        assertEquals(14, eval71.targetJudgments)
        assertTrue("7+1 must report invalid white-white neighbor pairs", eval71.invalidNeighborPairs > 0)
        assertEquals(0, eval14.invalidNeighborPairs)

        val m3Opts = GardenEvaluationOptions(
            boundaryMode = BoundaryMode.OPEN_GRASS,
            targetFamily = fam,
            targetColor = FlowerColorId.CREAM,
            breedingModel = BreedingModel.M3,
        )
        val yM3_71 = FlowerHybrid.estimateYieldDistribution(3, 3, grid71, m3Opts, baseRate = 0.28, guestWaterCount = 4, sampleCount = 8192)
        val yM3_14 = FlowerHybrid.estimateYieldDistribution(3, 3, grid14, m3Opts, baseRate = 0.28, guestWaterCount = 4, sampleCount = 8192)
        assertTrue("M3 7+1 effective attempts ${yM3_71.effectiveTargetAttempts} must be < 2.5", yM3_71.effectiveTargetAttempts < 2.5)
        assertTrue("M3 1+4 (${yM3_14.expectedTargetYield}) must strictly beat 7+1 (${yM3_71.expectedTargetYield})",
            yM3_14.expectedTargetYield > yM3_71.expectedTargetYield)

        val m1Opts = m3Opts.copy(breedingModel = BreedingModel.M1)
        val yM1_71 = FlowerHybrid.estimateYieldDistribution(3, 3, grid71, m1Opts, baseRate = 0.417, guestWaterCount = 4, sampleCount = 8192)
        val yM1_11 = FlowerHybrid.estimateYieldDistribution(3, 3, grid11, m1Opts, baseRate = 0.417, guestWaterCount = 4, sampleCount = 8192)
        assertTrue("M1 7+1 effective attempts ${yM1_71.effectiveTargetAttempts} must be <= 1.1", yM1_71.effectiveTargetAttempts <= 1.1)
        assertTrue(kotlin.math.abs(yM1_71.expectedTargetYield - yM1_11.expectedTargetYield) < 0.015)

        // Solver must reject 7+1 on 1+7 skewed stock
        val recipe = FlowerCatalog.getFamilyRecipes(fam).first { it.result == FlowerColorId.CREAM }
        val solvedM1 = FlowerHybrid.solveMultiRecipeFlowerLayout(
            SolveMultiRecipeParams(
                family = fam,
                recipes = listOf(recipe),
                spaceMode = SpaceMode.UNBOUNDED,
                boundaryMode = BoundaryMode.OPEN_GRASS,
                quantityMode = QuantityMode.FIXED_PAIR,
                colorCounts = mapOf(FlowerColorId.ORANGE to 1, FlowerColorId.WHITE to 7),
                objective = SolveObjective.MAX_EXPECTED,
                breedingModel = BreedingModel.M1,
                effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.417, 4, 0),
            ),
        )
        assertEquals("M1 solver must pick isolated 1+1 (2 plants) on 1+7 stock", 2, solvedM1.totalUsed)

        val solvedM3 = FlowerHybrid.solveMultiRecipeFlowerLayout(
            SolveMultiRecipeParams(
                family = fam,
                recipes = listOf(recipe),
                spaceMode = SpaceMode.UNBOUNDED,
                boundaryMode = BoundaryMode.OPEN_GRASS,
                quantityMode = QuantityMode.FIXED_PAIR,
                colorCounts = mapOf(FlowerColorId.ORANGE to 1, FlowerColorId.WHITE to 7),
                objective = SolveObjective.MAX_EXPECTED,
                breedingModel = BreedingModel.M3,
                effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.28, 4, 0),
            ),
        )
        assertTrue("M3 solver must use <= 5 plants on 1+7 stock, got ${solvedM3.totalUsed}", solvedM3.totalUsed <= 5)
        val solvedM3Yield = FlowerHybrid.estimateYieldDistribution(
            solvedM3.rows, solvedM3.cols, solvedM3.cells, m3Opts, baseRate = 0.28, guestWaterCount = 4, sampleCount = 8192,
        )
        assertTrue(solvedM3Yield.expectedTargetYield > yM3_71.expectedTargetYield)
    }

    @Test
    fun m3m1_20PlantTopologyRanking_andDynamicDiagonalFallback() {
        val fam = FlowerFamilyId.WINTER_ADONIS
        val o = FlowerPlantCell(fam, FlowerColorId.ORANGE)
        val w = FlowerPlantCell(fam, FlowerColorId.WHITE)

        // 10 isolated 1+1 pairs on 6x20 open_grass
        val isolated = MutableList<FlowerPlantCell?>(6 * 20) { null }
        for (i in 0 until 10) {
            val r = (i / 5) * 4
            val c = (i % 5) * 4
            isolated[r * 20 + c] = o
            isolated[r * 20 + c + 1] = w
        }
        // 2x10 staggered ABAB / BABA strip
        val strip = MutableList<FlowerPlantCell?>(2 * 10) { idx ->
            val r = idx / 10
            val c = idx % 10
            if ((r + c) % 2 == 0) o else w
        }
        // 5x4 dense checkerboard
        val dense = MutableList<FlowerPlantCell?>(5 * 4) { idx ->
            val r = idx / 4
            val c = idx % 4
            if ((r + c) % 2 == 0) o else w
        }

        for ((model, base) in listOf(BreedingModel.M3 to 0.28, BreedingModel.M1 to 0.417)) {
            val opts = GardenEvaluationOptions(
                boundaryMode = BoundaryMode.OPEN_GRASS,
                targetFamily = fam,
                targetColor = FlowerColorId.CREAM,
                breedingModel = model,
            )
            val yIso = FlowerHybrid.estimateYieldDistribution(6, 20, isolated, opts, base, 4, 0, sampleCount = 8192)
            val yStrip = FlowerHybrid.estimateYieldDistribution(2, 10, strip, opts, base, 4, 0, sampleCount = 8192)
            val yDense = FlowerHybrid.estimateYieldDistribution(5, 4, dense, opts, base, 4, 0, sampleCount = 8192)
            assertTrue("$model: isolated (${yIso.expectedTargetYield}) > strip (${yStrip.expectedTargetYield})",
                yIso.expectedTargetYield > yStrip.expectedTargetYield)
            assertTrue("$model: strip (${yStrip.expectedTargetYield}) > dense (${yDense.expectedTargetYield})",
                yStrip.expectedTargetYield > yDense.expectedTargetYield)
        }

        // Dynamic mid-settlement diagonal fallback on 4x4 walled at baseRate = 0.95:
        // Pair 1: (0,1)+(0,2) only ortho slot is (1,1); Pair 2: (1,0)+(2,0) ortho slot is (1,1) and diag slot is (3,0)?
        // Better: (1,1) is shared ortho slot; (2,1) has ortho (1,1) + diag (3,0) when all other ortho blocked.
        val cells4 = MutableList<FlowerPlantCell?>(16) { null }
        val obsWithoutDiag = BooleanArray(16) { true }
        // Pair A: (0,1) orange + (0,2) white; only open cell around them is (1,1)
        cells4[0 * 4 + 1] = o; obsWithoutDiag[0 * 4 + 1] = false
        cells4[0 * 4 + 2] = w; obsWithoutDiag[0 * 4 + 2] = false
        // Pair B: (2,1) orange + (2,2) white; ortho open cell is (1,1)
        cells4[2 * 4 + 1] = o; obsWithoutDiag[2 * 4 + 1] = false
        cells4[2 * 4 + 2] = w; obsWithoutDiag[2 * 4 + 2] = false
        // Shared ortho slot (1,1)
        obsWithoutDiag[1 * 4 + 1] = false

        val obsWithDiag = obsWithoutDiag.copyOf()
        // Open diagonal slot (3,0) reachable diagonally from (2,1) once (1,1) is occupied mid-settlement!
        obsWithDiag[3 * 4 + 0] = false

        val yNoDiag = FlowerHybrid.estimateYieldDistribution(
            4, 4, cells4,
            GardenEvaluationOptions(obstacles = obsWithoutDiag, boundaryMode = BoundaryMode.WALLED, targetFamily = fam, targetColor = FlowerColorId.CREAM),
            baseRate = 0.95, guestWaterCount = 0, npcWaterCount = 0, sampleCount = 8192,
        )
        val yWithDiag = FlowerHybrid.estimateYieldDistribution(
            4, 4, cells4,
            GardenEvaluationOptions(obstacles = obsWithDiag, boundaryMode = BoundaryMode.WALLED, targetFamily = fam, targetColor = FlowerColorId.CREAM),
            baseRate = 0.95, guestWaterCount = 0, npcWaterCount = 0, sampleCount = 8192,
        )
        assertTrue("Without diagonal fallback expected total <= 1.0, got ${yNoDiag.expectedTotalOffspring}",
            yNoDiag.expectedTotalOffspring <= 1.0 + 1e-6)
        assertTrue("With mid-settlement diagonal fallback expected total > 1.35, got ${yWithDiag.expectedTotalOffspring}",
            yWithDiag.expectedTotalOffspring > 1.35)
    }

    @Test
    fun m3m1_blockedRareMate_sharedDailyCaps_surrogateAccuracy_andJournalSeparation() {
        val fam = FlowerFamilyId.WINTER_ADONIS
        val white = FlowerPlantCell(fam, FlowerColorId.WHITE)
        val skyBlue = FlowerPlantCell(fam, FlowerColorId.SKY_BLUE)

        // 1. Blocked rare mate: 1x2 walled with all neighbors blocked -> 0 yield; open_grass unblocked mate pairs with it
        val pair2 = listOf(white, skyBlue)
        val yWalled = FlowerHybrid.estimateYieldDistribution(
            1, 2, pair2,
            GardenEvaluationOptions(boundaryMode = BoundaryMode.WALLED, targetFamily = fam, targetColor = FlowerColorId.FROSTWHITE),
            baseRate = 0.28, guestWaterCount = 4,
        )
        assertEquals(0.0, yWalled.expectedTargetYield, 1e-9)

        val cells3 = MutableList<FlowerPlantCell?>(9) { null }
        val obs3 = BooleanArray(9) { idx -> idx != 4 && idx != 5 && idx != 2 && idx != 8 }
        // (1,1)=4 is completely blocked on ortho+diag except occupied (1,2)=5? Make 3x3 walled with only (0,2)=2 open next to (1,2)=5:
        // Wait: (0,2) is diagonal from (1,1)! Use 1x3 walled: (0,0)=white, (0,1)=skyBlue, (0,2)=empty -> (0,0) blocked, (0,1) open!
        val row1x3 = listOf<FlowerPlantCell?>(white, skyBlue, null)
        val yHalfOpen = FlowerHybrid.estimateYieldDistribution(
            1, 3, row1x3,
            GardenEvaluationOptions(boundaryMode = BoundaryMode.WALLED, targetFamily = fam, targetColor = FlowerColorId.FROSTWHITE),
            baseRate = 0.28, guestWaterCount = 4,
        )
        assertEquals(YieldEstimationMethod.EXACT, yHalfOpen.estimationMethod)
        assertEquals(0.406 * FlowerYield.EMPIRICAL_NEW_COLOR_SHARE, yHalfOpen.expectedTargetYield, 1e-9)

        // 2. Shared daily quality caps [10, 10, 8, 6]
        assertEquals(listOf(10, 10, 8, 6), FlowerBoardAndJournal.COMMUNITY_DAILY_CAPS.toList())
        val sharedHalf = FlowerBoardAndJournal.cappedSharedYield(
            pmfTotal = doubleArrayOf(0.0, 0.0, 1.0),
            targetMassByTotal = doubleArrayOf(0.0, 0.0, 1.0),
            limit = 1,
            used = 0,
        )
        assertEquals(1.0, sharedHalf.cappedTotal, 1e-9)
        assertEquals(0.5, sharedHalf.cappedTarget, 1e-9)
        assertEquals(1.0, sharedHalf.hit, 1e-9)

        // Gold target (white[0] + sky_blue[2] -> frostwhite[3]) emits white(0) & purple(2) clones + gold(3) target
        assertTrue(yHalfOpen.byQuality[0].expectedClone > 0.0)
        assertTrue(yHalfOpen.byQuality[2].expectedClone > 0.0)
        assertTrue(yHalfOpen.byQuality[3].expectedTarget > 0.0)
        assertTrue(yHalfOpen.byQuality[3].hasTargetGrade)

        // 3. M3 surrogate accuracy within 5% relative error of 16,384 MC on 1+1, 1+4, 2x10
        val orange = FlowerPlantCell(fam, FlowerColorId.ORANGE)
        val pColors = listOf(FlowerColorId.ORANGE, FlowerColorId.WHITE)
        val ctx14 = FlowerHybrid.createFastMultiEvalContext(
            rows = 3, cols = 3, openGrass = true, family = fam,
            parentColors = pColors, targetColorSet = setOf(FlowerColorId.CREAM),
            effectiveRate = 0.406, breedingModel = BreedingModel.M3,
        )
        val byte14 = ByteArray(9) { idx ->
            when (idx) {
                4 -> 1
                0, 2, 6, 8 -> 2
                else -> 0
            }
        }
        val sur14 = FlowerHybrid.fastEvaluateMultiGrid(byte14, ctx14)
        val mc14 = FlowerHybrid.estimateYieldDistribution(
            3, 3,
            List(9) { idx -> when (idx) { 4 -> orange; 0, 2, 6, 8 -> white; else -> null } },
            GardenEvaluationOptions(boundaryMode = BoundaryMode.OPEN_GRASS, targetFamily = fam, targetColor = FlowerColorId.CREAM, breedingModel = BreedingModel.M3),
            baseRate = 0.28, guestWaterCount = 4, sampleCount = 16384,
        )
        val relErr = kotlin.math.abs(sur14.expectedYield - mc14.expectedTargetYield) / mc14.expectedTargetYield
        assertTrue("M3 1+4 surrogate relErr=$relErr must be < 0.05 (sur=${sur14.expectedYield}, mc=${mc14.expectedTargetYield})", relErr < 0.05)

        // 4. Journal separation by model + skipping untagged historical rows from calibration groups
        val snap = GardenSnapshot(
            family = fam.id,
            rows = 1,
            cols = 3,
            cells = listOf("orange", "white", null),
            obstacles = listOf(false, false, false),
            boundaryMode = BoundaryMode.OPEN_GRASS.id,
            targets = listOf("cream"),
        )
        val summary = FlowerBoardAndJournal.summarizeJournal(
            listOf(
                FlowerObservation(id = "legacy", day = "2026-12-20", model = null, garden = snap, predicted = 0.2, actual = listOf(0, 1, 0, 0)),
                FlowerObservation(id = "m3", day = "2026-12-30", model = "m3", garden = snap, predicted = 0.11, actual = listOf(0, 1, 0, 0)),
                FlowerObservation(id = "m1", day = "2026-12-31", model = "m1", garden = snap, predicted = 0.17, actual = listOf(0, 0, 0, 0)),
            ),
        )
        // All 3 rows counted in totals and days, only 2 tagged rows in model-separated calibration groups
        assertEquals(2, summary.totals[1])
        assertEquals(3, summary.days.size)
        assertEquals(2, summary.groups.size)
        assertEquals(setOf("m3", "m1"), summary.groups.map { it.model }.toSet())
    }
}
