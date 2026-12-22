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

        // 默认英文 StarOrderQuoteLabels 与显式中文 labels 均应正确渲染（i18n 无硬编码中文）
        val defaultText = StarOrderFilterEngine.formatQuoteText(quote)
        assertTrue(defaultText.contains("① 云果 · 海鲜粥"))
        assertTrue(defaultText.contains("✅"))
        assertTrue(defaultText.contains("② 鹤玉 · Unknown Dish"))
        assertTrue(defaultText.contains("❓"))

        val zhLabels = StarOrderQuoteLabels(
            unknownPlanet = "未知星球",
            unknownDish = "未知料理",
            headerFormat = "可接剩余 %1\$d 次 · 符合条件 %2\$d 单",
            baseRewardFormat = "🪙 基础 %1\$d",
            bonusFeeFormat = "加急 +%1\$d",
            minutesFormat = "⏱ %1\$d 分钟",
            stockFormat = "库存 %1\$s",
            partialNotice = "（仅扫描部分列表，可能仍有更多订单）",
        )
        val zhText = StarOrderFilterEngine.formatQuoteText(quote, labels = zhLabels)
        assertTrue(zhText.contains("① 云果 · 海鲜粥"))
        assertTrue(zhText.contains("② 鹤玉 · 未知料理"))

        val section = StarOrderFilterEngine.toDomainSection(quote, labels = zhLabels)
        assertEquals("star_order_quote", section.id)
        assertEquals(3, section.items.size)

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
    fun `quiet periods cap at 4, zh-TW markers and localized display mapper work, and placeholder accounts are ignored`() {
        // 1) 超过 4 段免打扰时截断为前 4 段（1 主段 + 3 附加段）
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

        // 2) 繁体中文未知星球/接單後揭曉与名称本地化映射
        val quote = StarOrderQuote(
            hourEpoch = 500_000L,
            remainingQuota = 1,
            orders = listOf(
                StarOrderEntry(baseReward = 800, senderName = "來自未知星球", dishName = "接單後揭曉"),
                StarOrderEntry(baseReward = 600, senderName = "热贝尔", dishName = "卡拉红汁炖肉", stock = 1),
            ),
            partial = false,
        )
        val zhTwLabels = StarOrderQuoteLabels(
            unknownPlanet = "未知星球",
            unknownDish = "未知料理",
            headerFormat = "可接剩餘 %1\$d 次 · 符合條件 %2\$d 單",
            baseRewardFormat = "🪙 基礎 %1\$d",
            bonusFeeFormat = "加急 +%1\$d",
            minutesFormat = "⏱ %1\$d 分鐘",
            stockFormat = "庫存 %1\$s",
            partialNotice = "（僅掃描部分列表）",
        )
        val localized = StarOrderFilterEngine.formatQuoteText(quote, labels = zhTwLabels) { raw ->
            when (raw) {
                "热贝尔" -> "熱貝爾"
                "卡拉红汁炖肉" -> "卡拉紅醬燉肉"
                else -> raw
            }
        }
        assertTrue(localized.contains("① 未知星球 · 未知料理"))
        assertTrue(localized.contains("② 熱貝爾 · 卡拉紅醬燉肉"))

        // 3) 忽略空串与 "default" 占位账号
        val tracker = StarOrderDailyQuotaTracker(ZoneId.of("Asia/Shanghai"))
        assertEquals("CN:234567", tracker.resolveActiveAccount("", "CN:234567"))
        assertEquals("CN:234567", tracker.resolveActiveAccount("default", "CN:234567"))
        assertEquals(null, tracker.resolveActiveAccount("default", "   "))
        assertFalse(tracker.isKnownAccount("default"))
        assertFalse(tracker.isKnownAccount(""))
    }
}
