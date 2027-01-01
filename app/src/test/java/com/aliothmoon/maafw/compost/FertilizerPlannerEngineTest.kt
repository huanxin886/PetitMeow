package com.aliothmoon.maafw.compost

import java.time.LocalDateTime
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FertilizerPlannerEngineTest {

    private fun at(hour: Int, minute: Int, dayOfMonth: Int = 30): LocalDateTime =
        LocalDateTime.of(2026, 12, dayOfMonth, hour, minute, 0)

    @Test
    fun parsesAndFormatsClockValuesWithWraparound() {
        assertEquals(1410, FertilizerPlannerEngine.parseClockMinutes("23:30"))
        assertEquals(0, FertilizerPlannerEngine.parseClockMinutes("00:00"))
        assertNull(FertilizerPlannerEngine.parseClockMinutes("24:00"))
        assertNull(FertilizerPlannerEngine.parseClockMinutes("12:60"))
        assertNull(FertilizerPlannerEngine.parseClockMinutes("abc"))

        assertEquals("23:30", FertilizerPlannerEngine.formatClockMinutes(1410))
        assertEquals("01:30", FertilizerPlannerEngine.formatClockMinutes(1440 + 90))
        assertEquals("23:30", FertilizerPlannerEngine.formatClockMinutes(-30))
    }

    @Test
    fun measuresTimeToNextClockOccurrence() {
        assertEquals(150, FertilizerPlannerEngine.minutesUntilDeadline(at(21, 0), "23:30"))
        assertEquals(180, FertilizerPlannerEngine.minutesUntilDeadline(at(21, 0), "00:00"))
        assertEquals(1435, FertilizerPlannerEngine.minutesUntilDeadline(at(23, 50), "23:45"))
        assertNull(FertilizerPlannerEngine.minutesUntilDeadline(at(21, 0), "invalid"))
    }

    @Test
    fun respectsExplicitDateWithoutRollingExpiredDeadlinesForward() {
        val tomorrow08 = at(8, 0, dayOfMonth = 31)
        assertEquals(1500, FertilizerPlannerEngine.minutesUntilDeadline(at(7, 0, 30), tomorrow08))

        // 明确指定今天 08:00 且当前已 20:00，不得自动滚到明天
        assertEquals(0, FertilizerPlannerEngine.minutesUntilDeadline(at(20, 0, 30), at(8, 0, 30)))
        assertNull(FertilizerPlannerEngine.pickTierForDeadline(8, at(20, 0, 30), at(8, 0, 30)))

        val midnight = at(0, 0, dayOfMonth = 31)
        assertEquals(480, FertilizerPlannerEngine.minutesUntilDeadline(midnight, tomorrow08))
        assertTrue(FertilizerPlannerEngine.evaluateFertilizerDeadline(midnight, tomorrow08, 480).fits)
        assertEquals(0, FertilizerPlannerEngine.minutesUntilDeadline(tomorrow08, tomorrow08))
    }

    @Test
    fun evaluatesDeadlineFitAndOverrunAccurately() {
        val fits = FertilizerPlannerEngine.evaluateFertilizerDeadline(at(20, 0), "23:30", 160)!!
        assertTrue(fits.fits)
        assertEquals(0, fits.overMinutes)
        assertEquals("22:40", fits.finishClock)

        val late = FertilizerPlannerEngine.evaluateFertilizerDeadline(at(21, 0), "23:30", 240)!!
        assertFalse(late.fits)
        assertEquals(90, late.overMinutes)
        assertEquals("01:00", late.finishClock)
    }

    @Test
    fun picksHighestFittingDeadlineTierAcrossPlantingLevels() {
        // Lv.1..12 最大袋数：Lv.1=15, Lv.2=20, Lv.11=65, Lv.12=75
        assertEquals(15, FertilizerPlannerEngine.maxBagsForLevel(1))
        assertEquals(20, FertilizerPlannerEngine.maxBagsForLevel(2))
        assertEquals(65, FertilizerPlannerEngine.maxBagsForLevel(11))
        assertEquals(75, FertilizerPlannerEngine.maxBagsForLevel(12))

        // Lv.1-2 首档 10 袋门槛 10 分；Lv.3+ 为 7 分
        assertEquals(10, FertilizerPlannerEngine.getFertilizerTiersForLevel(2).first { it.bags == 10 }.scoreBar)
        assertEquals(7, FertilizerPlannerEngine.getFertilizerTiersForLevel(3).first { it.bags == 10 }.scoreBar)

        val tiers = FertilizerPlannerEngine.getFertilizerTiersWithDeadline(8, at(20, 0), "23:30")
            .filter { FertilizerPlannerEngine.isDeadlineTier(it.tier) }
        assertTrue(tiers.first { it.bags == 10 }.status.fits)
        assertFalse(tiers.first { it.bags == 15 }.status.fits)
        assertEquals(10, FertilizerPlannerEngine.pickTierForDeadline(8, at(20, 0), "23:30")?.bags)

        // 20:00 -> 04:00 共 480 分钟，恰好匹配 30 袋档位
        assertEquals(30, FertilizerPlannerEngine.pickTierForDeadline(8, at(20, 0), "04:00")?.bags)
        // 21:00 -> 23:30 仅 150 分钟，所有 >=10 袋档位均赶不上
        assertNull(FertilizerPlannerEngine.pickTierForDeadline(8, at(21, 0), "23:30"))

        // Lv.12 满时间窗口（20 小时 = 1200 分钟）最高可达 75 袋
        val nextDay20h = at(7, 0, 30).plusMinutes(1200)
        assertEquals(75, FertilizerPlannerEngine.pickTierForDeadline(12, at(7, 0, 30), nextDay20h)?.bags)
    }

    @Test
    fun deadlineAtAndShiftPreserveClockAndRespectDayBounds() {
        val now = at(7, 0, dayOfMonth = 31)
        val initial = FertilizerPlannerEngine.deadlineAt(now, "23:30")!!
        assertEquals(31, initial.dayOfMonth)
        assertEquals(23, initial.hour)
        assertEquals(30, initial.minute)

        // 切换次日保留 23:30
        val tomorrow = FertilizerPlannerEngine.deadlineAt(now, "23:30", DeadlineDay.TOMORROW)!!
        assertEquals(1, tomorrow.dayOfMonth)
        assertEquals(23, tomorrow.hour)

        // 今日 23:30 加 30 分钟跨入次日 00:00
        val rolled = FertilizerPlannerEngine.shiftDeadline(now, initial, 30)
        assertEquals(1, rolled.dayOfMonth)
        assertEquals(0, rolled.hour)
        assertEquals(0, rolled.minute)

        // 超出 [今日 00:00, 次日 23:59] 保持原值
        val capped = FertilizerPlannerEngine.shiftDeadline(now, tomorrow, 60)
        assertEquals(tomorrow, capped)
    }

    @Test
    fun evaluatesNpkPrioritySuperiorBeatsFaster() {
        // 2 枯萎苗给 N=10, P=10, K=10：同时满足提质与速生，按官方 prio=3 必须优先触发提质
        val eval = FertilizerPlannerEngine.evaluateFertilizerBlend(
            plantingLevel = 8,
            inputs = listOf(FertilizerInputItem("withered", MaterialRank.NORMAL, 2)),
        )
        assertEquals(FertilizerBonus.SUPERIOR, eval.triggeredBonus)
        assertEquals(10.0, eval.totalN, 0.001)
        assertEquals(10.0, eval.totalP, 0.001)
        assertEquals(10.0, eval.totalK, 0.001)
        assertEquals(4500.0 / 12000.0, eval.probabilities[FertilizerId.SUPERIOR]!!, 0.0001)
        assertEquals(2500.0 / 12000.0, eval.probabilities[FertilizerId.FASTER]!!, 0.0001)

        // 1 枯萎苗 + 1 普通鱼给 N=5, P=7, K=5：N<8 不触发提质，精准触发速生
        val fasterEval = FertilizerPlannerEngine.evaluateFertilizerBlend(
            plantingLevel = 8,
            inputs = listOf(
                FertilizerInputItem("withered", MaterialRank.NORMAL, 1),
                FertilizerInputItem("fish_bug_sea", MaterialRank.NORMAL, 1),
            ),
        )
        assertEquals(FertilizerBonus.FASTER, fasterEval.triggeredBonus)
        assertEquals(4500.0 / 12000.0, fasterEval.probabilities[FertilizerId.FASTER]!!, 0.0001)
    }

    @Test
    fun recommendsValidCombosWithinItemLimitAcrossAllLevelsAndTargets() {
        for (level in listOf(1, 2, 3, 8, 12)) {
            val deadlineTiers = FertilizerPlannerEngine.getFertilizerTiersForLevel(level)
                .filter { FertilizerPlannerEngine.isDeadlineTier(it) }
            for (tier in listOf(deadlineTiers.first(), deadlineTiers.last())) {
                for (target in FertilizerId.entries) {
                    val combos = FertilizerPlannerEngine.recommendFertilizerCombos(level, target, tier.bags)
                    assertTrue("Expected combos for lv=$level target=$target bags=${tier.bags}", combos.isNotEmpty())
                    val best = combos.first()
                    assertFalse(
                        "Best combo exceeded 50 items for lv=$level target=$target bags=${tier.bags}: ${best.evalResult.totalItems}",
                        best.evalResult.exceedsItemLimit,
                    )
                    assertTrue(
                        "Best combo bags ${best.evalResult.outputBags} < target ${tier.bags}",
                        best.evalResult.outputBags >= tier.bags,
                    )
                    when (target) {
                        FertilizerId.SUPERIOR -> assertEquals(FertilizerBonus.SUPERIOR, best.evalResult.triggeredBonus)
                        FertilizerId.FASTER -> assertEquals(FertilizerBonus.FASTER, best.evalResult.triggeredBonus)
                        FertilizerId.PROLIFIC -> assertEquals(FertilizerBonus.NONE, best.evalResult.triggeredBonus)
                    }
                    assertNotNull(best.id)
                }
            }
        }
    }
}
