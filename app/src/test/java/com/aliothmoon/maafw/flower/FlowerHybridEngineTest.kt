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
                Triple(FlowerColorId.PURPLE, FlowerColorId.PURPLE, FlowerColorId.LIGHT_PURPLE),
                Triple(FlowerColorId.MORNING_GLORY, FlowerColorId.LIGHT_PURPLE, FlowerColorId.LIGHT_BLUE),
            ),
            petuniaRecipes.map { Triple(it.parentA, it.parentB, it.result) },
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
    fun yield_exactFrontierDp_pmfSumsToOne_andMatchesMoments() {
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
                effectiveRate = FlowerCatalog.computeEffectiveBreedingRate(0.08, 4, 0),
            ),
        )
        val opts = GardenEvaluationOptions(
            obstacles = res.obstacles,
            boundaryMode = res.boundaryMode,
            targetFamily = recipe.family,
            targetColor = recipe.result,
        )
        val y = FlowerHybrid.estimateYieldDistribution(
            rows = res.rows,
            cols = res.cols,
            cells = res.cells,
            options = opts,
            baseRate = 0.08,
            guestWaterCount = 4,
            npcWaterCount = 0,
        )
        assertEquals(YieldEstimationMethod.EXACT, y.estimationMethod)
        assertEquals(1.0, y.pmf.sum(), 1e-6)
        assertTrue(y.expectedTargetYield > 0.0)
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
}
