package com.aliothmoon.maafw.notification

import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneId
import java.time.ZonedDateTime

class StarOrderFishingFilterTest {

    @Test
    fun `quiet periods handle same-day, cross-midnight, multi-window, and round-trip when disabled`() {
        val overnight = StarOrderQuietPeriod(23, 8)
        assertTrue(overnight.contains(23))
        assertTrue(overnight.contains(0))
        assertTrue(overnight.contains(7))
        assertFalse(overnight.contains(8))
        assertFalse(overnight.contains(22))

        val noon = StarOrderQuietPeriod(12, 14)
        assertTrue(noon.contains(12))
        assertTrue(noon.contains(13))
        assertFalse(noon.contains(14))

        val settings = NotificationSettings(
            starOrderFishingAutoCheckEnabled = "true",
            starOrderMinBaseReward = "750",
            starOrderQuietEnabled = "false",
            starOrderQuietPeriods = "23-8,12-14,22-2",
        )
        val parsed = StarOrderFishingOptions.fromSettings(settings)
        assertTrue(parsed.fishingAutoCheckEnabled)
        assertEquals(750, parsed.minBaseReward)
        assertFalse(parsed.quietEnabled)
        assertEquals(StarOrderQuietPeriod(23, 8), parsed.primaryQuiet)
        assertEquals(listOf(StarOrderQuietPeriod(12, 14), StarOrderQuietPeriod(22, 2)), parsed.extraQuietPeriods)
        assertEquals("23-8,12-14,22-2", parsed.encodeQuietPeriods())
        assertFalse(parsed.isSilentAtHour(23))

        val enabledQuiet = parsed.copy(quietEnabled = true)
        assertTrue(enabledQuiet.isSilentAtHour(23))
        assertTrue(enabledQuiet.isSilentAtHour(13))
        assertTrue(enabledQuiet.isSilentAtHour(1))
        assertFalse(enabledQuiet.isSilentAtHour(10))
    }

    @Test
    fun `filterReport requires accept button, filters by base reward only, sorts descending, and silences empty`() {
        val report = StarOrderInspectionReport(
            hourEpoch = 500_000L,
            patrolId = "patrol-1",
            status = "ok",
            remainingQuota = 2,
            orders = listOf(
                // Base 450 + bonus 200 = 650 total, but base < 600 -> MUST be excluded
                StarOrderEntry(baseReward = 450, senderName = "云果", dishName = "海鲜粥", hasAcceptButton = true, bonusFee = 200),
                // Missing accept button -> MUST be excluded
                StarOrderEntry(baseReward = 800, senderName = "已接单", dishName = "烤鱼", hasAcceptButton = false),
                // Qualifying hidden dish
                StarOrderEntry(baseReward = 600, senderName = "鹤玉", dishName = "接单后揭晓", hasAcceptButton = true),
                // Qualifying higher base reward
                StarOrderEntry(baseReward = 800, senderName = "云果", dishName = "海鲜粥", hasAcceptButton = true, stock = 3),
            ),
        )
        val outcome = StarOrderFilterEngine.filterReport(
            report = report,
            expectedPatrolId = "patrol-1",
            expectedHourEpoch = 500_000L,
            minBaseReward = 600,
        )
        assertTrue(outcome is StarOrderFilterOutcome.Matched)
        val quote = (outcome as StarOrderFilterOutcome.Matched).quote
        assertEquals(2, quote.orders.size)
        assertEquals(800, quote.orders[0].baseReward)
        assertEquals(600, quote.orders[1].baseReward)

        val text = StarOrderFilterEngine.formatQuoteText(quote)
        assertTrue(text.contains("① 云果 · 海鲜粥"))
        assertTrue(text.contains("✅"))
        assertTrue(text.contains("② 鹤玉 · 未知料理"))
        assertTrue(text.contains("❓"))

        // None qualify -> Quiet
        val quietOutcome = StarOrderFilterEngine.filterReport(
            report = report,
            expectedPatrolId = "patrol-1",
            expectedHourEpoch = 500_000L,
            minBaseReward = 1000,
        )
        assertEquals(StarOrderFilterOutcome.Quiet, quietOutcome)

        // Exhausted quota -> Quiet
        val exhaustedOutcome = StarOrderFilterEngine.filterReport(
            report = report.copy(status = "none", remainingQuota = 0),
            expectedPatrolId = "patrol-1",
            expectedHourEpoch = 500_000L,
            minBaseReward = 600,
        )
        assertEquals(StarOrderFilterOutcome.Quiet, exhaustedOutcome)
    }

