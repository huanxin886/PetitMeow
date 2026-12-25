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
    fun `scheduler suppresses DND hour and uses injected zoneId for datePrefix outside DND`() = runTest {
        val zone = ZoneId.of("Asia/Shanghai")
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                starOrderReminderEnabled = "true",
                starOrderReminderMuted = "false",
                starOrderExternalNotifyEnabled = "true",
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

        // 2026-12-22 00:00:05 Asia/Shanghai == 2026-12-21 16:00:05 UTC（跨日边界，验证 datePrefix 使用注入时区）
        settingsFlow.value = settingsFlow.value.copy(starOrderQuietEnabled = "false")
        val shanghaiMidnightMs = ZonedDateTime.of(2026, 12, 22, 0, 0, 5, 0, zone).toInstant().toEpochMilli()
        assertTrue(scheduler.checkAndFireIfDue(shanghaiMidnightMs))
        assertEquals(1, chimeCount)
        verify(exactly = 1) {
            externalService.sendReport(
                match { it.status == NotificationReportStatus.STAR_ORDER && it.datePrefix == "12-22" },
                isNull(),
                isNull(),
            )
        }
    }

    @Test
    fun `quiet periods cap at 4`() {
        // 超过 4 段免打扰时截断为前 4 段（1 主段 + 3 附加段）
        val settings = NotificationSettings(
            starOrderQuietEnabled = "true",
            starOrderQuietPeriods = "23-8,10-11,12-13,14-15,16-17,18-19",
        )
        val parsed = StarOrderFishingOptions.fromSettings(settings)
        assertEquals(StarOrderFishingOptions.MAX_QUIET_PERIODS, parsed.allQuietPeriods.size)
        assertEquals(3, parsed.extraQuietPeriods.size)
        assertEquals("23-8,10-11,12-13,14-15", parsed.encodeQuietPeriods())
        assertTrue(parsed.isSilentAtHour(14))
        assertFalse(parsed.isSilentAtHour(16))
    }
}
