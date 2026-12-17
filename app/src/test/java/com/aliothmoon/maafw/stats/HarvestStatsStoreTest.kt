package com.aliothmoon.maafw.stats

import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class HarvestStatsStoreTest {

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("src/main/assets/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
            File("../app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found in test working directory")
        return HarvestCatalog.fromFile(file)
    }

    @Test
    fun catalogHas317SpeciesAnd27SetsWithExactCategoryCounts() {
        val catalog = loadRepoCatalog()
        assertEquals(317, catalog.species.size)
        assertEquals(27, catalog.sets.size)
        assertEquals(139, catalog.countByKind(HarvestKind.FISH))
        assertEquals(82, catalog.countByKind(HarvestKind.SHORE))
        assertEquals(96, catalog.countByKind(HarvestKind.INSECT))
    }

    @Test
    fun catalogNormalizesToastTraditionalAndEnglishAndKeepsUnrecognized() {
        val catalog = loadRepoCatalog()

        val fish = catalog.match("获得了 红纹刺鳅 ×1")
        assertTrue(fish.matched)
        assertEquals("红纹刺鳅", fish.species?.name)
        assertEquals(HarvestKind.FISH, fish.species?.harvestKind)

        val shore = catalog.match("九孔")
        assertTrue(shore.matched)
        assertEquals("盘鲍", shore.species?.name)
        assertEquals(HarvestKind.SHORE, shore.species?.harvestKind)

        val insect = catalog.match("獲得 蘭花螳螂 ×2")
        assertTrue(insect.matched)
        assertEquals("兰花螳螂", insect.species?.name)
        assertEquals(HarvestKind.INSECT, insect.species?.harvestKind)

        val unmatched = catalog.match("获得 苹果 ×3")
        assertFalse(unmatched.matched)
        assertEquals("获得 苹果 ×3", unmatched.rawText)
    }

    @Test
    fun storeRecordsByKindPersistsAndRetainsUnrecognizedRawText() {
        val catalog = loadRepoCatalog()
        val tempDir = Files.createTempDirectory("harvest_stats_test").toFile()
        try {
            val fixedMs = 1_765_872_000_000L // 2025-12-16 08:00 UTC
            val zone = ZoneId.of("UTC")
            val store = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )

            assertTrue(store.recordHarvestItem("九孔", isRadiant = true, isNew = true))
            assertTrue(store.recordHarvestItem("獲得 蘭花螳螂 ×2"))
            assertFalse(store.recordHarvestItem("未知新生物X"))

            val reloaded = HarvestStatsStore(
                storageDir = tempDir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = zone,
            )
            val snap = reloaded.snapshot()
            val shoreSummary = snap.summarize(HarvestKind.SHORE, catalog = catalog)
            val insectSummary = snap.summarize(HarvestKind.INSECT, catalog = catalog)

            assertEquals(1, shoreSummary.totalCount)
            assertEquals(1, shoreSummary.radiantCount)
            assertEquals(1, shoreSummary.newCount)
            assertEquals(1, shoreSummary.speciesCounts["盘鲍"])
            assertEquals(8, shoreSummary.bestHour)

            assertEquals(1, insectSummary.totalCount)
            assertEquals(1, insectSummary.speciesCounts["兰花螳螂"])

            assertEquals(1, snap.unrecognized.size)
            assertEquals("未知新生物X", snap.unrecognized.first().rawText)

            assertTrue(reloaded.clearKind(HarvestKind.SHORE))
            assertEquals(0, reloaded.snapshot().summarize(HarvestKind.SHORE).totalCount)
            assertEquals(1, reloaded.snapshot().summarize(HarvestKind.INSECT).totalCount)
        } finally {
            tempDir.deleteRecursively()
        }
    }
}
