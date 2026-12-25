package com.aliothmoon.maafw.bazaar

import com.aliothmoon.maafw.ui.bazaar.BazaarAssistantViewModel
import com.aliothmoon.maafw.ui.bazaar.BazaarSectionTab
import java.time.DayOfWeek
import java.time.LocalDate
import java.time.ZoneId
import java.time.ZonedDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BazaarAssistantTest {

    private val shanghai = ZoneId.of("Asia/Shanghai")

    private fun epochMs(year: Int, month: Int, day: Int, hour: Int, minute: Int = 0): Long =
        ZonedDateTime.of(year, month, day, hour, minute, 0, 0, shanghai).toInstant().toEpochMilli()

    @Test
    fun rotationCalendarRespectsSixAmGameDayAndCycleBoundaries() {
        val storyRule = BazaarRotationRule(
            id = "story_test",
            type = BazaarActivityType.STORY_AUCTION,
            category = BazaarActivityCategory.INTERACTIVE,
            cadence = BazaarCadence.CycleWindow(
                anchorDate = LocalDate.of(2026, 1, 5),
                cycleDays = 14,
                activeDays = 7,
            ),
        )

        // 2026-01-05 05:59 归属上一游戏日 2026-01-04（尚未进入锚点周，距离开启仅 1 分钟）
        val oneMinBeforeOpen = epochMs(2026, 1, 5, 5, 59)
        val beforeEval = BazaarRotationCalendarEngine.evaluateRule(storyRule, oneMinBeforeOpen, shanghai)
        assertEquals(BazaarScheduleStatus.UPCOMING, beforeEval.status)
        assertEquals(LocalDate.of(2026, 1, 5), beforeEval.window.startDate)
        assertEquals(LocalDate.of(2026, 1, 11), beforeEval.window.endDate)
        assertEquals(60_000L, beforeEval.countdownMs)

        // 2026-01-05 06:00 正式进入开放窗口（持续 7 天直到 2026-01-12 06:00）
        val exactOpen = epochMs(2026, 1, 5, 6, 0)
        val openEval = BazaarRotationCalendarEngine.evaluateRule(storyRule, exactOpen, shanghai)
        assertEquals(BazaarScheduleStatus.ACTIVE, openEval.status)
        assertEquals(LocalDate.of(2026, 1, 5), openEval.window.startDate)
        assertEquals(LocalDate.of(2026, 1, 11), openEval.window.endDate)
        assertEquals(7L * 24L * 3600_000L, openEval.countdownMs)
        assertEquals(LocalDate.of(2026, 1, 19), openEval.nextWindow.startDate)

        // 推算连续 3 期档期窗口准确步进 14 天
        val windows = BazaarRotationCalendarEngine.nextOccurrences(
            rule = storyRule,
            fromDate = LocalDate.of(2026, 1, 5),
            count = 3,
        )
        assertEquals(3, windows.size)
        assertEquals(LocalDate.of(2026, 1, 5), windows[0].startDate)
        assertEquals(LocalDate.of(2026, 1, 19), windows[1].startDate)
        assertEquals(LocalDate.of(2026, 2, 2), windows[2].startDate)
    }

    @Test
    fun weeklyCadenceAndUpcoming14DayMatrixWorkCorrectly() {
        val weekendRule = BazaarRotationRule(
            id = "weekend_test",
            type = BazaarActivityType.AMILA_TABLE,
            category = BazaarActivityCategory.INTERACTIVE,
            cadence = BazaarCadence.WeeklyDays(setOf(DayOfWeek.SATURDAY, DayOfWeek.SUNDAY)),
        )
        // 2026-12-26 是周六
        val saturdayNoon = epochMs(2026, 12, 26, 12, 0)
        val eval = BazaarRotationCalendarEngine.evaluateRule(weekendRule, saturdayNoon, shanghai)
        assertEquals(BazaarScheduleStatus.ACTIVE, eval.status)
        assertEquals(LocalDate.of(2026, 12, 26), eval.window.startDate)
        assertEquals(LocalDate.of(2026, 12, 27), eval.window.endDate)

        val matrix = BazaarRotationCalendarEngine.buildUpcomingCalendar(
            nowMs = saturdayNoon,
            horizonDays = 14,
            zoneId = shanghai,
        )
        assertEquals(14, matrix.size)
        assertTrue(matrix.first().isToday)
        assertFalse(matrix[1].isToday)
        assertEquals("2026-12-26", matrix.first().dayKey)
    }

    @Test
    fun storyAuctionParserQueueAndLifecycleMatchUpstreamBehavior() {
        val raw = "  Line one here  \r\n\n\rLine two duplicated\nLine two duplicated\n   \nShort"
        val parsed = StoryAuctionEngine.parseStories(raw)
        assertEquals(listOf("Line one here", "Line two duplicated", "Line two duplicated", "Short"), parsed)

        assertEquals(StoryLineLengthStatus.IDEAL, StoryAuctionEngine.evaluateLineLength("1234567890"))
        assertEquals(StoryLineLengthStatus.IDEAL, StoryAuctionEngine.evaluateLineLength("1234567890123456"))
        assertEquals(StoryLineLengthStatus.TOO_SHORT, StoryAuctionEngine.evaluateLineLength("Short"))
        assertEquals(StoryLineLengthStatus.OVER_RECOMMENDED, StoryAuctionEngine.evaluateLineLength("12345678901234567"))

        // 边界查询不越界
        assertNull(StoryAuctionEngine.selectStory(parsed, 0, StorySelectionAction.REPEAT))
        assertNull(StoryAuctionEngine.selectStory(parsed, 0, StorySelectionAction.PREVIOUS))
        assertEquals(SelectedStory(1, "Line one here"), StoryAuctionEngine.selectStory(parsed, 0, StorySelectionAction.NEXT))

        // 状态机：编辑 -> 开始 -> 下一条 -> 重复制 -> 上一条 -> 暂停 -> 清空
        var state = StoryAuctionEngine.editDraft(StoryAuctionState(), "A1\nB2\nC3")
        assertEquals(StoryAuctionPhase.IDLE, state.phase)
        assertEquals(3, state.totalLines)

        state = StoryAuctionEngine.start(state)
        assertEquals(StoryAuctionPhase.RUNNING, state.phase)

        val (s1, p1) = StoryAuctionEngine.applyCopied(state, StorySelectionAction.NEXT)
        assertEquals(SelectedStory(1, "A1"), p1)
        assertEquals(1, s1.cursor)

        val (s2, p2) = StoryAuctionEngine.applyCopied(s1, StorySelectionAction.NEXT)
        assertEquals(SelectedStory(2, "B2"), p2)

        val (s2Repeat, pRep) = StoryAuctionEngine.applyCopied(s2, StorySelectionAction.REPEAT)
        assertEquals(SelectedStory(2, "B2"), pRep)
        assertEquals(2, s2Repeat.cursor)

        val (sBack, pBack) = StoryAuctionEngine.applyCopied(s2Repeat, StorySelectionAction.PREVIOUS)
        assertEquals(SelectedStory(1, "A1"), pBack)
        assertEquals(1, sBack.cursor)

        val paused = StoryAuctionEngine.pause(sBack)
        assertEquals(StoryAuctionPhase.PAUSED, paused.phase)
        // 暂停态不允许 NEXT，但允许 REPEAT 回看当前句
        assertNull(StoryAuctionEngine.applyCopied(paused, StorySelectionAction.NEXT).second)
        assertNotNull(StoryAuctionEngine.applyCopied(paused, StorySelectionAction.REPEAT).second)

        // 全部复制完成后进入 DONE
        val resumed = StoryAuctionEngine.start(paused)
        val (sNext2, _) = StoryAuctionEngine.applyCopied(resumed, StorySelectionAction.NEXT)
        val (sDone, pLast) = StoryAuctionEngine.applyCopied(sNext2, StorySelectionAction.NEXT)
        assertEquals(SelectedStory(3, "C3"), pLast)
        assertEquals(StoryAuctionPhase.DONE, sDone.phase)

        val cleared = StoryAuctionEngine.resetAndClear()
        assertEquals(StoryAuctionPhase.IDLE, cleared.phase)
        assertTrue(cleared.lines.isEmpty())
    }

    @Test
    fun marketFilterSortAndProfitCalculatorComputeAccurateTotals() {
        val filter = BazaarMarketFilter(
            category = BazaarItemCategory.FURNITURE,
            minPrice = 150,
            maxPrice = 300,
            profitableOnly = true,
            sortMode = BazaarMarketSortMode.PRICE_DESC,
            auctionMultiplierPct = 100,
        )
        val matched = BazaarMarketEngine.filterAndSort(BazaarMarketEngine.DEFAULT_CATALOG, filter)
        assertTrue(matched.isNotEmpty())
        assertTrue(matched.all { it.category == BazaarItemCategory.FURNITURE && it.baseSellPrice in 150..300 })
        assertTrue(matched.zipWithNext().all { (a, b) -> a.baseSellPrice >= b.baseSellPrice })

        // 验证亏损条目在 profitableOnly=true 时被剔除
        val allProfitable = BazaarMarketEngine.filterAndSort(
            BazaarMarketEngine.DEFAULT_CATALOG,
            BazaarMarketFilter(profitableOnly = true, auctionMultiplierPct = 100),
        )
        assertTrue(allProfitable.none { it.id == "star_note_fence" })

        // 验证收益汇总与溢价倍率联动
        val summaryBase = BazaarMarketEngine.summarizeBasket(
            catalog = BazaarMarketEngine.DEFAULT_CATALOG,
            quantitiesById = mapOf("amila_card_table" to 2, "star_magic_doll" to 3),
            auctionMultiplierPct = 100,
        )
        assertEquals(2, summaryBase.selectedKindCount)
        assertEquals(5, summaryBase.totalQuantity)
        assertEquals(2L * 440L + 3L * 102L, summaryBase.grossRevenue)
        assertEquals(2L * 260L + 3L * 60L, summaryBase.totalCost)
        assertEquals(summaryBase.grossRevenue - summaryBase.totalCost, summaryBase.netProfit)

        val summaryBoosted = BazaarMarketEngine.summarizeBasket(
            catalog = BazaarMarketEngine.DEFAULT_CATALOG,
            quantitiesById = mapOf("amila_card_table" to 2, "star_magic_doll" to 3),
            auctionMultiplierPct = 130,
        )
        assertTrue(summaryBoosted.netProfit > summaryBase.netProfit)
    }

    @Test
    fun viewModelCoordinatesTabsFiltersStoriesAndBasket() {
        val nowMs = epochMs(2026, 12, 26, 10, 0)
        val vm = BazaarAssistantViewModel(
            clock = { nowMs },
            zoneId = shanghai,
            localizedItemNameOf = { item -> "Item_${item.id}" },
            autoTick = false,
        )

        assertEquals(BazaarSectionTab.ROTATION_CALENDAR, vm.uiState.value.activeTab)
        assertEquals(BazaarRotationCalendarEngine.DEFAULT_RULES.size, vm.uiState.value.schedules.size)

        vm.selectActivityCategory(BazaarActivityCategory.PROFIT)
        assertTrue(vm.uiState.value.schedules.all { it.rule.category == BazaarActivityCategory.PROFIT })

        vm.selectTab(BazaarSectionTab.STORY_AUCTION)
        vm.editStoryDraft("First joke\nSecond joke")
        vm.startStorySession()
        val first = vm.consumeStory(StorySelectionAction.NEXT)
        assertEquals("First joke", first?.text)

        vm.selectTab(BazaarSectionTab.MARKET_PROFIT)
        vm.updateMarketQuery("amila")
        assertEquals(1, vm.uiState.value.filteredItems.size)
        vm.adjustBasketQuantity("amila_card_table", 2)
        assertEquals(2, vm.uiState.value.profitSummary.totalQuantity)
        vm.updateAuctionMultiplier(150)
        assertEquals(2L * 660L, vm.uiState.value.profitSummary.grossRevenue)
        vm.clearBasket()
        assertEquals(0, vm.uiState.value.profitSummary.totalQuantity)
    }
}
