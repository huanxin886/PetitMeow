package com.aliothmoon.maafw.flower

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FlowerShopUnlimitedTest {

    private fun loadRepoDetails(): Map<String, FlowerDetailEntry> {
        val candidates = listOf(
            File("app/src/main/assets/data/flower_details.json"),
            File("src/main/assets/data/flower_details.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("flower_details.json not found from ${File(".").absolutePath}")
        return FlowerCatalog.parseFlowerDetails(file.readText(Charsets.UTF_8))
    }

    @Test
    fun glennShopHasExact21UnlimitedFlowersAndSeedNames() {
        val details = loadRepoDetails()
        val shopKeys = FlowerCatalog.shopFlowerKeys(details)
        assertEquals(21, shopKeys.size)
        assertTrue(FlowerCatalog.isShopFlower(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK, details))
        assertFalse(FlowerCatalog.isShopFlower(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, details))
        assertEquals("粉月季种子", FlowerCatalog.shopSeedName(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK, details))
        assertNull(FlowerCatalog.shopSeedName(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, details))

        val rawStock = mapOf(
            FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE) to 2,
            FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK) to 1,
        )
        val merged = FlowerBoardAndJournal.withShopFlowers(rawStock, shopKeys)
        assertEquals(
            FlowerBoardAndJournal.UNLIMITED_FLOWER_STOCK,
            merged[FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK)],
        )
        assertEquals(2, merged[FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE)])
        // Original persisted map is untouched
        assertEquals(1, rawStock[FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK)])

        // Even with empty user inventory, pink + blue moon rose is breedable via Glen Shop
        val recs = FlowerBoardAndJournal.buildBreedRecommendations(
            FlowerBoardAndJournal.withShopFlowers(emptyMap(), shopKeys),
        )
        assertTrue(
            recs.any {
                it.family == FlowerFamilyId.MOON_ROSE &&
                    it.parentA == FlowerColorId.PINK &&
                    it.parentB == FlowerColorId.BLUE
            },
        )
    }

    @Test
    fun layoutInputsUseShopTrialWithoutCappingAndPreserveManualDraft() {
        val details = loadRepoDetails()
        val shopKeys = FlowerCatalog.shopFlowerKeys(details)
        val recipe = FlowerCatalog.RECIPES.first {
            it.family == FlowerFamilyId.MOON_ROSE &&
                it.parentA == FlowerColorId.PINK &&
                it.parentB == FlowerColorId.BLUE
        }
        val shopStock = FlowerBoardAndJournal.withShopFlowers(emptyMap(), shopKeys)

        val inputs = FlowerBoardAndJournal.getInventoryLayoutInputs(
            recipes = listOf(recipe),
            inventory = shopStock,
            draft = emptyMap(),
            limit = 99,
        )
        assertEquals(FlowerBoardAndJournal.SHOP_FLOWER_TRIAL, inputs.displayCounts[FlowerColorId.PINK])
        assertEquals(FlowerBoardAndJournal.SHOP_FLOWER_TRIAL, inputs.displayCounts[FlowerColorId.BLUE])
        assertTrue(inputs.cappedStock.isEmpty())
        assertTrue(inputs.editedCounts.isEmpty())
        assertEquals(listOf(recipe), inputs.recipes)

        // Lower limit clamps display count
        val clamped = FlowerBoardAndJournal.getInventoryLayoutInputs(
            recipes = listOf(recipe),
            inventory = shopStock,
            draft = emptyMap(),
            limit = 12,
        )
        assertEquals(12, clamped.displayCounts[FlowerColorId.PINK])
        assertEquals(12, clamped.displayCounts[FlowerColorId.BLUE])

        // Manual draft overrides trial count and registers as edited
        val manual = FlowerBoardAndJournal.getInventoryLayoutInputs(
            recipes = listOf(recipe),
            inventory = shopStock,
            draft = mapOf(FlowerColorId.PINK to 5),
            limit = 99,
        )
        assertEquals(5, manual.editedCounts[FlowerColorId.PINK])

        // Parent needs reports 0 missing for unlimited shop flowers
        val needs = FlowerBoardAndJournal.parentNeeds(recipe, shopStock)
        assertTrue(needs.all { it.missing == 0 })
    }

    @Test
    fun syncParentDraftKeepsShopTrialCountAcrossScans() {
        val details = loadRepoDetails()
        val shopKeys = FlowerCatalog.shopFlowerKeys(details)
        val pinkKey = FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK)
        val before = mapOf(pinkKey to 5)
        val after = mapOf(pinkKey to 9)
        val draft = mapOf(FlowerColorId.PINK to 2)

        val rawSync = FlowerBoardAndJournal.syncParentDraft(
            FlowerFamilyId.MOON_ROSE,
            listOf(FlowerColorId.PINK),
            draft,
            before,
            after,
        )
        assertTrue(rawSync.affectsPlan)
        assertTrue(rawSync.remaining.isEmpty())

        val shopSync = FlowerBoardAndJournal.syncParentDraft(
            FlowerFamilyId.MOON_ROSE,
            listOf(FlowerColorId.PINK),
            draft,
            FlowerBoardAndJournal.withShopFlowers(before, shopKeys),
            FlowerBoardAndJournal.withShopFlowers(after, shopKeys),
        )
        assertFalse(shopSync.affectsPlan)
        assertEquals(draft, shopSync.remaining)
    }

    @Test
    fun stockEditsPreserveCollectionMarksAndToggleWorksIndependently() {
        val key = FlowerCatalog.flowerKey(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE)
        val s0 = FlowerWorkbenchStore.PersistedState()
        val s1 = FlowerWorkbenchStore.updateStock(s0, FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, 3)
        assertEquals(3, s1.inventory[key])
        assertFalse(key in s1.collected)

        val s2 = FlowerWorkbenchStore.toggleCollected(s1, FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE)
        assertEquals(3, s2.inventory[key])
        assertTrue(key in s2.collected)

        val s3 = FlowerWorkbenchStore.updateStock(s2, FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, 0)
        assertFalse(key in s3.inventory)
        assertTrue(key in s3.collected)

        val s4 = FlowerWorkbenchStore.toggleCollected(s3, FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE)
        assertFalse(key in s4.collected)

        val groups = FlowerCatalog.familiesByCategory()
        assertEquals(3, groups.size)
        assertEquals(FlowerCategoryId.PERMANENT, groups[0].first)
        assertEquals(FlowerCategoryId.STARSEA, groups[1].first)
        assertEquals(FlowerCategoryId.SEASONAL, groups[2].first)
    }
}
