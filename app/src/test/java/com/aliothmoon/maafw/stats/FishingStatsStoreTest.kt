package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.parsePetitMetricLine
import java.io.File
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class FishingStatsStoreTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val shanghai: ZoneId = ZoneId.of("Asia/Shanghai")

    private fun epoch(year: Int, month: Int, day: Int, hour: Int, minute: Int, second: Int = 0): Long =
        ZonedDateTime.of(year, month, day, hour, minute, second, 0, shanghai).toInstant().toEpochMilli()

    private fun emit(store: FishingStatsStore, jsonBody: String) {
        val payload = parsePetitMetricLine("@@PETIT:METRIC@@ $jsonBody")
        assertNotNull("Failed to parse metric payload: $jsonBody", payload)
        store.onMetric(payload!!)
    }

    @Test
    fun rolloverSplitsContinuousSessionAcrossSixAmWithExactCounterConservation() {
        var nowMs = epoch(2026, 12, 11, 5, 50)
        val dir = File(tempFolder.root, "rollover_continuous")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_cross_1"}""")

        // 05:55 归属 2026-12-10 游戏日
        nowMs = epoch(2026, 12, 11, 5, 55)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_cross_1","fish_name":"蓝鳍金枪鱼","is_radiant":true,"is_new":true,"is_gold_shadow":true,"casts":3,"catches":1,"red_events":2,"eats":1,"escaped":1,"timeouts":0,"duration_s":300.0}""",
        )

        // 06:10 跨入 2026-12-11 游戏日再捕鱼
        nowMs = epoch(2026, 12, 11, 6, 10)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_cross_1","fish_name":"草鱼","is_radiant":false,"is_new":false,"is_gold_shadow":false,"casts":7,"catches":2,"red_events":3,"eats":2,"escaped":1,"timeouts":1,"duration_s":1200.0}""",
        )

        // 06:20 正常收尾
        nowMs = epoch(2026, 12, 11, 6, 20)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_cross_1","status":"completed","casts":9,"catches":2,"radiant_catches":1,"new_catches":1,"red_events":4,"eats":2,"escaped":2,"timeouts":1,"duration_s":1800.0}""",
        )

        val snap = store.snapshot()
        assertNull(snap.activeSessionId)
        assertEquals(2, snap.activeDays)
        assertEquals(2, snap.totalSessions)
        assertEquals(listOf("2026-12-11", "2026-12-10"), snap.days.keys.toList())

        // 全局总量严格守恒
        assertEquals(9, snap.totalCasts)
        assertEquals(2, snap.totalCatches)
        assertEquals(1, snap.goldRarityCatches)
        assertEquals(1, snap.normalRarityCatches)
        assertEquals(1, snap.radiantCatches)
        assertEquals(1, snap.newCatches)
        assertEquals(4, snap.totalRedEvents)
        assertEquals(2, snap.totalEats)
        assertEquals(2, snap.totalEscaped)
        assertEquals(1, snap.totalTimeouts)
        assertEquals(1800L, snap.totalDurationSecs)

        val day1 = snap.days.getValue("2026-12-10")
        val day2 = snap.days.getValue("2026-12-11")
        assertEquals(1, day1.sessions.size)
        assertEquals(1, day2.sessions.size)

        val slice1 = day1.sessions.single()
        val slice2 = day2.sessions.single()

        // 旧片置 completed + rolloverSplit=true + interruptReason=null，截止 06:00
        assertEquals("c_cross_1", slice1.sessionId)
        assertEquals("c_cross_1", slice1.parentSessionId)
        assertTrue(slice1.rolloverSplit)
        assertEquals(FishingSessionRecord.STATUS_COMPLETED, slice1.status)
        assertNull(slice1.interruptReason)
        assertEquals(epoch(2026, 12, 11, 6, 0), slice1.endedAtMs)
        assertEquals(600L, slice1.durationSecs)
        assertEquals(3, slice1.casts)
        assertEquals(1, slice1.catches)
        assertEquals(1, slice1.goldRarityCatches)
        assertEquals(1, slice1.radiantCatches)
        assertEquals(mapOf("蓝鳍金枪鱼" to 1), slice1.fishCounts)
        assertEquals(mapOf("蓝鳍金枪鱼" to 1), slice1.radiantFishCounts)

        // 新片承接 06:00 之后的全部增量
        assertEquals("c_cross_1__2026-12-11", slice2.sessionId)
        assertEquals("c_cross_1", slice2.parentSessionId)
        assertFalse(slice2.rolloverSplit)
        assertEquals(FishingSessionRecord.STATUS_COMPLETED, slice2.status)
        assertNull(slice2.interruptReason)
        assertEquals(epoch(2026, 12, 11, 6, 0), slice2.startedAtMs)
        assertEquals(epoch(2026, 12, 11, 6, 20), slice2.endedAtMs)
        assertEquals(1200L, slice2.durationSecs)
        assertEquals(6, slice2.casts)
        assertEquals(1, slice2.catches)
        assertEquals(1, slice2.normalRarityCatches)
        assertEquals(0, slice2.radiantCatches)
        assertEquals(1, slice2.timeouts)
        assertEquals(mapOf("草鱼" to 1), slice2.fishCounts)
        assertTrue(slice2.radiantFishCounts.isEmpty())

        // 重载磁盘账本与家族查询一致
        val reloaded = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)
        assertEquals(snap, reloaded.snapshot())
        assertEquals(listOf("c_cross_1", "c_cross_1__2026-12-11"), reloaded.querySessionFamily("c_cross_1").map { it.sessionId })
    }

    @Test
    fun rolloverOnSessionEndPreservesOldSliceCompletedAndAttributesInterruptReasonToTailSlice() {
        var nowMs = epoch(2026, 12, 11, 5, 55)
        val dir = File(tempFolder.root, "rollover_end_only")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_end_timeout"}""")
        nowMs = epoch(2026, 12, 11, 5, 56)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_end_timeout","fish_name":"虎河鲀","casts":3,"catches":1,"duration_s":60.0}""",
        )

        // 06:08 仅收到无鱼获超时结束事件（06:00 后多抛 3 空竿 + 2 次超时）
        nowMs = epoch(2026, 12, 11, 6, 8)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_end_timeout","status":"interrupted","interrupt_reason":"no_catch_timeout","casts":6,"catches":1,"timeouts":2,"duration_s":780.0}""",
        )

        val snap = store.snapshot()
        assertEquals(2, snap.activeDays)
        assertEquals(6, snap.totalCasts)
        assertEquals(1, snap.totalCatches)
        assertEquals(2, snap.totalTimeouts)
        assertEquals(780L, snap.totalDurationSecs)

        val oldSlice = snap.days.getValue("2026-12-10").sessions.single()
        assertEquals(FishingSessionRecord.STATUS_COMPLETED, oldSlice.status)
        assertTrue(oldSlice.rolloverSplit)
        assertNull(oldSlice.interruptReason)
        assertEquals(3, oldSlice.casts)
        assertEquals(1, oldSlice.catches)
        assertEquals(0, oldSlice.timeouts)
        assertEquals(300L, oldSlice.durationSecs)

        val tailSlice = snap.days.getValue("2026-12-11").sessions.single()
        assertEquals(FishingSessionRecord.STATUS_INTERRUPTED, tailSlice.status)
        assertFalse(tailSlice.rolloverSplit)
        assertEquals(FishingSessionRecord.REASON_NO_CATCH_TIMEOUT, tailSlice.interruptReason)
        assertEquals(3, tailSlice.casts)
        assertEquals(0, tailSlice.catches)
        assertEquals(2, tailSlice.timeouts)
        assertEquals(480L, tailSlice.durationSecs)
        assertEquals("c_end_timeout", tailSlice.parentSessionId)
    }

    @Test
    fun idlePreSixAmStartMovesToNewGameDayWithoutCreatingEmptyGhostSlice() {
        var nowMs = epoch(2026, 12, 11, 5, 58)
        val dir = File(tempFolder.root, "rollover_no_ghost")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_idle_start"}""")

        // 05:58 到 06:00 全程 0 抛竿 0 钓获，06:03 才开始首竿上鱼
        nowMs = epoch(2026, 12, 11, 6, 3)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_idle_start","fish_name":"鲫鱼","casts":1,"catches":1,"duration_s":300.0}""",
        )

        nowMs = epoch(2026, 12, 11, 6, 5)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_idle_start","status":"completed","casts":2,"catches":1,"duration_s":420.0}""",
        )

        val snap = store.snapshot()
        assertEquals(1, snap.activeDays)
        assertEquals(listOf("2026-12-11"), snap.days.keys.toList())
        assertEquals(1, snap.totalSessions)
        assertEquals(2, snap.totalCasts)
        assertEquals(1, snap.totalCatches)
        assertEquals(420L, snap.totalDurationSecs)

        val only = snap.allSessions.single()
        assertEquals("2026-12-11", only.dayKey)
        assertFalse(only.rolloverSplit)
        assertEquals(epoch(2026, 12, 11, 6, 0), only.startedAtMs)
    }

    @Test
    fun multiDayOver24HoursSessionSkipsEmptyMiddleDayAndConservesTotals() {
        var nowMs = epoch(2026, 12, 11, 5, 50)
        val dir = File(tempFolder.root, "rollover_multi_day")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"river_fishing","phase":"fish_session_start","mode":"river","session_id":"r_long"}""")
        nowMs = epoch(2026, 12, 11, 5, 55)
        emit(
            store,
            """{"task":"river_fishing","phase":"fish_catch","mode":"river","session_id":"r_long","fish_name":"红月雷龙","casts":2,"catches":1,"duration_s":300.0}""",
        )

        // 跨越超过 24 小时，跳过 2026-12-11 整日，在 2026-12-12 07:00 才再次捕鱼收尾
        nowMs = epoch(2026, 12, 12, 7, 0)
        emit(
            store,
            """{"task":"river_fishing","phase":"fish_catch","mode":"river","session_id":"r_long","fish_name":"草鱼","casts":5,"catches":2,"duration_s":90600.0}""",
        )
        nowMs = epoch(2026, 12, 12, 7, 10)
        emit(
            store,
            """{"task":"river_fishing","phase":"fish_session_end","mode":"river","session_id":"r_long","status":"completed","casts":6,"catches":2,"duration_s":91200.0}""",
        )

        val snap = store.snapshot()
        assertEquals(2, snap.activeDays)
        assertEquals(listOf("2026-12-12", "2026-12-10"), snap.days.keys.toList())
        assertFalse("2026-12-11" in snap.days)
        assertEquals(6, snap.totalCasts)
        assertEquals(2, snap.totalCatches)
        assertEquals(91200L, snap.totalDurationSecs)

        val firstSlice = snap.days.getValue("2026-12-10").sessions.single()
        val lastSlice = snap.days.getValue("2026-12-12").sessions.single()
        assertTrue(firstSlice.rolloverSplit)
        assertEquals(600L, firstSlice.durationSecs)
        assertEquals(epoch(2026, 12, 11, 6, 0), firstSlice.endedAtMs)
        assertEquals(epoch(2026, 12, 12, 6, 0), lastSlice.startedAtMs)
        assertEquals(90600L, lastSlice.durationSecs)
        assertEquals(4, lastSlice.casts)
        assertEquals(1, lastSlice.catches)
    }

    @Test
    fun legacyLedgerWithoutRolloverFieldsDeserializesAndSanitizesCleanly() {
        val nowMs = epoch(2026, 12, 12, 10, 0)
        val dir = File(tempFolder.root, "legacy_schema_v1")
        dir.mkdirs()
        File(dir, FishingStatsStore.LEDGER_FILE_NAME).writeText(
            """
            {
              "schemaVersion": 1,
              "updatedAtMs": $nowMs,
              "sessions": [
                {
                  "sessionId": "legacy_pre_376",
                  "dayKey": "2026-12-12",
                  "mode": "coastal",
                  "startedAtMs": ${nowMs - 300_000L},
                  "updatedAtMs": $nowMs,
                  "endedAtMs": $nowMs,
                  "durationSecs": 300,
                  "status": "completed",
                  "casts": 8,
                  "catches": 5,
                  "fishCounts": {"金黄突额隆头鱼": 2, "草鱼": 3}
                }
              ]
            }
            """.trimIndent(),
            Charsets.UTF_8,
        )

        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)
        val rec = store.snapshot().allSessions.single()
        assertEquals("legacy_pre_376", rec.sessionId)
        assertFalse(rec.rolloverSplit)
        assertNull(rec.parentSessionId)
        assertEquals(2, rec.goldRarityCatches)
        assertEquals(3, rec.normalRarityCatches)
        assertEquals(mapOf("黄金突额隆头鱼" to 2, "草鱼" to 3), rec.fishCounts)
    }

    @Test
    fun catchRateIsCappedAt100PctAcrossAllFourAggregationLayers() {
        val nowMs = epoch(2026, 12, 12, 12, 0)
        val overCastSession = FishingSessionRecord(
            sessionId = "s_530_over",
            dayKey = "2026-12-12",
            mode = FishingMode.COASTAL.wire,
            startedAtMs = nowMs - 3600_000L,
            updatedAtMs = nowMs,
            endedAtMs = nowMs,
            durationSecs = 3600L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 772,
            catches = 838,
            normalRarityCatches = 838,
            fishCounts = mapOf("草鱼" to 838),
        )
        val zeroCastSession = FishingSessionRecord(
            sessionId = "s_530_zero",
            dayKey = "2026-12-11",
            mode = FishingMode.POND.wire,
            startedAtMs = nowMs - 86_400_000L,
            updatedAtMs = nowMs - 86_000_000L,
            endedAtMs = nowMs - 86_000_000L,
            durationSecs = 400L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 0,
            catches = 5,
            normalRarityCatches = 5,
            fishCounts = mapOf("鲫鱼" to 5),
        )

        // 1. 纯函数与单场模型层
        assertEquals(100.0, calcCatchRatePct(838, 772), 1e-9)
        assertEquals(0.0, calcCatchRatePct(5, 0), 1e-9)
        assertEquals(100.0, overCastSession.catchRatePct, 1e-9)
        assertEquals(0.0, zeroCastSession.catchRatePct, 1e-9)

        // 2. 单日、全局、分模式汇总层全部封顶 100.0%
        val snap = FishingStatsAggregator.aggregateSessions(listOf(overCastSession, zeroCastSession))
        assertEquals(100.0, snap.catchRatePct, 1e-9)
        assertEquals(100.0, snap.days.getValue("2026-12-12").catchRatePct, 1e-9)
        assertEquals(0.0, snap.days.getValue("2026-12-11").catchRatePct, 1e-9)
        assertEquals(100.0, snap.byMode.getValue(FishingMode.COASTAL).catchRatePct, 1e-9)
        assertEquals(0.0, snap.byMode.getValue(FishingMode.POND).catchRatePct, 1e-9)
    }

    @Test
    fun readOnlySummaryQueriesAggregateSingleRunAcrossRolloverAndToday() {
        var nowMs = epoch(2026, 12, 11, 5, 55)
        val runStartMs = nowMs
        val dir = File(tempFolder.root, "summary_queries")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_sum"}""")
        nowMs = epoch(2026, 12, 11, 5, 58)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_sum","fish_name":"蓝鳍金枪鱼","is_radiant":true,"casts":2,"catches":1,"eats":1,"duration_s":180.0}""",
        )
        nowMs = epoch(2026, 12, 11, 6, 4)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_sum","fish_name":"虎河鲀","casts":5,"catches":2,"eats":1,"escaped":1,"duration_s":540.0}""",
        )
        nowMs = epoch(2026, 12, 11, 6, 6)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_sum","status":"interrupted","interrupt_reason":"bag_full","casts":6,"catches":2,"radiant_catches":1,"eats":1,"escaped":1,"timeouts":1,"duration_s":660.0}""",
        )

        // 单轮窗口横跨 06:00，自动汇总前后两片并取末片中断原因
        val runSummary = store.queryRunSummary(windowStartMs = runStartMs, windowEndMs = nowMs)
        assertFalse(runSummary.isEmpty)
        assertEquals(listOf("2026-12-11", "2026-12-10"), runSummary.dayKeys)
        assertEquals(2, runSummary.sessions)
        assertEquals(660L, runSummary.durationSecs)
        assertEquals(6, runSummary.casts)
        assertEquals(2, runSummary.catches)
        assertEquals(1, runSummary.goldRarityCatches)
        assertEquals(1, runSummary.purpleRarityCatches)
        assertEquals(1, runSummary.radiantCatches)
        assertEquals(1, runSummary.eats)
        assertEquals(1, runSummary.escaped)
        assertEquals(1, runSummary.timeouts)
        assertEquals(2, runSummary.rareSpecies.size)
        assertEquals("蓝鳍金枪鱼", runSummary.rareSpecies[0].name)
        assertEquals("虎河鲀", runSummary.rareSpecies[1].name)
        assertEquals(FishingSessionRecord.STATUS_INTERRUPTED, runSummary.latestStatus)
        assertEquals(FishingSessionRecord.REASON_BAG_FULL, runSummary.latestInterruptReason)
        assertTrue(runSummary.hasRolloverSplit)

        // 今日（2026-12-11）只读小结仅包含 06:00 后切片
        val todaySummary = store.queryTodaySummary()
        assertEquals(listOf("2026-12-11"), todaySummary.dayKeys)
        assertEquals(1, todaySummary.sessions)
        assertEquals(1, todaySummary.catches)
        assertEquals(4, todaySummary.casts)
        assertEquals(mapOf("虎河鲀" to 1), todaySummary.fishCounts)
        assertFalse(todaySummary.hasRolloverSplit)
    }

    @Test
    fun reloadMidSessionRecoversRolloverBaselineWithoutDoubleCounting() {
        var nowMs = epoch(2026, 12, 11, 5, 50)
        val dir = File(tempFolder.root, "rollover_reload_recovery")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_reload"}""")
        nowMs = epoch(2026, 12, 11, 5, 55)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_reload","fish_name":"草鱼","casts":2,"catches":1,"duration_s":300.0}""",
        )
        nowMs = epoch(2026, 12, 11, 6, 5)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_reload","fish_name":"鲫鱼","casts":5,"catches":2,"duration_s":900.0}""",
        )

        // 模拟运行中外部触发 reload()，清空内存状态表后仍继续收到同一场的 end 事件
        store.reload()
        nowMs = epoch(2026, 12, 11, 6, 10)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_reload","status":"completed","casts":7,"catches":2,"duration_s":1200.0}""",
        )

        val snap = store.snapshot()
        assertEquals(7, snap.totalCasts)
        assertEquals(2, snap.totalCatches)
        assertEquals(1200L, snap.totalDurationSecs)
        assertEquals(2, snap.days.getValue("2026-12-10").casts)
        assertEquals(5, snap.days.getValue("2026-12-11").casts)
    }

    @Test
    fun threeLedgerTimeoutSplitPreservesConservationAcrossRolloverAndLegacyLedger() {
        var nowMs = epoch(2026, 12, 11, 5, 52)
        val runStartMs = nowMs
        val dir = File(tempFolder.root, "three_ledger_rollover")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_3ledger"}""")
        nowMs = epoch(2026, 12, 11, 5, 56)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_3ledger","fish_name":"花尾燕魟","casts":4,"catches":1,"escaped":1,"bite_timeouts":2,"reel_timeouts":0,"timeouts":2,"duration_s":240.0}""",
        )
        nowMs = epoch(2026, 12, 11, 6, 8)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_3ledger","status":"completed","casts":9,"catches":1,"escaped":2,"bite_timeouts":3,"reel_timeouts":2,"timeouts":5,"duration_s":960.0}""",
        )

        val snap = store.snapshot()
        assertEquals(2, snap.totalEscaped)
        assertEquals(3, snap.totalBiteTimeouts)
        assertEquals(2, snap.totalReelTimeouts)
        assertEquals(5, snap.totalTimeouts)

        val day1 = snap.days.getValue("2026-12-10")
        assertEquals(1, day1.escaped)
        assertEquals(2, day1.biteTimeouts)
        assertEquals(0, day1.reelTimeouts)
        assertEquals(2, day1.timeouts)

        val day2 = snap.days.getValue("2026-12-11")
        assertEquals(1, day2.escaped)
        assertEquals(1, day2.biteTimeouts)
        assertEquals(2, day2.reelTimeouts)
        assertEquals(3, day2.timeouts)

        val summary = store.queryRunSummary(windowStartMs = runStartMs, windowEndMs = nowMs)
        assertEquals(2, summary.escaped)
        assertEquals(3, summary.biteTimeouts)
        assertEquals(2, summary.reelTimeouts)
        assertEquals(5, summary.timeouts)

        // 历史仅含 timeouts（不含 biteTimeouts / reelTimeouts）记录反序列化后默认子项为 0 且保留总 timeouts
        val legacy = FishingStatsAggregator.sanitizeSession(
            FishingSessionRecord(
                sessionId = "legacy_1",
                dayKey = "2026-12-09",
                mode = FishingMode.SPOT.wire,
                startedAtMs = 1_000L,
                updatedAtMs = 61_000L,
                endedAtMs = 61_000L,
                durationSecs = 60L,
                status = FishingSessionRecord.STATUS_COMPLETED,
                casts = 5,
                catches = 1,
                escaped = 1,
                timeouts = 3,
            ),
        )
        assertEquals(0, legacy.biteTimeouts)
        assertEquals(0, legacy.reelTimeouts)
        assertEquals(3, legacy.timeouts)
    }

    @Test
    fun deleteSessionRemovesSingleRunPreservesSameDaySiblingsAndSuppressesRunningStream() {
        var nowMs = epoch(2026, 12, 16, 14, 0)
        val dir = File(tempFolder.root, "delete_session_single")
        val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

        emit(store, """{"task":"coastal_fishing","phase":"fish_session_start","mode":"coastal","session_id":"c_run_1"}""")
        nowMs = epoch(2026, 12, 16, 14, 10)
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_catch","mode":"coastal","session_id":"c_run_1","fish_name":"金枪鱼","casts":3,"catches":2,"duration_s":600.0}""",
        )
        emit(
            store,
            """{"task":"coastal_fishing","phase":"fish_session_end","mode":"coastal","session_id":"c_run_1","status":"completed","casts":3,"catches":2,"duration_s":600.0}""",
        )

        nowMs = epoch(2026, 12, 16, 15, 0)
        emit(store, """{"task":"pond_fishing","phase":"fish_session_start","mode":"pond","session_id":"p_run_2"}""")
        nowMs = epoch(2026, 12, 16, 15, 15)
        emit(
            store,
            """{"task":"pond_fishing","phase":"fish_catch","mode":"pond","session_id":"p_run_2","fish_name":"鲤鱼","casts":5,"catches":4,"duration_s":900.0}""",
        )

        assertFalse(store.deleteSession(""))
        assertFalse(store.deleteSession("non_existent"))
        assertTrue(store.deleteSession("c_run_1"))

        val afterFirstDelete = store.snapshot()
        assertEquals(1, afterFirstDelete.totalSessions)
        assertEquals(listOf("p_run_2"), afterFirstDelete.allSessions.map { it.sessionId })
        assertEquals(4, afterFirstDelete.totalCatches)
        assertEquals(4, afterFirstDelete.days.getValue("2026-12-16").catches)

        // 删除进行中的场次后，后续同 session_id 遥测不得将其复活
        assertTrue(store.deleteSession("p_run_2"))
        nowMs = epoch(2026, 12, 16, 15, 20)
        emit(
            store,
            """{"task":"pond_fishing","phase":"fish_catch","mode":"pond","session_id":"p_run_2","fish_name":"鲤鱼","casts":6,"catches":5,"duration_s":1200.0}""",
        )
        assertEquals(0, store.snapshot().totalSessions)

        val reloaded = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)
        assertEquals(0, reloaded.snapshot().totalSessions)
    }

    @Test
    fun shoreAndCoastalPickupMetricsNeverPolluteFishingLedger() {
        val dir = java.nio.file.Files.createTempDirectory("fishing_store_shore_isolation").toFile()
        try {
            val nowMs = epoch(2026, 12, 26, 18, 0)
            val store = FishingStatsStore(dir, clock = { nowMs }, zoneId = shanghai)

            // 1. 赶海正常指标（harvest_session_start / progress / end / harvest_item）绝不入钓鱼账本
            emit(store, """{"task":"coastal_pickup","phase":"harvest_session_start","kind":"shore","nav_mode":"hybrid_pd_map","session_id":"shore_1"}""")
            emit(store, """{"task":"coastal_pickup","phase":"harvest_item","kind":"shore","item_type":"shell","species":"贝壳","session_id":"shore_1"}""")
            emit(store, """{"task":"coastal_pickup","phase":"harvest_session_progress","kind":"shore","session_id":"shore_1","duration_s":120.0,"tongs_caught":4,"shells_picked":6}""")
            emit(store, """{"task":"coastal_pickup","phase":"harvest_session_end","kind":"shore","session_id":"shore_1","status":"completed","duration_s":300.0,"tongs_caught":10}""")

            // 2. 纵深防误标守卫：即便误发 fish_session_start 但标注 task=coastal_pickup 或 kind=shore，也必须被钓鱼账本拦截
            emit(store, """{"task":"coastal_pickup","phase":"fish_session_start","mode":"coastal","session_id":"bad_shore_2"}""")
            emit(store, """{"task":"PetitCoastalPickup","phase":"fish_session_start","mode":"coastal","session_id":"bad_shore_3"}""")
            emit(store, """{"task":"patrol","phase":"fish_session_start","kind":"shore","mode":"coastal","session_id":"bad_shore_4"}""")

            val snap = store.snapshot()
            assertEquals(0, snap.totalSessions)
            assertEquals(0, snap.totalCatches)
        } finally {
            dir.deleteRecursively()
        }
    }
}
