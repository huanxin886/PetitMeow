package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.ui.stats.charts.FishingStatsChartCalculator
import com.aliothmoon.maafw.ui.stats.charts.RadiantSplitGroupMode
import java.io.File
import java.nio.file.Files
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class RadiantSplitStatsUpgradeTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun loadRepoCatalog(): HarvestCatalog {
        val candidates = listOf(
            File("src/main/assets/data/harvest_catalog.json"),
            File("app/src/main/assets/data/harvest_catalog.json"),
            File("../app/src/main/assets/data/harvest_catalog.json"),
        )
        val file = candidates.firstOrNull { it.exists() }
            ?: error("harvest_catalog.json not found")
        return HarvestCatalog.fromFile(file)
    }

    @Test
    fun legacyFishingLedgerWithoutRadiantFieldsDefaultsAllToRegular() {
        // 模拟历史旧版 ledger.json：完全不含 radiantCatches / radiantFishCounts 字段
        val legacyJson = """
            {
              "schemaVersion": 1,
              "updatedAtMs": 1765872000000,
              "sessions": [
                {
                  "sessionId": "legacy_s1",
                  "dayKey": "2026-12-10",
                  "mode": "pond",
                  "startedAtMs": 1765860000000,
                  "updatedAtMs": 1765863600000,
                  "durationSecs": 3600,
                  "status": "completed",
                  "casts": 12,
                  "catches": 10,
                  "fishCounts": { "锦鲤": 3, "鲫鱼": 7 }
                }
              ]
            }
        """.trimIndent()

        val decoded = FishingStatsJson.decodeFromString<FishingLedgerFile>(legacyJson)
        val snap = FishingStatsAggregator.aggregateSessions(decoded.sessions)

        assertEquals(10, snap.totalCatches)
        assertEquals(0, snap.radiantCatches)
        assertEquals(10, snap.regularCatches)
        assertEquals(0.0, snap.radiantSharePct, 1e-6)
        assertEquals(100.0, snap.regularSharePct, 1e-6)

        val onlyRadiant = FishingStatsAggregator.aggregateByRadiantFilter(
            decoded.sessions,
            RadiantSplitFilter.RADIANT_ONLY,
        )
        assertEquals(0, onlyRadiant.totalCatches)

        val onlyRegular = FishingStatsAggregator.aggregateByRadiantFilter(
            decoded.sessions,
            RadiantSplitFilter.REGULAR_ONLY,
        )
        assertEquals(10, onlyRegular.totalCatches)
        assertEquals(0, onlyRegular.radiantCatches)
        assertEquals(10, onlyRegular.regularCatches)
    }

    @Test
    fun fishingRadiantSplitAggregatorAndGroupedChartBarsConserveTotals() {
        val s1 = FishingSessionRecord(
            sessionId = "s1",
            dayKey = "2026-12-20",
            mode = FishingMode.POND.wire,
            startedAtMs = ZonedDateTime.of(2026, 12, 20, 9, 0, 0, 0, shanghai).toInstant().toEpochMilli(),
            updatedAtMs = ZonedDateTime.of(2026, 12, 20, 10, 0, 0, 0, shanghai).toInstant().toEpochMilli(),
            durationSecs = 3600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 20,
            catches = 10,
            radiantCatches = 3,
            fishCounts = mapOf("锦鲤" to 4, "鲫鱼" to 6),
            radiantFishCounts = mapOf("锦鲤" to 2, "鲫鱼" to 1),
        )
        val s2 = FishingSessionRecord(
            sessionId = "s2",
            dayKey = "2026-12-21",
            mode = FishingMode.COASTAL.wire,
            startedAtMs = ZonedDateTime.of(2026, 12, 21, 14, 0, 0, 0, shanghai).toInstant().toEpochMilli(),
            updatedAtMs = ZonedDateTime.of(2026, 12, 21, 15, 0, 0, 0, shanghai).toInstant().toEpochMilli(),
            durationSecs = 3600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 15,
            catches = 10,
            radiantCatches = 1,
            fishCounts = mapOf("蓝鳍金枪鱼" to 2, "鲫鱼" to 8),
            radiantFishCounts = mapOf("蓝鳍金枪鱼" to 1),
        )

        val allSnap = FishingStatsAggregator.aggregateSessions(listOf(s1, s2))
        assertEquals(20, allSnap.totalCatches)
        assertEquals(4, allSnap.radiantCatches)
        assertEquals(16, allSnap.regularCatches)
        assertEquals(20.0, allSnap.radiantSharePct, 1e-6)
        assertEquals(80.0, allSnap.regularSharePct, 1e-6)

        val radSnap = FishingStatsAggregator.aggregateByRadiantFilter(listOf(s1, s2), RadiantSplitFilter.RADIANT_ONLY)
        val regSnap = FishingStatsAggregator.aggregateByRadiantFilter(listOf(s1, s2), RadiantSplitFilter.REGULAR_ONLY)
        assertEquals(4, radSnap.totalCatches)
        assertEquals(4, radSnap.radiantCatches)
        assertEquals(0, radSnap.regularCatches)
        assertEquals(16, regSnap.totalCatches)
        assertEquals(0, regSnap.radiantCatches)
        assertEquals(16, regSnap.regularCatches)
        assertEquals(allSnap.totalCatches, radSnap.totalCatches + regSnap.totalCatches)

        // 分组柱状图数据校验（按日 / 按模式 / 按场次）
        val dayBars = FishingStatsChartCalculator.buildRadiantSplitBars(allSnap, RadiantSplitGroupMode.BY_DAY)
        assertEquals(2, dayBars.size)
        assertEquals("12-20", dayBars[0].label)
        assertEquals(3, dayBars[0].radiant)
        assertEquals(7, dayBars[0].regular)
        assertEquals("12-21", dayBars[1].label)
        assertEquals(1, dayBars[1].radiant)
        assertEquals(9, dayBars[1].regular)

        val modeBars = FishingStatsChartCalculator.buildRadiantSplitBars(allSnap, RadiantSplitGroupMode.BY_MODE)
        assertEquals(2, modeBars.size)
        assertEquals(20, modeBars.sumOf { it.total })
        assertEquals(4, modeBars.sumOf { it.radiant })
        assertEquals(16, modeBars.sumOf { it.regular })

        val sessionBars = FishingStatsChartCalculator.buildRadiantSplitBars(
            allSnap,
            RadiantSplitGroupMode.BY_SESSION,
            zoneId = shanghai,
        )
        assertEquals(2, sessionBars.size)
        assertEquals("09:00", sessionBars[0].label)
        assertEquals("14:00", sessionBars[1].label)
    }

    @Test
    fun legacyHarvestLedgerAndLiveRadiantHourlyTrackingWorkBackwardsCompatibly() {
        val catalog = loadRepoCatalog()
        val dir = Files.createTempDirectory("harvest_radiant_split_test").toFile()
        try {
            // 1. 写入一份不含 radiantHourlyCounts 的旧版 harvest_ledger.json
            val legacyFile = File(dir, HarvestStatsStore.LEDGER_FILE_NAME)
            val legacyJson = """
                {
                  "schemaVersion": 1,
                  "updatedAtMs": 1765872000000,
                  "sessions": [
                    {
                      "sessionId": "shore_legacy",
                      "dayKey": "2026-12-16",
                      "kind": "shore",
                      "startedAtMs": 1765860000000,
                      "updatedAtMs": 1765872000000,
                      "totalCount": 3,
                      "speciesCounts": { "盘鲍": 3 },
                      "hourlyCounts": [0,0,0,0,0,0,0,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]
                    }
                  ]
                }
            """.trimIndent()
            legacyFile.writeText(legacyJson)

            val fixedMs = ZonedDateTime.of(2026, 12, 20, 11, 30, 0, 0, shanghai).toInstant().toEpochMilli()
            val store = HarvestStatsStore(
                storageDir = dir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = shanghai,
            )

            // 旧记录全部归普通，焕彩为 0
            val legacySummary = store.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-16", catalog = catalog)
            assertEquals(3, legacySummary.totalCount)
            assertEquals(0, legacySummary.radiantCount)
            assertEquals(3, legacySummary.regularCount)
            assertEquals(0.0, legacySummary.radiantSharePct, 1e-6)
            assertEquals(100.0, legacySummary.regularSharePct, 1e-6)
            assertTrue(legacySummary.filteredSpeciesSplits(RadiantSplitFilter.RADIANT_ONLY).isEmpty())
            assertEquals(1, legacySummary.filteredSpeciesSplits(RadiantSplitFilter.REGULAR_ONLY).size)

            // 2. 新记录同时写入普通与焕彩，并测试 upgrade 迟到焕彩补录同步更新 radiantHourlyCounts
            assertTrue(store.recordHarvestItem("九孔", isRadiant = false, sessionId = "shore_new", timestampMs = fixedMs))
            assertTrue(store.recordHarvestItem("九孔", isRadiant = true, sessionId = "shore_new", timestampMs = fixedMs))
            assertTrue(store.recordHarvestItem("九孔", isRadiant = false, sessionId = "shore_new", timestampMs = fixedMs + 3_600_000L))
            // 将 12 点的那条普通九孔补录为焕彩
            assertTrue(store.upgradeHarvestItem("九孔", isRadiant = true, sessionId = "shore_new", timestampMs = fixedMs + 3_600_000L))

            val todaySummary = store.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-20", catalog = catalog)
            assertEquals(3, todaySummary.totalCount)
            assertEquals(2, todaySummary.radiantCount)
            assertEquals(1, todaySummary.regularCount)
            assertEquals(66.7, todaySummary.radiantSharePct, 1e-6)
            assertEquals(33.3, todaySummary.regularSharePct, 1e-6)

            val hourlyBars = FishingStatsChartCalculator.buildHarvestHourlySplitBars(todaySummary)
            assertEquals(2, hourlyBars.size)
            assertEquals("11", hourlyBars[0].label)
            assertEquals(2, hourlyBars[0].total)
            assertEquals(1, hourlyBars[0].radiant)
            assertEquals(1, hourlyBars[0].regular)
            assertEquals("12", hourlyBars[1].label)
            assertEquals(1, hourlyBars[1].total)
            assertEquals(1, hourlyBars[1].radiant)
            assertEquals(0, hourlyBars[1].regular)

            // 持久化重载后依然精准还原
            val reloaded = HarvestStatsStore(
                storageDir = dir,
                catalogProvider = { catalog },
                clock = { fixedMs },
                zoneId = shanghai,
            )
            val reloadedToday = reloaded.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-20", catalog = catalog)
            assertEquals(todaySummary.radiantCount, reloadedToday.radiantCount)
            assertEquals(todaySummary.regularCount, reloadedToday.regularCount)
            assertEquals(todaySummary.radiantHourlyCounts, reloadedToday.radiantHourlyCounts)
        } finally {
            dir.deleteRecursively()
        }
    }
}