    @Test
    fun `daily quota tracker isolates accounts and resets at 06_00 game day rollover`() {
        val zone = ZoneId.of("Asia/Shanghai")
        val tracker = StarOrderDailyQuotaTracker(zone)
        val beforeRollover = ZonedDateTime.of(2026, 12, 21, 5, 30, 0, 0, zone).toInstant().toEpochMilli()
        val afterRollover = ZonedDateTime.of(2026, 12, 21, 6, 5, 0, 0, zone).toInstant().toEpochMilli()

        tracker.markExhausted("CN:12345678", beforeRollover)
        assertTrue(tracker.isExhausted("CN:12345678", beforeRollover))
        assertFalse(tracker.isExhausted("CN:87654321", beforeRollover))
        assertFalse(tracker.isExhausted("UNKNOWN", beforeRollover))
        assertFalse(tracker.isExhausted("CN:12345678", afterRollover))
    }

    @Test
    fun `scheduler suppresses DND hour and delivers filtered fishing patrol quote outside DND`() = runTest {
        val zone = ZoneId.of("Asia/Shanghai")
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                starOrderReminderEnabled = "true",
                starOrderReminderMuted = "false",
                starOrderExternalNotifyEnabled = "true",
                starOrderFishingAutoCheckEnabled = "true",
                starOrderMinBaseReward = "600",
                starOrderQuietEnabled = "true",
                starOrderQuietPeriods = "23-8,12-14",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        every { settingsManager.settings } returns settingsFlow
        coEvery { settingsManager.current() } answers { settingsFlow.value }

        val eventNotifier = mockk<RunEventNotifier>(relaxed = true)
        val externalService = mockk<ExternalNotificationService>(relaxed = true)
        var chimeCount = 0

        val scheduler = StarOrderReminderScheduler(
            settingsManager = settingsManager,
            eventNotifier = eventNotifier,
            externalService = externalService,
            renderText = { "星订单提醒" },
            appScope = backgroundScope,
            zoneId = { zone },
            playLocalChime = { chimeCount++ },
        )

        // 01:00 inside 23-8 DND -> suppressed
        val dndMs = ZonedDateTime.of(2026, 12, 21, 1, 0, 5, 0, zone).toInstant().toEpochMilli()
        assertFalse(scheduler.checkAndFireIfDue(dndMs))
        assertEquals(0, chimeCount)
        verify(exactly = 0) { externalService.sendReport(any(), any(), any()) }

        // 10:00 outside DND -> fishing patrol quote delivered
        val activeTop = ZonedDateTime.of(2026, 12, 21, 10, 0, 0, 0, zone).toInstant().toEpochMilli()
        val activeHourEpoch = activeTop / StarOrderReminderScheduler.HOUR_MS
        val quote = StarOrderQuote(
            hourEpoch = activeHourEpoch,
            remainingQuota = 2,
            orders = listOf(
                StarOrderEntry(baseReward = 750, senderName = "云果", dishName = "海鲜粥", stock = 0, bonusFee = 15, minutes = 50),
            ),
            partial = false,
        )
        assertTrue(scheduler.deliverFishingPatrolQuote(quote, nowMs = activeTop + 5_000L))
        assertEquals(1, chimeCount)
        verify(exactly = 1) {
            externalService.sendReport(
                match { it.status == NotificationReportStatus.STAR_ORDER && it.summary.contains("云果 · 海鲜粥") && it.summary.contains("❌") },
                isNull(),
                isNull(),
            )
        }
    }
}
