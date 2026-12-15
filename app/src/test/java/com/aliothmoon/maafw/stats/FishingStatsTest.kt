package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import java.io.File
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class FishingStatsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @After
    fun tearDown() {
        FishingStatsBus.resetForTest()
        LiveRunMetricsBus.default.reset()
    }

    @Test
    fun catalogCountsAndDisjointnessMatchDesktop() {
        assertEquals(41, FishRarityCatalog.GOLD_FISH_NAMES.size)
        assertEquals(68, FishRarityCatalog.PURPLE_FISH_NAMES.size)
        assertEquals(33, FishRarityCatalog.NORMAL_FISH_NAMES.size)
        assertEquals(41, FishRarityCatalog.EXTRA_FISH_NAMES.size)
        assertEquals(142, FishRarityCatalog.GOLD_FISH_NAMES.size + FishRarityCatalog.PURPLE_FISH_NAMES.size + FishRarityCatalog.NORMAL_FISH_NAMES.size)
        assertEquals(183, FishRarityCatalog.ALL_KNOWN_FISH_NAMES.size)
        assertEquals(79, FishRarityCatalog.OCR_FISH_ALIASES.size)

        assertTrue((FishRarityCatalog.GOLD_FISH_NAMES intersect FishRarityCatalog.PURPLE_FISH_NAMES).isEmpty())
        assertTrue((FishRarityCatalog.GOLD_FISH_NAMES intersect FishRarityCatalog.NORMAL_FISH_NAMES).isEmpty())
        assertTrue((FishRarityCatalog.PURPLE_FISH_NAMES intersect FishRarityCatalog.NORMAL_FISH_NAMES).isEmpty())
        assertTrue((FishRarityCatalog.EXTRA_FISH_NAMES intersect FishRarityCatalog.GOLD_FISH_NAMES).isEmpty())
        assertTrue((FishRarityCatalog.EXTRA_FISH_NAMES intersect FishRarityCatalog.PURPLE_FISH_NAMES).isEmpty())
        assertTrue((FishRarityCatalog.EXTRA_FISH_NAMES intersect FishRarityCatalog.NORMAL_FISH_NAMES).isEmpty())

        for (gold in FishRarityCatalog.GOLD_FISH_NAMES) {
            assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity(gold))
        }
        for (purple in FishRarityCatalog.PURPLE_FISH_NAMES) {
            assertEquals(FishRarity.PURPLE, FishRarityCatalog.resolveRarity(purple))
        }
        for (normal in FishRarityCatalog.NORMAL_FISH_NAMES) {
            assertEquals(FishRarity.NORMAL, FishRarityCatalog.resolveRarity(normal))
        }
    }

    @Test
    fun catalogTraditionalAliasesAndObservedHintFallback() {
        // 繁转简
        assertEquals("红月雷龙", FishRarityCatalog.normalizeFishName("紅月雷龍"))
        assertEquals("红月雷龙", FishRarityCatalog.canonicalDisplayName("紅月雷龍"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("紅月雷龍"))
        assertEquals("银龙鱼", FishRarityCatalog.canonicalDisplayName("銀龍魚"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("鰉魚"))

        // 全部 79 个 OCR 错别字别名都能归一化到标准官方鱼名并命中已知图鉴（核心图鉴命中固有品质）
        for ((alias, canonical) in FishRarityCatalog.OCR_FISH_ALIASES) {
            assertEquals("alias=$alias", canonical, FishRarityCatalog.normalizeFishName(alias))
            assertEquals("alias=$alias", canonical, FishRarityCatalog.canonicalDisplayName(alias))
            assertTrue("alias=$alias should be known species", FishRarityCatalog.isKnownSpecies(alias))
            if (canonical in FishRarityCatalog.EXTRA_FISH_NAMES) {
                assertNull("extra alias=$alias should not force core rarity", FishRarityCatalog.lookupSpeciesRarity(alias))
            } else {
                assertNotNull("alias=$alias should resolve core rarity", FishRarityCatalog.lookupSpeciesRarity(alias))
            }
        }
        assertFalse("金黄突额隆头鱼" in FishRarityCatalog.EXTRA_FISH_NAMES)
        assertEquals("黄金突额隆头鱼", FishRarityCatalog.normalizeFishName("金黄突额隆头鱼"))
        assertEquals("黄金突额隆头鱼", FishRarityCatalog.canonicalDisplayName("金黄突额隆头鱼"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.lookupSpeciesRarity("金黄突额隆头鱼"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("金黄突额隆头鱼", observedHint = "normal"))
        assertTrue(FishRarityCatalog.isKnownSpecies("金黄突额隆头鱼"))
        assertEquals("赤魟", FishRarityCatalog.canonicalDisplayName("赤红"))
        assertEquals(FishRarity.PURPLE, FishRarityCatalog.resolveRarity("赤红"))
        assertEquals("虎河鲀", FishRarityCatalog.canonicalDisplayName("虎河豚"))
        assertEquals(FishRarity.PURPLE, FishRarityCatalog.resolveRarity("虎河豚"))
        assertEquals("玫瑰鿕", FishRarityCatalog.canonicalDisplayName("玫瑰鲃"))
        assertEquals("玫瑰鿕", FishRarityCatalog.canonicalDisplayName("玫瑰䰾"))
        assertEquals(FishRarity.PURPLE, FishRarityCatalog.resolveRarity("玫瑰鲃"))

        // 已知普通鱼不受反光误判的 observedHint 影响
        assertEquals(FishRarity.NORMAL, FishRarityCatalog.resolveRarity("草鱼", observedHint = "gold"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("蓝鳍金枪鱼", observedHint = "normal"))

        // 未知 / 扩展图鉴 / 未识别鱼种回退 observedHint
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("金龙鱼", observedHint = "gold"))
        assertEquals(FishRarity.UNKNOWN, FishRarityCatalog.resolveRarity("金龙鱼", observedHint = null))
        assertEquals(FishRarity.PURPLE, FishRarityCatalog.resolveRarity("", observedHint = "purple"))
        assertEquals(FishRarity.UNKNOWN, FishRarityCatalog.resolveRarity(null, observedHint = null))
        assertEquals("未知新鱼", FishRarityCatalog.canonicalDisplayName("  未知新鱼  "))
    }

    @Test
    fun gameDayKeyUsesSixAmCutoff() {
        val shanghai = ZoneId.of("Asia/Shanghai")

        val beforeCutoff = ZonedDateTime.of(2026, 4, 10, 5, 59, 59, 0, shanghai).toInstant().toEpochMilli()
        val atCutoff = ZonedDateTime.of(2026, 4, 10, 6, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        val midnight = ZonedDateTime.of(2026, 4, 10, 0, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        val monthRollover = ZonedDateTime.of(2026, 4, 1, 2, 30, 0, 0, shanghai).toInstant().toEpochMilli()

        assertEquals("2026-04-09", serverGameDayKey(beforeCutoff, shanghai))
        assertEquals("2026-04-10", serverGameDayKey(atCutoff, shanghai))
        assertEquals("2026-04-09", serverGameDayKey(midnight, shanghai))
        assertEquals("2026-03-31", serverGameDayKey(monthRollover, shanghai))
    }

    @Test
    fun efficiencyCalculationsGuardThresholdsAndBounds() {
        // 每分钟钓获：durationSecs < 10 或 catches <= 0 归零
        assertEquals(0.0, calcCatchesPerMinute(0, 600), 1e-9)
        assertEquals(0.0, calcCatchesPerMinute(5, 9), 1e-9)
        assertEquals(30.0, calcCatchesPerMinute(5, 10), 1e-9)
        assertEquals(1.67, calcCatchesPerMinute(5, 180), 1e-9)

        // 预计每小时钓获：durationSecs < 15 或 catches <= 0 归零
        assertEquals(0.0, calcEstimatedCatchesPerHour(0, 3600), 1e-9)
        assertEquals(0.0, calcEstimatedCatchesPerHour(3, 14), 1e-9)
        assertEquals(720.0, calcEstimatedCatchesPerHour(3, 15), 1e-9)
        assertEquals(66.7, calcEstimatedCatchesPerHour(10, 540), 1e-9)

        // 收竿率：防除零、限幅 [0.0, 100.0]
        assertEquals(0.0, calcCatchRatePct(3, 0), 1e-9)
        assertEquals(0.0, calcCatchRatePct(0, 10), 1e-9)
        assertEquals(66.7, calcCatchRatePct(2, 3), 1e-9)
        assertEquals(100.0, calcCatchRatePct(12, 10), 1e-9)
    }

    @Test
    fun parsePetitMetricLinePreservesBooleanFlagsInExtras() {
        val line = """@@PETIT:METRIC@@ {"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_1_1","fish_name":"虎河豚","is_radiant":true,"is_new":false,"is_gold_shadow":true,"casts":4,"catches":2,"red_events":1,"eats":1,"escaped":1,"timeouts":0,"duration_s":75.4}"""
        val payload = parsePetitMetricLine(line)
        assertNotNull(payload)
        payload!!

        assertEquals("coastal_fishing", payload.task)
        assertEquals("fish_catch", payload.phase)
        assertEquals("coastal", payload.extras["mode"])
        assertEquals("coastal_1_1", payload.extras["session_id"])
        assertEquals("虎河豚", payload.extras["fish_name"])
        assertEquals("true", payload.extras["is_radiant"])
        assertEquals("false", payload.extras["is_new"])
        assertEquals("true", payload.extras["is_gold_shadow"])
        assertFalse("is_radiant" in payload.counters)
        assertFalse("is_new" in payload.counters)
        assertFalse("is_gold_shadow" in payload.counters)
        assertEquals(4.0, payload.counters["casts"]!!, 1e-9)
        assertEquals(2.0, payload.counters["catches"]!!, 1e-9)
        assertEquals(75.4, payload.counters["duration_s"]!!, 1e-9)

        // 空鱼名不写入 extras，表示未识别
        val unidLine = """@@PETIT:METRIC@@ {"phase":"fish_catch","mode":"spot","session_id":"s1","fish_name":"","is_radiant":false,"casts":1,"catches":1,"duration_s":20.0}"""
        val unidPayload = parsePetitMetricLine(unidLine)!!
        assertNull(unidPayload.extras["fish_name"])
        assertEquals("false", unidPayload.extras["is_radiant"])
    }

    @Test
    fun pondModePersistsConfirmedUnnamedCatchAndDoesNotCountAStoppedAttempt() {
        val dir = File(tempFolder.root, "pond-history")
        val store = FishingStatsStore(dir)
        fun emit(body: String) {
            store.onMetric(parsePetitMetricLine("@@PETIT:METRIC@@ $body")!!)
        }
        emit("""{"task":"PetitInlandLakeFishing","mode":"pond","phase":"fish_session_start","session_id":"pond-confirmed"}""")
        emit("""{"task":"PetitInlandLakeFishing","mode":"pond","phase":"fish_catch","session_id":"pond-confirmed","fish_name":"","catches":1,"casts":2,"duration_s":17}""")
        emit("""{"task":"PetitInlandLakeFishing","mode":"pond","phase":"fish_session_end","session_id":"pond-confirmed","status":"completed","catches":1,"casts":2,"duration_s":18}""")
        emit("""{"task":"PetitInlandLakeFishing","mode":"pond","phase":"fish_session_start","session_id":"pond-stopped"}""")
        emit("""{"task":"PetitInlandLakeFishing","mode":"pond","phase":"fish_session_end","session_id":"pond-stopped","status":"stopped","catches":0,"casts":1,"duration_s":8}""")
        val stored = FishingStatsStore(dir).state.value
        assertEquals(1, stored.totalCatches)
        assertEquals(1, stored.unidentifiedCatches)
        assertEquals(1, stored.byMode[FishingMode.POND]?.catches)
        assertEquals(2, stored.byMode[FishingMode.POND]?.sessions)
        assertNull(stored.byMode[FishingMode.SPOT])
        assertNull(stored.activeSessionId)
    }

    @Test
    fun endToEndSessionLifecycleThroughLiveRunMetricsBusAndPersistence() {
        val zone = ZoneId.of("Asia/Shanghai")
        var nowMs = ZonedDateTime.of(2026, 4, 10, 10, 0, 0, 0, zone).toInstant().toEpochMilli()
        val statsDir = File(tempFolder.root, "fishing_stats")
        FishingStatsBus.initialize(statsDir, clock = { nowMs }, zoneId = zone)

        fun emit(jsonLine: String) {
            val payload = parsePetitMetricLine("@@PETIT:METRIC@@ $jsonLine")
            assertNotNull("Failed to parse: $jsonLine", payload)
            LiveRunMetricsBus.recordMetric(payload!!)
        }

        // 1. 开场
        emit("""{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"coastal_100_1"}""")
        val afterStart = FishingStatsBus.state.value
        assertEquals("coastal_100_1", afterStart.activeSessionId)
        assertEquals(1, afterStart.totalSessions)
        assertEquals(1, afterStart.activeDays)

        // 2. 金品质 + 金影 + 新图鉴
        nowMs += 30_000L
        emit("""{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_100_1","fish_name":"蓝鳍金枪鱼","is_radiant":false,"is_new":true,"is_gold_shadow":true,"casts":1,"catches":1,"red_events":2,"eats":0,"escaped":0,"timeouts":0,"duration_s":30.0}""")

        // 3. 紫品质（OCR 错别字 虎河豚 -> 虎河鲀）+ 焕彩
        nowMs += 30_000L
        emit("""{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_100_1","fish_name":"虎河豚","is_radiant":true,"is_new":false,"is_gold_shadow":false,"casts":3,"catches":2,"red_events":3,"eats":1,"escaped":1,"timeouts":0,"duration_s":60.0}""")

        // 4. 普通品质（即使误带 toast_rarity=gold 也归普通）
        nowMs += 40_000L
        emit("""{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_100_1","fish_name":"草鱼","toast_rarity":"gold","is_radiant":false,"is_new":false,"is_gold_shadow":false,"casts":4,"catches":3,"red_events":3,"eats":1,"escaped":1,"timeouts":0,"duration_s":100.0}""")

        // 5. 未识别鱼种，无品质提示 -> unknown + unidentified
        nowMs += 40_000L
        emit("""{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_100_1","fish_name":"","is_radiant":false,"is_new":false,"is_gold_shadow":false,"casts":5,"catches":4,"red_events":4,"eats":1,"escaped":1,"timeouts":1,"duration_s":140.0}""")

        // 6. 未识别鱼种，带 toast_rarity="gold" -> goldRarityCatches + unidentified
        nowMs += 60_000L
        emit("""{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"coastal_100_1","fish_name":"","toast_rarity":"gold","is_radiant":true,"is_new":false,"is_gold_shadow":true,"casts":6,"catches":5,"red_events":5,"eats":2,"escaped":1,"timeouts":1,"duration_s":200.0}""")

        // 7. 收尾
        nowMs += 40_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"coastal_100_1","status":"completed","casts":8,"catches":5,"radiant_catches":2,"new_catches":1,"red_events":5,"eats":2,"escaped":2,"timeouts":1,"duration_s":240.0}""")

        val snap = FishingStatsBus.state.value
        assertNull(snap.activeSessionId)
        assertEquals(1, snap.totalSessions)
        assertEquals(8, snap.totalCasts)
        assertEquals(5, snap.totalCatches)
        assertEquals(2, snap.goldRarityCatches) // 蓝鳍金枪鱼 + 未识别金 toast
        assertEquals(1, snap.purpleRarityCatches) // 虎河鲀
        assertEquals(1, snap.normalRarityCatches) // 草鱼
        assertEquals(1, snap.unknownRarityCatches) // 未识别无 toast
        assertEquals(
            snap.totalCatches,
            snap.goldRarityCatches + snap.purpleRarityCatches + snap.normalRarityCatches + snap.unknownRarityCatches,
        )
        assertEquals(2, snap.unidentifiedCatches)
        assertEquals(2, snap.goldShadowCatches)
        assertEquals(2, snap.radiantCatches)
        assertEquals(1, snap.newCatches)
        assertEquals(2, snap.totalEats)
        assertEquals(2, snap.totalEscaped)
        assertEquals(1, snap.totalTimeouts)
        assertEquals(5, snap.totalRedEvents)
        assertEquals(240L, snap.totalDurationSecs)
        assertEquals(1.25, snap.catchesPerMinute, 1e-9)
        assertEquals(75.0, snap.estimatedCatchesPerHour, 1e-9)
        assertEquals(75.0, snap.bestCatchesPerHour, 1e-9)
        assertEquals(62.5, snap.catchRatePct, 1e-9)

        // 物种明细中 虎河豚 已归一化为 虎河鲀 且带 1 次焕彩
        val puffer = snap.speciesBreakdown.first { it.name == "虎河鲀" }
        assertEquals(FishRarity.PURPLE, puffer.rarity)
        assertEquals(1, puffer.count)
        assertEquals(1, puffer.radiantCount)
        assertEquals(20.0, puffer.sharePct, 1e-9)

        // 校验磁盘原子落盘且无遗留 .tmp 文件，新实例重载一致
        val ledgerFile = File(statsDir, FishingStatsStore.LEDGER_FILE_NAME)
        val tmpFile = File(statsDir, "${FishingStatsStore.LEDGER_FILE_NAME}.tmp")
        assertTrue(ledgerFile.exists())
        assertFalse(tmpFile.exists())

        val reloadedStore = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone)
        assertEquals(snap, reloadedStore.state.value)
    }

    @Test
    fun multiDayMultiModeAggregationAndDynamicFiltering() {
        val zone = ZoneId.of("Asia/Shanghai")
        val day1Ms = ZonedDateTime.of(2026, 4, 9, 22, 0, 0, 0, zone).toInstant().toEpochMilli()
        val day1LateNightMs = ZonedDateTime.of(2026, 4, 10, 3, 30, 0, 0, zone).toInstant().toEpochMilli() // 06:00 前归属 2026-04-09
        val day2Ms = ZonedDateTime.of(2026, 4, 10, 9, 0, 0, 0, zone).toInstant().toEpochMilli()

        val sessions = listOf(
            FishingSessionRecord(
                sessionId = "s_coastal_1",
                dayKey = serverGameDayKey(day1Ms, zone),
                mode = FishingMode.COASTAL.wire,
                startedAtMs = day1Ms,
                updatedAtMs = day1Ms + 600_000L,
                endedAtMs = day1Ms + 600_000L,
                durationSecs = 600L,
                status = FishingSessionRecord.STATUS_COMPLETED,
                casts = 10,
                catches = 6,
                goldRarityCatches = 2,
                purpleRarityCatches = 2,
                normalRarityCatches = 2,
                radiantCatches = 1,
                fishCounts = mapOf("蓝鳍金枪鱼" to 2, "虎河豚" to 2, "草鱼" to 2),
                radiantFishCounts = mapOf("蓝鳍金枪鱼" to 1),
            ),
            FishingSessionRecord(
                sessionId = "s_river_1",
                dayKey = serverGameDayKey(day1LateNightMs, zone),
                mode = FishingMode.RIVER.wire,
                startedAtMs = day1LateNightMs,
                updatedAtMs = day1LateNightMs + 300_000L,
                endedAtMs = day1LateNightMs + 300_000L,
                durationSecs = 300L,
                status = FishingSessionRecord.STATUS_COMPLETED,
                casts = 5,
                catches = 4,
                goldRarityCatches = 1,
                purpleRarityCatches = 3,
                fishCounts = mapOf("红月雷龙" to 1, "虎河鲀" to 3),
            ),
            FishingSessionRecord(
                sessionId = "s_bridge_1",
                dayKey = serverGameDayKey(day2Ms, zone),
                mode = FishingMode.BAZAAR_BRIDGE.wire,
                startedAtMs = day2Ms,
                updatedAtMs = day2Ms + 600_000L,
                endedAtMs = day2Ms + 600_000L,
                durationSecs = 600L,
                status = FishingSessionRecord.STATUS_COMPLETED,
                casts = 10,
                catches = 10,
                goldRarityCatches = 0,
                purpleRarityCatches = 4,
                normalRarityCatches = 6,
                fishCounts = mapOf("三色锦鲤" to 4, "草鱼" to 6),
            ),
        )

        // 1. 全部汇总：3 场覆盖 2 个游戏日（凌晨 3:30 归属 2026-04-09）
        val all = FishingStatsAggregator.aggregateSessions(sessions)
        assertEquals(2, all.activeDays)
        assertEquals(listOf("2026-04-10", "2026-04-09"), all.days.keys.toList())
        assertEquals(20, all.totalCatches)
        assertEquals(1500L, all.totalDurationSecs)
        assertEquals(0.8, all.catchesPerMinute, 1e-9)
        assertEquals(48.0, all.estimatedCatchesPerHour, 1e-9)
        assertEquals(60.0, all.bestCatchesPerHour, 1e-9) // s_bridge_1: 10 in 600s = 60/h
        assertEquals(3, all.byMode.size)
        assertEquals(6, all.byMode[FishingMode.COASTAL]?.catches)
        assertEquals(4, all.byMode[FishingMode.RIVER]?.catches)
        assertEquals(10, all.byMode[FishingMode.BAZAAR_BRIDGE]?.catches)

        // 虎河豚（s_coastal_1）与 虎河鲀（s_river_1）合并计数为 5
        val mergedPuffer = all.speciesBreakdown.first { it.name == "虎河鲀" }
        assertEquals(5, mergedPuffer.count)

        // 2. 按单日筛选（2026-04-09）
        val day1Only = FishingStatsAggregator.aggregateSessions(sessions, dayKeysFilter = setOf("2026-04-09"))
        assertEquals(1, day1Only.activeDays)
        assertEquals(2, day1Only.totalSessions)
        assertEquals(10, day1Only.totalCatches)
        assertEquals(900L, day1Only.totalDurationSecs)
        assertEquals(40.0, day1Only.estimatedCatchesPerHour, 1e-9)

        // 3. 按模式筛选（RIVER）
        val riverOnly = FishingStatsAggregator.aggregateSessions(sessions, modeFilter = FishingMode.RIVER)
        assertEquals(1, riverOnly.totalSessions)
        assertEquals(4, riverOnly.totalCatches)
        assertEquals(48.0, riverOnly.estimatedCatchesPerHour, 1e-9)

        // 4. 按鱼种筛选（传 OCR 别名 虎河豚，仍能命中两场并重算该鱼种效率与 100% 紫品质占比）
        val pufferOnly = FishingStatsAggregator.aggregateSessions(sessions, speciesFilter = "虎河豚")
        assertEquals(2, pufferOnly.totalSessions)
        assertEquals(5, pufferOnly.totalCatches)
        assertEquals(0, pufferOnly.goldRarityCatches)
        assertEquals(5, pufferOnly.purpleRarityCatches)
        assertEquals(100.0, pufferOnly.purpleSharePct, 1e-9)
        assertEquals(900L, pufferOnly.totalDurationSecs)
        assertEquals(20.0, pufferOnly.estimatedCatchesPerHour, 1e-9)
    }

    @Test
    fun corruptLedgerDegradesSafelyAndDeleteDayOrClearAllPersists() {
        val zone = ZoneId.of("Asia/Shanghai")
        val statsDir = File(tempFolder.root, "corrupt_and_delete")
        statsDir.mkdirs()
        val ledgerFile = File(statsDir, FishingStatsStore.LEDGER_FILE_NAME)
        ledgerFile.writeText("{ broken json !!!", Charsets.UTF_8)

        // 损坏文件不崩溃，降级为空账本
        var nowMs = ZonedDateTime.of(2026, 4, 9, 12, 0, 0, 0, zone).toInstant().toEpochMilli()
        val store = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone)
        assertEquals(0, store.state.value.totalSessions)
        assertEquals(0, store.state.value.totalCatches)

        // 写入两天的记录
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_session_start","mode":"spot","session_id":"d1"}""")!!)
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_catch","mode":"spot","session_id":"d1","fish_name":"草鱼","casts":1,"catches":1,"duration_s":20}""")!!)
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_session_end","mode":"spot","session_id":"d1","status":"completed","casts":1,"catches":1,"duration_s":20}""")!!)

        nowMs = ZonedDateTime.of(2026, 4, 10, 12, 0, 0, 0, zone).toInstant().toEpochMilli()
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_session_start","mode":"assist","session_id":"d2"}""")!!)
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_catch","mode":"assist","session_id":"d2","fish_name":"红月雷龙","casts":2,"catches":1,"duration_s":30}""")!!)
        store.onMetric(parsePetitMetricLine("""@@PETIT:METRIC@@ {"phase":"fish_session_end","mode":"assist","session_id":"d2","status":"stopped","casts":2,"catches":1,"duration_s":30}""")!!)

        assertEquals(2, store.state.value.activeDays)
        assertEquals(2, store.state.value.totalCatches)

        // 删除单日 2026-04-09 并重载验证
        store.deleteDay("2026-04-09")
        assertEquals(1, store.state.value.activeDays)
        assertEquals(listOf("2026-04-10"), store.state.value.days.keys.toList())
        val afterDeleteReload = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone)
        assertEquals(1, afterDeleteReload.state.value.activeDays)
        assertEquals(1, afterDeleteReload.state.value.goldRarityCatches)

        // clearAll 清空并重载验证
        store.clearAll()
        assertEquals(0, store.state.value.totalSessions)
        assertEquals(0, store.state.value.totalCatches)
        val afterClearReload = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone)
        assertEquals(0, afterClearReload.state.value.totalSessions)
    }

    @Test
    fun interruptedSessionRecordsAndPersistsAttributionAndLegacyLedgerLoadsCleanly() {
        val zone = ZoneId.of("Asia/Shanghai")
        var nowMs = ZonedDateTime.of(2026, 4, 12, 10, 0, 0, 0, zone).toInstant().toEpochMilli()
        val statsDir = File(tempFolder.root, "interrupt_attribution")
        val store = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone)

        fun emit(body: String) {
            val payload = parsePetitMetricLine("@@PETIT:METRIC@@ $body")
            assertNotNull("Failed to parse metric: $body", payload)
            store.onMetric(payload!!)
        }

        // 1. no_catch_timeout 中断落账
        emit("""{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_nc"}""")
        nowMs += 300_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_nc","status":"interrupted","interrupt_reason":"no_catch_timeout","casts":3,"catches":0,"duration_s":300.0}""")

        // 2. coast_search_failed 中断落账
        nowMs += 10_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_csf"}""")
        nowMs += 25_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_csf","status":"interrupted","interrupt_reason":"coast_search_failed","casts":0,"catches":0,"duration_s":25.0}""")

        // 3. 手动停止优先：即便携带残留 stop_reason 也不落为 interruptReason
        nowMs += 10_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_stop"}""")
        nowMs += 15_000L
        emit("""{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_stop","status":"stopped","stop_reason":"coast_search_failed","casts":1,"catches":0,"duration_s":15.0}""")

        val reloaded = FishingStatsStore(statsDir, clock = { nowMs }, zoneId = zone).state.value
        val byId = reloaded.allSessions.associateBy { it.sessionId }
        assertEquals(FishingSessionRecord.STATUS_INTERRUPTED, byId["c_nc"]?.status)
        assertEquals(FishingSessionRecord.REASON_NO_CATCH_TIMEOUT, byId["c_nc"]?.interruptReason)
        assertEquals(FishingSessionRecord.STATUS_INTERRUPTED, byId["c_csf"]?.status)
        assertEquals(FishingSessionRecord.REASON_COAST_SEARCH_FAILED, byId["c_csf"]?.interruptReason)
        assertEquals(FishingSessionRecord.STATUS_STOPPED, byId["c_stop"]?.status)
        assertNull(byId["c_stop"]?.interruptReason)

        // 4. 向后兼容：不含 interruptReason 字段的旧版 ledger.json 必须无损反序列化
        val legacyDir = File(tempFolder.root, "legacy_ledger")
        legacyDir.mkdirs()
        File(legacyDir, FishingStatsStore.LEDGER_FILE_NAME).writeText(
            """
            {
              "schemaVersion": 1,
              "updatedAtMs": $nowMs,
              "sessions": [
                {
                  "sessionId": "legacy_01",
                  "dayKey": "2026-04-12",
                  "mode": "coastal",
                  "startedAtMs": ${nowMs - 120_000L},
                  "updatedAtMs": $nowMs,
                  "endedAtMs": $nowMs,
                  "durationSecs": 120,
                  "status": "interrupted",
                  "casts": 4,
                  "catches": 1,
                  "fishCounts": {"草鱼": 1}
                }
              ]
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )
        val legacyStore = FishingStatsStore(legacyDir, clock = { nowMs }, zoneId = zone).state.value
        assertEquals(1, legacyStore.totalSessions)
        assertEquals(1, legacyStore.totalCatches)
        val legacyRec = legacyStore.allSessions.single()
        assertEquals("legacy_01", legacyRec.sessionId)
        assertEquals(FishingSessionRecord.STATUS_INTERRUPTED, legacyRec.status)
        assertNull(legacyRec.interruptReason)
    }

    @Test
    fun stingrayEightSpeciesEightConfusableCharsNormalizeToCanonical() {
        val stems = listOf("赤", "花尾燕", "豹纹", "鞭尾", "黑斑条尾", "蓝斑条尾", "多鳞沙粒", "满天星黑白")
        val tails = listOf("红", "虹", "缸", "杠", "扛", "肛", "江", "工")
        for (stem in stems) {
            val expected = "${stem}魟"
            for (tail in tails) {
                val noisy = "$stem$tail"
                assertEquals(expected, FishRarityCatalog.normalizeFishName(noisy))
                assertEquals(expected, FishRarityCatalog.OCR_FISH_ALIASES[noisy])
            }
        }
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("花尾燕缸"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("花尾燕虹"))
        assertEquals(FishRarity.GOLD, FishRarityCatalog.resolveRarity("花尾燕杠"))
        assertEquals("红衫鱼", FishRarityCatalog.normalizeFishName("红衫鱼"))
        assertEquals("红绿灯鱼", FishRarityCatalog.normalizeFishName("红绿灯鱼"))
    }
}
