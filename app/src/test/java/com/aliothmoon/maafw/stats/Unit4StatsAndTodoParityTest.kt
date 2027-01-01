package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.ui.stats.ResolvedChecklistUiItem
import com.aliothmoon.maafw.ui.stats.shouldShowChecklistAllDone
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.nio.file.Files
import java.time.LocalDate
import java.time.ZoneId
import java.time.ZoneOffset
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class Unit4StatsAndTodoParityTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun epochMs(year: Int, month: Int, day: Int, hour: Int, minute: Int = 0): Long =
        ZonedDateTime.of(year, month, day, hour, minute, 0, 0, shanghai).toInstant().toEpochMilli()

    private fun tempDir(prefix: String): File =
        Files.createTempDirectory(prefix).toFile().apply { deleteOnExit() }

    // ---- #1031 Per-session strategy & model fallback display ----

    @Test
    fun strategyFormatterRespectsPondVsCoastalAndUnrecorded() {
        val pondRec = FishingSessionRecord(
            sessionId = "pond_1",
            dayKey = "2026-12-20",
            mode = "pond",
            startedAtMs = 1000L,
            updatedAtMs = 2000L,
            targetQuality = "gold_priority",
            patrolStrategy = "water_edge",
            castStrategy = "predictive_flick",
            lineModel = "v4_fallback_v7",
        )
        val pondBadges = FishingStrategyFormatter.buildBadges(pondRec)
        assertEquals(4, pondBadges.size)
        assertEquals(R.string.fishing_strategy_target_gold_priority, pondBadges[0].valueRes)
        assertEquals(R.string.fishing_strategy_patrol_water_edge, pondBadges[1].valueRes)
        assertEquals(R.string.fishing_strategy_cast_predictive_flick, pondBadges[2].valueRes)
        assertEquals("v4 → v7", pondBadges[3].rawValue)
        assertTrue(pondBadges[3].isFallback)

        // Coastal shows ONLY target & cast (2 badges), never patrol or lineModel
        val coastalRec = FishingSessionRecord(
            sessionId = "coastal_1",
            dayKey = "2026-12-20",
            mode = "coastal",
            startedAtMs = 1000L,
            updatedAtMs = 2000L,
            targetQuality = "gold_only",
            patrolStrategy = "white_line",
            castStrategy = "v034_classic",
            lineModel = "v7",
        )
        val coastalBadges = FishingStrategyFormatter.buildBadges(coastalRec)
        assertEquals(2, coastalBadges.size)
        assertEquals(R.string.fishing_strategy_target_gold_only, coastalBadges[0].valueRes)
        assertEquals(R.string.fishing_strategy_cast_v034_classic, coastalBadges[1].valueRes)

        // Upstream #1857: Six-Pond gets dedicated SIX_POND bucket & strategy badges (never falls into SPOT)
        assertEquals(FishingMode.SIX_POND, FishingMode.fromWire("six_pond"))
        assertEquals(FishingMode.SIX_POND, FishingMode.fromWire("six_ponds"))
        assertEquals(FishingMode.SIX_POND, FishingMode.fromWire("PetitSixPondFishing"))
        val sixPondRec = pondRec.copy(
            sessionId = "six_1",
            mode = "six_pond",
            targetQuality = "all",
            patrolStrategy = "six_ponds",
            castStrategy = "six_pond_v040_turbo",
            lineModel = "v7",
        )
        assertEquals(FishingMode.SIX_POND, sixPondRec.fishingMode)
        val sixPondBadges = FishingStrategyFormatter.buildBadges(sixPondRec)
        assertEquals(4, sixPondBadges.size)
        assertEquals(R.string.fishing_strategy_target_all, sixPondBadges[0].valueRes)
        assertEquals(R.string.fishing_strategy_patrol_six_ponds, sixPondBadges[1].valueRes)
        assertEquals(R.string.fishing_strategy_cast_six_pond_v040_turbo, sixPondBadges[2].valueRes)
        assertEquals("v7", sixPondBadges[3].rawValue)

        // Other modes show none
        val riverRec = coastalRec.copy(sessionId = "river_1", mode = "river")
        assertTrue(FishingStrategyFormatter.buildBadges(riverRec).isEmpty())

        // Missing/unrecognized fields must render as Unrecorded (never inferred)
        val unrecordedPond = pondRec.copy(
            targetQuality = null,
            patrolStrategy = "unknown_mode",
            castStrategy = "",
            lineModel = "v99",
        )
        val unrecordedBadges = FishingStrategyFormatter.buildBadges(unrecordedPond)
        assertEquals(4, unrecordedBadges.size)
        assertTrue(unrecordedBadges.all { it.isUnrecorded && it.valueRes == R.string.fishing_strategy_unrecorded })

        // Canonical v040_adaptive / v037_fast_precise plus legacy adaptive_flick / adaptive_flick_v2
        assertEquals(
            R.string.fishing_strategy_cast_v040_adaptive,
            FishingStrategyFormatter.formatCastStrategy("v040_adaptive").valueRes,
        )
        assertEquals(
            R.string.fishing_strategy_cast_v037_fast_precise,
            FishingStrategyFormatter.formatCastStrategy("v037_fast_precise").valueRes,
        )
        assertEquals(
            R.string.fishing_strategy_cast_adaptive_flick,
            FishingStrategyFormatter.formatCastStrategy("adaptive_flick").valueRes,
        )
        assertEquals(
            R.string.fishing_strategy_cast_adaptive_flick,
            FishingStrategyFormatter.formatCastStrategy("adaptive_flick_v2").valueRes,
        )
    }

    @Test
    fun fishingStatsStorePersistsStrategyMetaAcrossMetaEndAndRollover() {
        val dir = tempDir("u4_fish_meta")
        var now = epochMs(2026, 12, 20, 5, 50)
        val store = FishingStatsStore(storageDir = dir, clock = { now }, zoneId = shanghai)

        store.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_SESSION_START,
                extras = mapOf("mode" to "pond", "session_id" to "p1"),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_SESSION_META,
                extras = mapOf(
                    "mode" to "pond",
                    "session_id" to "p1",
                    "target_quality" to "gold_priority",
                    "patrol_strategy" to "inner_bank",
                    "cast_strategy" to "adaptive_flick",
                    "line_model" to "v6_fallback_v7",
                ),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                counters = mapOf("casts" to 1.0, "catches" to 1.0, "duration_s" to 60.0),
                extras = mapOf("mode" to "pond", "session_id" to "p1", "fish_name" to "鲫鱼"),
            ),
        )

        // Cross 06:00 boundary -> new slice must inherit strategy metadata
        now = epochMs(2026, 12, 20, 6, 10)
        store.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_CATCH,
                counters = mapOf("casts" to 2.0, "catches" to 2.0, "duration_s" to 1200.0),
                extras = mapOf("mode" to "pond", "session_id" to "p1", "fish_name" to "鲫鱼"),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = FishingStatsStore.PHASE_SESSION_END,
                counters = mapOf("casts" to 2.0, "catches" to 2.0, "duration_s" to 1260.0),
                extras = mapOf("mode" to "pond", "session_id" to "p1", "status" to "completed"),
            ),
        )

        val sessions = store.snapshot().allSessions
        assertEquals(2, sessions.size)
        for (s in sessions) {
            assertEquals("gold_priority", s.targetQuality)
            assertEquals("inner_bank", s.patrolStrategy)
            assertEquals("adaptive_flick", s.castStrategy)
            assertEquals("v6_fallback_v7", s.lineModel)
        }
    }

    // ---- #1099 Monotonic harvest sync, upgrade guard, empty-session reset, hourly dedup ----

    @Test
    fun harvestStoreRejectsOutOfOrderAndGuardsUpgradeAndEmptyReset() {
        val dir = tempDir("u4_harvest_1099")
        var now = epochMs(2026, 12, 20, 10, 0)
        val catalog = HarvestCatalog(
            sets = emptyList(),
            species = listOf(
                HarvestSpeciesSpec(id = "i1", name = "星光蝶", kind = "insect", rarity = "gold"),
                HarvestSpeciesSpec(id = "s1", name = "海星", kind = "shore", rarity = "normal"),
            ),
        )
        val store = HarvestStatsStore(
            storageDir = dir,
            catalogProvider = { catalog },
            clock = { now },
            zoneId = shanghai,
        )

        // 1. Record normal insect catch with at_us = 1000
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 1000.0),
                extras = mapOf(
                    "kind" to "insect",
                    "species" to "星光蝶",
                    "session_id" to "ins_1",
                    "mode" to "record",
                ),
            ),
        )
        assertEquals(1, store.snapshot().summarize(HarvestKind.INSECT).totalCount)
        assertEquals(0, store.snapshot().summarize(HarvestKind.INSECT).radiantCount)

        // 2. Out-of-order / duplicate packet (at_us <= 1000) MUST be rejected
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 1000.0),
                extras = mapOf("kind" to "insect", "species" to "星光蝶", "session_id" to "ins_1"),
            ),
        )
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 900.0),
                extras = mapOf("kind" to "insect", "species" to "星光蝶", "session_id" to "ins_1"),
            ),
        )
        assertEquals(1, store.snapshot().summarize(HarvestKind.INSECT).totalCount)

        // 3. Valid late radiant upgrade on same day & existing species succeeds without incrementing total
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 2000.0),
                extras = mapOf(
                    "kind" to "insect",
                    "species" to "星光蝶",
                    "session_id" to "ins_1",
                    "mode" to "upgrade",
                    "is_radiant" to "true",
                ),
            ),
        )
        val upgraded = store.snapshot().summarize(HarvestKind.INSECT)
        assertEquals(1, upgraded.totalCount)
        assertEquals(1, upgraded.radiantCount)

        // 4. After 06:00 next day rollover, a late upgrade MUST NOT create a zero-catch session
        now = epochMs(2026, 12, 21, 6, 5)
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 3000.0),
                extras = mapOf(
                    "kind" to "insect",
                    "species" to "星光蝶",
                    "session_id" to "ins_1",
                    "mode" to "upgrade",
                    "is_new" to "true",
                ),
            ),
        )
        assertEquals(0, store.snapshot().summarize(HarvestKind.INSECT, dayKey = "2026-12-21").sessionCount)

        // 5. Legacy caught=false without session_id="empty" preserves confirmed totals
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 4000.0),
                extras = mapOf("kind" to "shore", "species" to "海星", "session_id" to "sh_1"),
            ),
        )
        assertEquals(1, store.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-21").totalCount)

        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 5000.0),
                extras = mapOf("kind" to "shore", "caught" to "false", "session_id" to "sh_1"),
            ),
        )
        assertEquals(1, store.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-21").totalCount)

        // 6. Explicit session_id="empty" reset clears current-day same-scene totals
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_SESSION_RESET,
                counters = mapOf("at_us" to 6000.0),
                extras = mapOf("kind" to "shore", "caught" to "false", "session_id" to "empty"),
            ),
        )
        assertEquals(0, store.snapshot().summarize(HarvestKind.SHORE, dayKey = "2026-12-21").totalCount)
    }

    @Test
    fun hourlySyncDeduplicatorSkipsWithinSameHourAndResyncsAcrossBoundaryOrDirty() {
        val dedup = StatsHourlySyncDeduplicator()
        val t1 = epochMs(2026, 12, 20, 10, 15)
        val t2 = epochMs(2026, 12, 20, 10, 45)
        val t3 = epochMs(2026, 12, 20, 11, 0)

        assertTrue(dedup.shouldSync("sig_a", t1))
        assertFalse(dedup.shouldSync("sig_a", t2)) // Same hour, identical snapshot -> skip
        assertTrue(dedup.shouldSync("sig_b", t2))  // Changed snapshot -> sync
        assertTrue(dedup.shouldSync("sig_b", t3))  // Crossed hour boundary -> resync

        dedup.markDirty()
        assertTrue(dedup.shouldSync("sig_b", t3))  // Forced on run start/stop -> sync
    }

    // ---- #421 Pickup OCR normalizer & PickupStatsStore ----

    @Test
    fun pickupNormalizerAndStoreSupportCorrectionsDedupRolloverAndExport() {
        val normalizer = PickupOcrNormalizer(mapOf("蓝梅" to "蓝莓", "野磨菇" to "野蘑菇"))
        val p1 = normalizer.parse("获得 蓝梅 x3")!!
        assertEquals("蓝莓", p1.itemName)
        assertEquals(3, p1.quantity)

        val p2 = normalizer.parse("Obtained 野磨菇 ×2")!!
        assertEquals("野蘑菇", p2.itemName)
        assertEquals(2, p2.quantity)

        assertNull(normalizer.parse("..."))

        val dir = tempDir("u4_pickup")
        var now = epochMs(2026, 12, 20, 5, 55)
        val store = PickupStatsStore(
            storageDir = dir,
            normalizerProvider = { normalizer },
            clock = { now },
            zoneId = shanghai,
            dedupWindowMs = 3_000L,
        )

        assertTrue(store.recordPickup("获得 蓝梅 x3", PickupSource.PICKUP, timestampMs = now))
        // Duplicate inside dedup window rejected
        assertFalse(store.recordPickup("获得 蓝梅 x3", PickupSource.PICKUP, timestampMs = now + 1_000L))
        // After window accepted
        assertTrue(store.recordPickup("获得 蓝梅 x2", PickupSource.PICKUP, timestampMs = now + 4_000L))
        assertTrue(store.recordPickup("拾取 海星 x1", PickupSource.SHORE, timestampMs = now + 5_000L))

        val dayRows = store.snapshot().query(dailyOnly = true, sourceFilter = PickupSource.PICKUP)
        assertEquals(1, dayRows.size)
        assertEquals(5, dayRows.first().count)

        // Rollover past 06:00 -> daily resets, all-time retains
        now = epochMs(2026, 12, 20, 6, 5)
        store.reload()
        assertTrue(store.snapshot().query(dailyOnly = true).isEmpty())
        assertEquals(2, store.snapshot().query(dailyOnly = false).size)
        assertTrue(store.exportJson().contains("蓝莓"))
    }

    // ---- #422 Neighbor settled marks & Daily Todo link ----

    @Test
    fun settledNeighborsAutoMetFiltersInvalidIdsAndPreservesTodoProgress() {
        val nbDir = tempDir("u4_neighbors")
        val todoDir = tempDir("u4_todo")
        var now = epochMs(2026, 12, 20, 10, 0) // Sunday 10:00

        val todoStore = DailyTodoStore(storageDir = todoDir, clock = { now }, zoneId = shanghai)
        val nbStore = SettledNeighborsStore(
            storageDir = nbDir,
            clock = { now },
            onSettledChanged = { todoStore.syncSettledNeighbors(it) },
        )

        // Invalid ID rejected
        assertFalse(nbStore.setSettled("nonexistent_npc", true))

        // Marking settled auto-marks met & syncs to DailyTodoStore
        assertTrue(nbStore.setSettled("glenn", true))
        assertTrue(nbStore.setSettled("morse", true))
        assertTrue("glenn" in nbStore.snapshot().metIds)
        assertTrue("glenn" in nbStore.snapshot().settledIds)
        assertEquals(2, nbStore.snapshot().filter(NeighborFilter.SETTLED).size)
        assertEquals(2, todoStore.snapshot().neighborProgress.size)

        // Check off talk/gift for glenn, then remove morse -> glenn's checks MUST be preserved
        assertTrue(todoStore.toggleNeighborTalked("glenn", true))
        assertTrue(todoStore.toggleNeighborGifted("glenn", true))
        assertTrue(nbStore.setSettled("morse", false))

        val remaining = todoStore.snapshot().neighborProgress
        assertEquals(1, remaining.size)
        assertEquals("glenn", remaining.first().neighborId)
        assertTrue(remaining.first().talked)
        assertTrue(remaining.first().gifted)

        // Add custom weekly & daily items, complete them, then cross Monday 06:00
        val customDaily = todoStore.addCustomItem("检查花田", TodoCadence.DAILY)!!
        val customWeekly = todoStore.addCustomItem("周常兑换", TodoCadence.WEEKLY)!!
        assertTrue(todoStore.toggleTodoItem(customDaily.id, true))
        assertTrue(todoStore.toggleTodoItem(customWeekly.id, true))

        // Advance to Monday 06:05 -> both daily AND weekly reset
        now = epochMs(2026, 12, 21, 6, 5)
        val afterReset = todoStore.snapshot()
        assertFalse(afterReset.neighborProgress.first().talked)
        assertFalse(afterReset.neighborProgress.first().gifted)
        assertFalse(afterReset.dailyItems.first { it.id == customDaily.id }.completed)
        assertFalse(afterReset.weeklyItems.first { it.id == customWeekly.id }.completed)

        // Same-millisecond delete + add must never produce duplicate IDs
        val a = todoStore.addCustomItem("项A", TodoCadence.DAILY)!!
        val b = todoStore.addCustomItem("项B", TodoCadence.DAILY)!!
        assertTrue(todoStore.deleteItem(a.id))
        val c = todoStore.addCustomItem("项C", TodoCadence.DAILY)!!
        assertTrue(c.id != b.id && c.id != a.id)
    }

    @Test
    fun fishingAggregatorPreservesStrategyMetaAcrossMergedRolloverSlices() {
        val slice1 = FishingSessionRecord(
            sessionId = "s-roll-1",
            dayKey = "2026-12-19",
            mode = "pond",
            startedAtMs = 1_000L,
            updatedAtMs = 2_000L,
            casts = 3,
            catches = 2,
            rolloverSplit = true,
            parentSessionId = "s-roll-1",
            targetQuality = "gold_priority",
            patrolStrategy = "water_edge",
            castStrategy = "predictive_flick",
            lineModel = "v4_fallback_v7",
        )
        val slice2 = FishingSessionRecord(
            sessionId = "s-roll-1#2026-12-20",
            dayKey = "2026-12-20",
            mode = "pond",
            startedAtMs = 2_000L,
            updatedAtMs = 3_000L,
            casts = 4,
            catches = 3,
            rolloverSplit = true,
            parentSessionId = "s-roll-1",
            targetQuality = "gold_priority",
            patrolStrategy = "water_edge",
            castStrategy = "predictive_flick",
            lineModel = "v4_fallback_v7",
        )
        val merged = FishingStatsAggregator.sessionsInWindow(
            sessions = listOf(slice1, slice2),
            windowStartMs = 0L,
        )
        assertEquals(1, merged.size)
        assertEquals("gold_priority", merged.first().targetQuality)
        assertEquals("water_edge", merged.first().patrolStrategy)
        assertEquals("predictive_flick", merged.first().castStrategy)
        assertEquals("v4_fallback_v7", merged.first().lineModel)
    }

    @Test
    fun harvestWatermarkIgnoresMalformedPayloadAndPersistsAcrossReload() {
        val dir = tempDir("u4_harvest_wm")
        val now = epochMs(2026, 12, 20, 10, 0)
        val catalog = HarvestCatalog(
            sets = emptyList(),
            species = listOf(
                HarvestSpeciesSpec(
                    id = "insect_star",
                    name = "星光蝶",
                    kind = "insect",
                    rarity = "gold",
                    price = 100,
                ),
            ),
        )
        val store = HarvestStatsStore(storageDir = dir, catalogProvider = { catalog }, clock = { now }, zoneId = shanghai)

        // Malformed event (missing species/raw_text) with huge at_us must NOT advance watermark
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 9_999_999.0),
                extras = mapOf("kind" to "insect"),
            ),
        )
        // Valid event with lower at_us must still be accepted
        store.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 5_000.0),
                extras = mapOf("kind" to "insect", "species" to "星光蝶", "session_id" to "s1"),
            ),
        )
        assertEquals(1, store.snapshot().summarize(HarvestKind.INSECT).totalCount)

        // Reload from disk -> persisted watermark (5000) must reject stale replay (at_us=4000)
        val reloaded = HarvestStatsStore(storageDir = dir, catalogProvider = { catalog }, clock = { now }, zoneId = shanghai)
        reloaded.onMetric(
            ParsedMetricPayload(
                phase = HarvestStatsStore.PHASE_HARVEST_ITEM,
                counters = mapOf("at_us" to 4_000.0),
                extras = mapOf("kind" to "insect", "species" to "星光蝶", "session_id" to "s1"),
            ),
        )
        assertEquals(1, reloaded.snapshot().summarize(HarvestKind.INSECT).totalCount)
    }

    @Test
    fun pickupTodoAndNeighborStoresRollbackOnPersistFailureAndAvoidDirtyCallback() {
        val now = epochMs(2026, 12, 20, 10, 0)

        // 1. PickupStatsStore: 写盘失败时 recordPickup / clearToday / clearAll 均回滚内存并返回 false
        val pickupDir = tempDir("u4_pickup_rb")
        val pickupStore = PickupStatsStore(
            storageDir = pickupDir,
            normalizerProvider = { PickupOcrNormalizer() },
            clock = { now },
            zoneId = shanghai,
        )
        assertTrue(pickupStore.recordPickup("获得 蓝莓 x2", PickupSource.PICKUP, timestampMs = now))
        val pickupFile = File(pickupDir, PickupStatsStore.LEDGER_FILE_NAME)
        assertTrue(pickupFile.delete())
        assertTrue(pickupFile.mkdir())
        assertFalse(pickupStore.recordPickup("获得 草莓 x3", PickupSource.PICKUP, timestampMs = now + 5_000L))
        assertEquals(1, pickupStore.snapshot().query(dailyOnly = true).size)
        assertFalse(pickupStore.clearToday())
        assertEquals(1, pickupStore.snapshot().query(dailyOnly = true).size)
        assertFalse(pickupStore.clearAll())
        assertEquals(1, pickupStore.snapshot().query(dailyOnly = false).size)

        // 2. SettledNeighborsStore: 写盘失败时回滚内存且绝不触发 onSettledChanged 脏联动
        val nbDir = tempDir("u4_nb_rb")
        var callbackCalls = 0
        val nbStore = SettledNeighborsStore(
            storageDir = nbDir,
            clock = { now },
            onSettledChanged = { callbackCalls++ },
        )
        assertTrue(nbStore.setSettled("glenn", true))
        assertEquals(1, callbackCalls)
        val nbFile = File(nbDir, SettledNeighborsStore.FILE_NAME)
        assertTrue(nbFile.delete())
        assertTrue(nbFile.mkdir())
        assertFalse(nbStore.setSettled("morse", true))
        assertEquals(1, callbackCalls)
        assertFalse("morse" in nbStore.snapshot().settledIds)
        assertFalse("morse" in nbStore.snapshot().metIds)

        // 3. DailyTodoStore: 写盘失败时回滚内存并返回 null/false
        val todoDir = tempDir("u4_todo_rb")
        val todoStore = DailyTodoStore(storageDir = todoDir, clock = { now }, zoneId = shanghai)
        val firstItem = todoStore.addCustomItem("初始待办", TodoCadence.DAILY)
        assertNotNull(firstItem)
        val todoFile = File(todoDir, DailyTodoStore.FILE_NAME)
        assertTrue(todoFile.delete())
        assertTrue(todoFile.mkdir())
        assertNull(todoStore.addCustomItem("失败待办", TodoCadence.DAILY))
        assertFalse(todoStore.toggleTodoItem(firstItem!!.id, true))
        assertFalse(todoStore.snapshot().dailyItems.first { it.id == firstItem.id }.completed)
    }

    // ---- #1862 Daily Checklist (4 categories, HoYoLAB UTC+8 bucket, steps, auto-sync, customize, v1 compat) ----

    @Test
    fun checklistBuiltinCatalogMatches23ItemsAndUrlSchemeValidation() {
        assertEquals(23, BUILTIN_CHECKLIST_ITEMS.size)
        assertEquals(8, BUILTIN_CHECKLIST_ITEMS.count { it.category == ChecklistCategory.QUICK })
        assertEquals(9, BUILTIN_CHECKLIST_ITEMS.count { it.category == ChecklistCategory.PLANET })
        assertEquals(6, BUILTIN_CHECKLIST_ITEMS.count { it.category == ChecklistCategory.EXTRA })
        assertEquals(23, BUILTIN_CHECKLIST_ITEMS.map { it.id }.toSet().size)

        assertEquals(3, BUILTIN_CHECKLIST_BY_ID["star_orders"]?.maxSteps)
        assertEquals(2, BUILTIN_CHECKLIST_BY_ID["check_crop_prices"]?.maxSteps)
        assertEquals(5, BUILTIN_CHECKLIST_BY_ID["friend_market_buy"]?.maxSteps)

        val hoyolab = BUILTIN_CHECKLIST_BY_ID["hoyolab_checkin"]
        assertNotNull(hoyolab)
        assertEquals(ChecklistResetKind.HOYOLAB_DAILY, hoyolab?.resetKind)
        assertTrue(hoyolab?.isHoyolabCheckin == true)
        assertEquals("https://www.miyoushe.com/", resolveChecklistCheckinUrl("cn"))
        assertEquals("https://www.hoyolab.com/", resolveChecklistCheckinUrl("asia"))
        assertEquals("https://www.hoyolab.com/", resolveChecklistCheckinUrl("america"))

        // Auto-sync task aliases: local PetitClaim*, upstream MaaPetit_Claim*, and short Claim*
        assertEquals(listOf("daily_footprints"), findAutoSyncChecklistItemIds("PetitClaimFootprints"))
        assertEquals(listOf("daily_footprints"), findAutoSyncChecklistItemIds("MaaPetit_ClaimFootprints"))
        assertEquals(listOf("daily_footprints"), findAutoSyncChecklistItemIds("ClaimFootprints"))
        assertEquals(listOf("event_rewards"), findAutoSyncChecklistItemIds("PetitClaimEvents"))
        assertEquals(listOf("event_rewards"), findAutoSyncChecklistItemIds("ClaimEvents"))
        assertEquals(listOf("check_mailbox"), findAutoSyncChecklistItemIds("PetitClaimMail"))
        assertEquals(listOf("check_mailbox"), findAutoSyncChecklistItemIds("MaaPetit_ClaimMail"))
        assertEquals(listOf("check_mailbox"), findAutoSyncChecklistItemIds("ClaimMail"))
        assertEquals(listOf("claim_omnidex"), findAutoSyncChecklistItemIds("PetitClaimEncyclopedia"))
        assertEquals(listOf("claim_omnidex"), findAutoSyncChecklistItemIds("ClaimEncyclopedia"))
        assertEquals(listOf("galactic_bazaar"), findAutoSyncChecklistItemIds("PetitClaimBazaarDaily"))
        assertEquals(listOf("galactic_bazaar"), findAutoSyncChecklistItemIds("ClaimBazaarDaily"))
        assertTrue(findAutoSyncChecklistItemIds("UnknownTask").isEmpty())

        // Strict http:// or https:// URL scheme validation
        assertTrue(isValidChecklistExternalUrl("https://www.hoyolab.com/"))
        assertTrue(isValidChecklistExternalUrl("http://example.com/path?x=1"))
        assertTrue(isValidChecklistExternalUrl("HTTPS://WWW.MIYOUSHE.COM/"))
        assertFalse(isValidChecklistExternalUrl("javascript:alert(1)"))
        assertFalse(isValidChecklistExternalUrl("file:///etc/passwd"))
        assertFalse(isValidChecklistExternalUrl("intent://scan/#Intent;end"))
        assertFalse(isValidChecklistExternalUrl("http://"))
        assertFalse(isValidChecklistExternalUrl("not-a-url"))
        assertFalse(isValidChecklistExternalUrl("   "))
        assertFalse(isValidChecklistExternalUrl(null))
    }

    @Test
    fun checklistHoyolabUtc8RolloverAndServerIsolation() {
        // 2026-12-30 16:30 UTC == 2026-12-31 00:30 UTC+8
        // HoYoLAB has already rolled to 2026-12-31, while server 06:00 is still on 2026-12-30
        val beforeServerReset = ZonedDateTime.of(2026, 12, 30, 16, 30, 0, 0, ZoneOffset.UTC).toInstant().toEpochMilli()
        assertEquals("2026-12-31", hoyolabDayKey(beforeServerReset))
        assertEquals("2026-12-31", checklistDayKeyForKind(ChecklistResetKind.HOYOLAB_DAILY, beforeServerReset, "cn"))
        assertEquals("2026-12-30", checklistDayKeyForKind(ChecklistResetKind.SERVER_DAILY, beforeServerReset, "cn"))
        assertEquals("hoyolab:cn:2026-12-31", checklistBucketKey(ChecklistResetKind.HOYOLAB_DAILY, "cn", beforeServerReset))
        assertEquals("hoyolab:asia:2026-12-31", checklistBucketKey(ChecklistResetKind.HOYOLAB_DAILY, "asia", beforeServerReset))
        assertNotEquals(
            checklistBucketKey(ChecklistResetKind.HOYOLAB_DAILY, "cn", beforeServerReset),
            checklistBucketKey(ChecklistResetKind.HOYOLAB_DAILY, "asia", beforeServerReset),
        )

        // 2026-12-30 22:05 UTC == 2026-12-31 06:05 UTC+8 -> both buckets are now on 2026-12-31
        val afterServerReset = ZonedDateTime.of(2026, 12, 30, 22, 5, 0, 0, ZoneOffset.UTC).toInstant().toEpochMilli()
        assertEquals("2026-12-31", checklistDayKeyForKind(ChecklistResetKind.SERVER_DAILY, afterServerReset, "cn"))
        assertEquals("2026-12-31", checklistDayKeyForKind(ChecklistResetKind.HOYOLAB_DAILY, afterServerReset, "cn"))

        val dir = tempDir("u4_checklist_iso")
        val store = DailyTodoStore(storageDir = dir, clock = { beforeServerReset }, zoneId = shanghai)

        assertTrue(store.toggleChecklistItem("hoyolab_checkin", 1, ChecklistResetKind.HOYOLAB_DAILY, "cn", beforeServerReset))
        assertTrue(store.toggleChecklistItem("hoyolab_checkin", 1, ChecklistResetKind.HOYOLAB_DAILY, "asia", beforeServerReset))
        assertTrue(store.toggleChecklistItem("buy_star_anchors", 1, ChecklistResetKind.SERVER_DAILY, "cn", beforeServerReset))

        // After 06:00 server rollover, server_daily resets to 0 while hoyolab_daily (still 2026-12-31) stays checked
        assertEquals(0, store.getChecklistCount("buy_star_anchors", ChecklistResetKind.SERVER_DAILY, "cn", afterServerReset))
        assertEquals(1, store.getChecklistCount("hoyolab_checkin", ChecklistResetKind.HOYOLAB_DAILY, "cn", afterServerReset))

        // Resetting CN clears CN HoYoLAB check-in without touching Asia HoYoLAB check-in
        assertTrue(store.resetChecklistToday("cn", beforeServerReset))
        assertEquals(0, store.getChecklistCount("hoyolab_checkin", ChecklistResetKind.HOYOLAB_DAILY, "cn", beforeServerReset))
        assertEquals(1, store.getChecklistCount("hoyolab_checkin", ChecklistResetKind.HOYOLAB_DAILY, "asia", beforeServerReset))
    }

    @Test
    fun checklistStepClickingClampingAndEmptyBucketCleanup() {
        val dir = tempDir("u4_checklist_steps")
        val day1 = epochMs(2026, 12, 20, 10, 0)
        val store = DailyTodoStore(storageDir = dir, clock = { day1 }, zoneId = shanghai)

        // star_orders (maxSteps = 3): click 2 -> 2, click 3 -> 3, click 3 again -> 2, click 99 -> clamped 3
        assertTrue(store.clickChecklistStep("star_orders", 2, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(2, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        assertTrue(store.clickChecklistStep("star_orders", 3, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(3, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        assertTrue(store.clickChecklistStep("star_orders", 3, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(2, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        assertTrue(store.clickChecklistStep("star_orders", 99, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(3, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        // Decrement down to 0 -> deletes item entry AND deletes empty bucket map
        assertTrue(store.clickChecklistStep("star_orders", 1, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(1, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertTrue(store.clickChecklistStep("star_orders", 1, 3, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(0, store.getChecklistCount("star_orders", ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertTrue(store.snapshot().progressByBucket.isEmpty())
    }

    @Test
    fun checklistPrunesOldestBucketsBeyond35Limit() {
        val dir = tempDir("u4_checklist_prune")
        val baseDate = LocalDate.of(2026, 1, 1)
        val firstTs = baseDate.atTime(10, 0).atZone(shanghai).toInstant().toEpochMilli()
        val store = DailyTodoStore(storageDir = dir, clock = { firstTs }, zoneId = shanghai)

        // Write 40 consecutive days of progress -> only newest MAX_KEPT_BUCKETS (35) remain
        for (offset in 0 until 40) {
            val ts = baseDate.plusDays(offset.toLong()).atTime(10, 0).atZone(shanghai).toInstant().toEpochMilli()
            assertTrue(store.toggleChecklistItem("buy_star_anchors", 1, ChecklistResetKind.SERVER_DAILY, "cn", ts))
        }

        val buckets = store.snapshot().progressByBucket.keys
        assertEquals(MAX_KEPT_BUCKETS, buckets.size)
        // Oldest 5 days (2026-01-01 .. 2026-01-05) pruned; newest (2026-01-06 .. 2026-02-09) kept
        assertFalse("cn:2026-01-01" in buckets)
        assertFalse("cn:2026-01-05" in buckets)
        assertTrue("cn:2026-01-06" in buckets)
        assertTrue("cn:2026-02-09" in buckets)

        // Persisted JSON also respects 35-bucket cap across reload
        val reloaded = DailyTodoStore(storageDir = dir, clock = { firstTs }, zoneId = shanghai)
        assertEquals(MAX_KEPT_BUCKETS, reloaded.snapshot().progressByBucket.size)
    }

    @Test
    fun checklistAutoSyncManualUncheckAndHiddenCustomCleanup() {
        val dir = tempDir("u4_checklist_sync")
        val day1 = epochMs(2026, 12, 20, 10, 0)
        val store = DailyTodoStore(storageDir = dir, clock = { day1 }, zoneId = shanghai)

        // 1. Task completion auto-sync marks item complete and records autoSynced badge
        assertTrue(store.syncTaskCompletion("PetitClaimMail", "cn", day1))
        assertEquals(1, store.getChecklistCount("check_mailbox", ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertTrue(store.isChecklistAutoSynced("check_mailbox", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        // Upstream alias also works
        assertTrue(store.syncTaskCompletion("ClaimBazaarDaily", "cn", day1))
        assertEquals(1, store.getChecklistCount("galactic_bazaar", ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertTrue(store.isChecklistAutoSynced("galactic_bazaar", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        // Manual uncheck back to 0 clears autoSynced badge
        assertTrue(store.toggleChecklistItem("check_mailbox", 1, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertEquals(0, store.getChecklistCount("check_mailbox", ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertFalse(store.isChecklistAutoSynced("check_mailbox", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        // Disabling autoSyncTasks makes syncTaskCompletion a no-op
        assertTrue(store.setAutoSyncTasks(false))
        assertFalse(store.syncTaskCompletion("PetitClaimEvents", "cn", day1))
        assertEquals(0, store.getChecklistCount("event_rewards", ChecklistResetKind.SERVER_DAILY, "cn", day1))

        // 2. Hidden toggles & showAllChecklistItems
        assertTrue(store.toggleChecklistHidden("monthly_card"))
        assertTrue("monthly_card" in store.snapshot().hiddenChecklistIds)
        assertTrue(store.showAllChecklistItems())
        assertTrue(store.snapshot().hiddenChecklistIds.isEmpty())

        // 3. Custom item creation strips invalid URL, clamps steps, and removal cleans hidden/progress/autoSynced
        val invalidUrlCustom = store.addCustomChecklistItem(
            title = "晚潮捡贝壳",
            desc = "海滩",
            category = ChecklistCategory.EXTRA,
            maxSteps = 9,
            externalUrl = "javascript:alert(1)",
        )
        assertNotNull(invalidUrlCustom)
        assertTrue(invalidUrlCustom!!.id.startsWith("custom:"))
        assertEquals(5, invalidUrlCustom.maxSteps)
        assertNull(invalidUrlCustom.externalUrl)

        val validCustom = store.addCustomChecklistItem(
            title = "查 wiki",
            category = ChecklistCategory.QUICK,
            maxSteps = 2,
            externalUrl = "https://example.com/wiki",
        )!!
        assertEquals("https://example.com/wiki", validCustom.externalUrl)

        // Attach hidden + progress + persisted autoSynced entry to validCustom, then remove it
        assertTrue(store.toggleChecklistHidden(validCustom.id))
        assertTrue(store.clickChecklistStep(validCustom.id, 2, 2, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        val rawFile = File(dir, DailyTodoStore.FILE_NAME)
        val persisted = DailyTodoJson.decodeFromString(DailyTodoFile.serializer(), rawFile.readText(Charsets.UTF_8))
        val bucketKey = checklistBucketKey(ChecklistResetKind.SERVER_DAILY, "cn", day1)
        val injected = persisted.copy(
            autoSyncedByBucket = persisted.autoSyncedByBucket + (bucketKey to listOf(validCustom.id)),
        )
        rawFile.writeText(DailyTodoJson.encodeToString(DailyTodoFile.serializer(), injected), Charsets.UTF_8)
        store.reload()
        assertTrue(store.isChecklistAutoSynced(validCustom.id, ChecklistResetKind.SERVER_DAILY, "cn", day1))

        assertTrue(store.removeCustomChecklistItem(validCustom.id))
        val afterRemove = store.snapshot()
        assertFalse(afterRemove.customChecklistItems.any { it.id == validCustom.id })
        assertFalse(validCustom.id in afterRemove.hiddenChecklistIds)
        assertEquals(0, afterRemove.checklistCount(validCustom.id, ChecklistResetKind.SERVER_DAILY, "cn", day1))
        assertFalse(afterRemove.isChecklistAutoSynced(validCustom.id, ChecklistResetKind.SERVER_DAILY, "cn", day1))
    }

    @Test
    fun checklistV1JsonBackwardCompatibilityAndSanitizationOnReload() {
        val dir = tempDir("u4_checklist_v1")
        val now = epochMs(2026, 12, 20, 10, 0)
        val storeFile = File(dir, DailyTodoStore.FILE_NAME)

        // Pure v1 JSON payload without any #1862 checklist fields
        val legacyV1Json = """
            {
              "schemaVersion": 1,
              "updatedAtMs": $now,
              "dayKey": "2026-12-20",
              "weekKey": "2026-12-14",
              "neighborProgress": [
                { "neighborId": "glenn", "talked": true, "gifted": false }
              ],
              "items": [
                { "id": "tpl_daily_mail", "title": "领取每日邮件与活动奖励", "cadence": "daily", "completed": true, "isDefaultTemplate": true }
              ]
            }
        """.trimIndent()
        storeFile.writeText(legacyV1Json, Charsets.UTF_8)

        val store = DailyTodoStore(storageDir = dir, clock = { now }, zoneId = shanghai)
        val snap = store.snapshot()
        assertEquals(1, snap.neighborProgress.size)
        assertTrue(snap.neighborProgress.first().talked)
        assertTrue(snap.dailyItems.first().completed)
        assertTrue(snap.progressByBucket.isEmpty())
        assertTrue(snap.autoSyncedByBucket.isEmpty())
        assertTrue(snap.hiddenChecklistIds.isEmpty())
        assertTrue(snap.customChecklistItems.isEmpty())
        assertTrue(snap.autoSyncTasks)

        // Sanitization on reload: clamp >5, drop <=0, strip invalid custom URL
        val dirtyJson = """
            {
              "schemaVersion": 1,
              "updatedAtMs": $now,
              "dayKey": "2026-12-20",
              "weekKey": "2026-12-14",
              "progressByBucket": {
                "cn:2026-12-20": { "star_orders": 99, "zero_item": 0, "neg_item": -4, "valid_item": 2 }
              },
              "customChecklistItems": [
                { "id": "custom:1", "category": "extra", "title": "Test", "desc": "", "maxSteps": 42, "externalUrl": "javascript:bad" }
              ]
            }
        """.trimIndent()
        storeFile.writeText(dirtyJson, Charsets.UTF_8)
        store.reload()

        val cleaned = store.snapshot()
        assertEquals(mapOf("star_orders" to 5, "valid_item" to 2), cleaned.progressByBucket["cn:2026-12-20"])
        assertEquals(1, cleaned.customChecklistItems.size)
        assertEquals(5, cleaned.customChecklistItems.first().maxSteps)
        assertNull(cleaned.customChecklistItems.first().externalUrl)

        // DailyTodoBus delegation smoke check
        try {
            DailyTodoBus.initialize(storageDir = dir, clock = { now }, zoneId = shanghai)
            assertTrue(DailyTodoBus.syncTaskCompletion("PetitClaimFootprints", "cn", now))
            assertEquals(1, DailyTodoBus.state.value.checklistCount("daily_footprints", ChecklistResetKind.SERVER_DAILY, "cn", now))
            assertTrue(DailyTodoBus.state.value.isChecklistAutoSynced("daily_footprints", ChecklistResetKind.SERVER_DAILY, "cn", now))
        } finally {
            DailyTodoBus.resetForTest()
        }
    }

    @Test
    fun checklistDailyCountdownUsesServerTimezoneRegardlessOfDeviceZone() {
        // 2026-12-30 16:30 UTC == 2026-12-31 00:30 UTC+8 -> next CN 06:00 reset is exactly 5h30m away
        val ts = ZonedDateTime.of(2026, 12, 30, 16, 30, 0, 0, ZoneOffset.UTC).toInstant().toEpochMilli()
        val expectedCnMs = (5L * 60L + 30L) * 60_000L

        val utcDir = tempDir("u4_checklist_tz_utc")
        val utcStore = DailyTodoStore(storageDir = utcDir, clock = { ts }, zoneId = ZoneId.of("UTC"))
        val utcSnap = utcStore.snapshot()
        assertEquals(
            expectedCnMs,
            utcSnap.checklistDailyCountdownMillis(ts, server = "cn", fallbackZoneId = ZoneId.of("UTC")),
        )
        assertNotEquals(expectedCnMs, utcSnap.dailyCountdownMillis(ts))

        val laZone = ZoneId.of("America/Los_Angeles")
        val laDir = tempDir("u4_checklist_tz_la")
        val laStore = DailyTodoStore(storageDir = laDir, clock = { ts }, zoneId = laZone)
        val laSnap = laStore.snapshot()
        assertEquals(
            expectedCnMs,
            laSnap.checklistDailyCountdownMillis(ts, server = "cn", fallbackZoneId = laZone),
        )
        assertNotEquals(expectedCnMs, laSnap.dailyCountdownMillis(ts))

        // America server (UTC-5): 2026-12-30 11:30-05:00 -> next 06:00-05:00 is 18h30m away
        val expectedAmericaMs = (18L * 60L + 30L) * 60_000L
        assertEquals(
            expectedAmericaMs,
            laSnap.checklistDailyCountdownMillis(ts, server = "america", fallbackZoneId = ZoneId.of("UTC")),
        )
    }

    @Test
    fun shouldShowChecklistAllDoneHandlesSingleCompletedCategoryAndEmptyCategory() {
        fun item(id: String, category: ChecklistCategory) = ResolvedChecklistUiItem(
            id = id,
            category = category,
            title = id,
            desc = "",
            maxSteps = 1,
            resetKind = ChecklistResetKind.SERVER_DAILY,
            isCustom = false,
        )

        val visibleItems = listOf(
            item("q1", ChecklistCategory.QUICK),
            item("q2", ChecklistCategory.QUICK),
            item("p1", ChecklistCategory.PLANET),
            item("p2", ChecklistCategory.PLANET),
        )
        val quickDoneOnly = setOf("q1", "q2")

        // Filtering QUICK when QUICK is 100% done (while PLANET is incomplete) must show all-done card
        assertTrue(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = quickDoneOnly,
                activeCategory = ChecklistCategory.QUICK,
                hideCompleted = true,
            ),
        )
        // Without hideCompleted, completed items remain visible instead of showing all-done card
        assertFalse(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = quickDoneOnly,
                activeCategory = ChecklistCategory.QUICK,
                hideCompleted = false,
            ),
        )
        // Viewing ALL or incomplete PLANET must not show all-done card
        assertFalse(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = quickDoneOnly,
                activeCategory = null,
                hideCompleted = true,
            ),
        )
        assertFalse(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = quickDoneOnly,
                activeCategory = ChecklistCategory.PLANET,
                hideCompleted = true,
            ),
        )
        // Empty category (e.g. NEIGHBORS with zero met neighbors) must not trigger all-done card
        assertFalse(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = quickDoneOnly,
                activeCategory = ChecklistCategory.NEIGHBORS,
                hideCompleted = true,
            ),
        )
        // All visible items completed + hideCompleted -> show all-done card in ALL view
        assertTrue(
            shouldShowChecklistAllDone(
                visibleItems = visibleItems,
                completedIds = setOf("q1", "q2", "p1", "p2"),
                activeCategory = null,
                hideCompleted = true,
            ),
        )
    }

    @Test
    fun addCustomChecklistItemReturnsNullUnderPersistBlock() {
        val dir = tempDir("u4_checklist_dual_corrupt")
        val now = epochMs(2026, 12, 20, 10, 0)
        val primary = File(dir, DailyTodoStore.FILE_NAME)
        val backup = AtomicFileStore.backupFileFor(primary)
        primary.writeText("{corrupt primary", Charsets.UTF_8)
        backup.writeText("{corrupt backup", Charsets.UTF_8)

        val store = DailyTodoStore(storageDir = dir, clock = { now }, zoneId = shanghai)
        assertTrue(store.isPersistBlocked)
        assertNull(store.addCustomChecklistItem("被写保护阻断的自定项", category = ChecklistCategory.QUICK))
        assertTrue(store.snapshot().customChecklistItems.isEmpty())
        assertFalse(primary.exists())
        assertTrue(AtomicFileStore.dualCorruptionSentinelFileFor(primary).exists())

        try {
            DailyTodoBus.initialize(storageDir = dir, clock = { now }, zoneId = shanghai)
            assertNull(DailyTodoBus.addCustomChecklistItem("总线写保护阻断项", category = ChecklistCategory.EXTRA))
        } finally {
            DailyTodoBus.resetForTest()
        }
    }
}
