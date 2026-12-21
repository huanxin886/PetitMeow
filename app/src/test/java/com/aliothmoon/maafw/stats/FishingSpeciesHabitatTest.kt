package com.aliothmoon.maafw.stats

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FishingSpeciesHabitatTest {

    private fun loadRepoIndex(): FishingSpeciesHabitatIndex {
        val candidates = listOf(
            File("resource/resource/data/harvest_catalog.json"),
            File("../resource/resource/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found from ${File(".").absolutePath}")
        return FishingSpeciesHabitatIndex(HarvestCatalog.fromFile(file))
    }

    @Test
    fun resolvesHabitatsAreasAndVariantsAcrossRealCatalog() {
        val index = loadRepoIndex()

        // Simplified names across habitats
        val grassCarp = index.getHabitatInfo("草鱼")
        assertTrue(grassCarp.classified)
        assertTrue(FishHabitatKey.RIVER in grassCarp.habitats)
        assertTrue(FishAreaKey.HEXIA in grassCarp.areas)
        assertTrue(FishAreaKey.TAFA in grassCarp.areas)

        val loach = index.getHabitatInfo("红纹刺鳅")
        assertTrue(loach.classified)
        assertTrue(FishHabitatKey.LOWLAKE in loach.habitats)

        val taimen = index.getHabitatInfo("哲罗鲑")
        assertTrue(taimen.classified)
        assertTrue(FishHabitatKey.HIGHLAKE in taimen.habitats)

        val snakehead = index.getHabitatInfo("红月雷龙")
        assertTrue(snakehead.classified)
        assertTrue(FishHabitatKey.WATERFALL in snakehead.habitats)

        // Traditional Chinese & OCR aliases & radiant prefix
        assertNotNull(index.lookupSpecies("紅紋刺鰍"))
        assertEquals("玫瑰鿕", index.lookupSpecies("玫瑰斑馬魚")?.name)
        assertEquals("红绿灯鱼", index.lookupSpecies("日光燈魚")?.name)
        assertEquals("暗雷龙", index.lookupSpecies("黑雷龍魚")?.name)
        assertEquals("虎河鲀", index.lookupSpecies("虎河豚")?.name)
        assertEquals("赤魟", index.lookupSpecies("赤红")?.name)
        assertEquals("彩石鳑鲏", index.lookupSpecies("彩石螃皱")?.name)

        val radiantCarp = index.getHabitatInfo("焕彩草鱼")
        assertTrue(radiantCarp.classified)
        assertEquals("草鱼", radiantCarp.canonicalName)
        val radiantTw = index.getHabitatInfo("煥彩 紅紋刺鰍")
        assertTrue(radiantTw.classified)
        assertEquals("红纹刺鳅", radiantTw.canonicalName)
    }

    @Test
    fun freshwaterShortcutAndAreaIntersectionWork() {
        val index = loadRepoIndex()

        assertTrue(index.matchesHabitat("草鱼", FishHabitatFilter.FRESHWATER))
        assertTrue(index.matchesHabitat("红纹刺鳅", FishHabitatFilter.FRESHWATER))
        assertTrue(index.matchesHabitat("哲罗鲑", FishHabitatFilter.FRESHWATER))
        assertTrue(index.matchesHabitat("红月雷龙", FishHabitatFilter.FRESHWATER))
        assertFalse(index.matchesHabitat("小丑鱼", FishHabitatFilter.FRESHWATER))
        assertTrue(index.matchesHabitat("小丑鱼", FishHabitatFilter.SEA))

        // Unclassified fallback
        val unknown = "未来新版本未知神秘鱼"
        assertFalse(index.getHabitatInfo(unknown).classified)
        assertTrue(index.matchesHabitat(unknown, FishHabitatFilter.UNCLASSIFIED))
        assertTrue(index.matchesLocation(unknown, FishLocationFilter(habitat = FishHabitatFilter.UNCLASSIFIED)))
        assertFalse(index.matchesLocation(unknown, FishLocationFilter(habitat = FishHabitatFilter.FRESHWATER)))
    }

    @Test
    fun filterAndRecalculateRankingRecomputesSharesAndWaterRarity() {
        val index = loadRepoIndex()
        val source = listOf(
            SpeciesStatItem(name = "草鱼", rarity = FishRarity.NORMAL, count = 70, sharePct = 70.0),
            SpeciesStatItem(name = "鳇鱼", rarity = FishRarity.GOLD, count = 2, radiantCount = 1, sharePct = 2.0),
            SpeciesStatItem(name = "红纹刺鳅", rarity = FishRarity.PURPLE, count = 8, sharePct = 8.0),
            SpeciesStatItem(name = "未知测试鱼", rarity = FishRarity.UNKNOWN, count = 20, sharePct = 20.0),
        )

        val lowlake = index.filterAndRecalculateRanking(
            items = source,
            filter = FishLocationFilter(habitat = FishHabitatFilter.LOWLAKE),
        )
        assertEquals(1, lowlake.unclassifiedInSource)
        assertEquals(2, lowlake.items.size)
        assertEquals("红纹刺鳅", lowlake.items[0].name)
        assertEquals(80.0, lowlake.items[0].sharePct, 0.01)
        assertEquals("鳇鱼", lowlake.items[1].name)
        assertEquals(20.0, lowlake.items[1].sharePct, 0.01)

        assertEquals(2, lowlake.summary.speciesCount)
        assertEquals(10, lowlake.summary.totalCatches)
        assertEquals(0, lowlake.summary.normalSpecies)
        assertEquals(1, lowlake.summary.purpleSpecies)
        assertEquals(1, lowlake.summary.goldSpecies)
        assertEquals(1, lowlake.summary.radiantSpecies)
        assertEquals(1, lowlake.summary.radiantCatches)
        assertEquals(0, lowlake.summary.unclassifiedSpecies)

        val unclassifiedOnly = index.filterAndRecalculateRanking(
            items = source,
            filter = FishLocationFilter(habitat = FishHabitatFilter.UNCLASSIFIED),
        )
        assertEquals(1, unclassifiedOnly.items.size)
        assertEquals("未知测试鱼", unclassifiedOnly.items[0].name)
        assertEquals(100.0, unclassifiedOnly.items[0].sharePct, 0.01)
        assertEquals(1, unclassifiedOnly.summary.unclassifiedSpecies)
    }

    @Test
    fun locationFilterStateTransitionsHandleUnclassifiedMutuallyExclusively() {
        val f1 = FishLocationFilter.DEFAULT.withHabitat(FishHabitatFilter.UNCLASSIFIED)
        assertEquals(FishHabitatFilter.UNCLASSIFIED, f1.habitat)
        assertEquals(FishAreaFilter.ALL, f1.area)

        val f2 = f1.withArea(FishAreaFilter.HEXIA)
        assertEquals(FishHabitatFilter.ALL, f2.habitat)
        assertEquals(FishAreaFilter.HEXIA, f2.area)
    }
}
