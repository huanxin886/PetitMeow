package com.aliothmoon.maafw.ui.stats.charts

import com.aliothmoon.maafw.stats.FishProfitEstimator
import com.aliothmoon.maafw.stats.FishProfitOptions
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.stats.SpeciesStatItem
import java.time.ZoneId
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test

class FishingStatsChartCalculatorTest {

    private fun testEstimator(): FishProfitEstimator = FishProfitEstimator.fromJson(
        """
        {
          "dataset_version": "test",
          "items": [
            {"name": "锦鲤", "rarity": "gold", "prices": [100, 150, 200], "can_soup": false},
            {"name": "鲫鱼", "rarity": "normal", "prices": [20, 30, 40], "can_soup": true}
          ]
        }
        """.trimIndent(),
    )

    @Test
    fun buildsAllFourCurvesAndComparisonsForSessionsAndDays() {
        val estimator = testEstimator()
        val s1 = FishingSessionRecord(
            sessionId = "s1",
            dayKey = "2026-12-15",
            mode = FishingMode.POND.wire,
            startedAtMs = 1_765_785_600_000L,
            updatedAtMs = 1_765_789_200_000L,
            endedAtMs = 1_765_789_200_000L,
            durationSecs = 3600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            catches = 10,
            goldRarityCatches = 2,
            normalRarityCatches = 8,
            radiantCatches = 1,
            fishCounts = mapOf("锦鲤" to 2, "鲫鱼" to 8),
            radiantFishCounts = mapOf("锦鲤" to 1),
        )
        val s2 = FishingSessionRecord(
            sessionId = "s2",
            dayKey = "2026-12-16",
            mode = FishingMode.POND.wire,
            startedAtMs = 1_765_872_000_000L,
            updatedAtMs = 1_765_875_600_000L,
            endedAtMs = 1_765_875_600_000L,
            durationSecs = 3600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            catches = 20,
            goldRarityCatches = 6,
            normalRarityCatches = 14,
            radiantCatches = 2,
            fishCounts = mapOf("锦鲤" to 6, "鲫鱼" to 14),
            radiantFishCounts = mapOf("锦鲤" to 2),
        )
        val snapshot = FishingStatsAggregator.aggregateSessions(listOf(s1, s2))

        for (kind in TrendCurveKind.entries) {
            val sessionPts = FishingStatsChartCalculator.buildSessionCurvePoints(
                sessions = listOf(s2, s1),
                kind = kind,
                estimator = estimator,
                zoneId = ZoneId.of("Asia/Shanghai"),
            )
            assertEquals(2, sessionPts.size)
            val dayPts = FishingStatsChartCalculator.buildDayCurvePoints(
                days = snapshot.days.values,
                kind = kind,
                estimator = estimator,
            )
            assertEquals(2, dayPts.size)
        }

        val sessionCmp = FishingStatsChartCalculator.compareSessions(s2, s1, estimator)
        assertNotNull(sessionCmp)
        assertEquals(ComparisonBaseline.PREV_SESSION, sessionCmp!!.baseline)
        assertEquals(10.0, sessionCmp.catches.delta!!, 1e-6)
        assertEquals(100.0, sessionCmp.catches.pctChange!!, 1e-6)
        assertEquals(10.0, sessionCmp.rareRatePct.delta!!, 1e-6)

        val dayCmp = FishingStatsChartCalculator.compareDays(
            current = snapshot.days["2026-12-16"],
            yesterday = snapshot.days["2026-12-15"],
            estimator = estimator,
        )
        assertNotNull(dayCmp)
        assertEquals(ComparisonBaseline.YESTERDAY, dayCmp!!.baseline)
        assertEquals(10.0, dayCmp.catches.delta!!, 1e-6)

        val card = FishingStatsChartCalculator.buildFishPriceCardData(
            fishName = "锦鲤",
            rawSnapshot = snapshot,
            currentSession = s2,
            todayKey = "2026-12-16",
            estimator = estimator,
            options = FishProfitOptions.DEFAULT,
        )
        assertEquals("锦鲤", card.name)
        assertNotNull(card.priceEntry)
        assertEquals(4, card.sessionNormal)
        assertEquals(2, card.sessionRadiant)
        assertEquals(4, card.todayNormal)
        assertEquals(2, card.todayRadiant)
        assertEquals(8, card.allTimeTotal)
        assertEquals(3, card.allTimeRadiant)
    }

    @Test
    fun splitSpeciesCountsClampsRadiantAndHandlesMissingBaseline() {
        val splits = FishingStatsChartCalculator.splitSpeciesCounts(
            listOf(
                SpeciesStatItem(name = "锦鲤", rarity = FishRarity.GOLD, count = 5, radiantCount = 2),
                SpeciesStatItem(name = "异常鱼", rarity = FishRarity.NORMAL, count = 2, radiantCount = 9),
            ),
        )
        assertEquals(3, splits[0].normal)
        assertEquals(2, splits[0].radiant)
        assertEquals(0, splits[1].normal)
        assertEquals(2, splits[1].radiant)

        val noPrev = FishingStatsChartCalculator.computeDelta(12.0, null)
        assertNull(noPrev.delta)
        assertNull(noPrev.pctChange)
    }
}
