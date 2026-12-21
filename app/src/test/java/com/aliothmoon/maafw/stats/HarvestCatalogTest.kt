package com.aliothmoon.maafw.stats

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class HarvestCatalogTest {

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("resource/resource/data/harvest_catalog.json"),
            File("../resource/resource/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found in repo")
        return HarvestCatalog.fromFile(file)
    }

    @Test
    fun nonCreatureCropsAndDishesAreNotMisidentifiedAsCreatures() {
        val catalog = loadRepoCatalog()
        assertTrue(catalog.species.size >= 300)

        val nonCreatures = listOf(
            "草莓", "菠萝", "凤梨", "仙人掌",
            "瘦小草莓", "奇异草莓", "丰硕草莓", "梦幻果王草莓",
            "草莓奶油蛋糕", "海胆龙虾汤", "独角仙米面包",
            "苹果", "碎贝壳", "获得了 草莓 ×2",
        )
        for (raw in nonCreatures) {
            val outcome = catalog.match(raw)
            assertFalse("Non-creature '$raw' must not match ${outcome.species?.name}", outcome.matched)
        }

        val realCreatures = listOf("草莓蟹", "海菠萝", "海仙人掌", "海胆", "独角仙")
        for (raw in realCreatures) {
            val outcome = catalog.match(raw)
            assertTrue("Real creature '$raw' must still match", outcome.matched)
            assertEquals(raw, outcome.species?.name)
        }
    }
}
