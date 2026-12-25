package com.aliothmoon.maafw.bazaar

import com.aliothmoon.maafw.stats.serverGameDate
import com.aliothmoon.maafw.stats.gameDayStartEpochMs
import java.time.DayOfWeek
import java.time.LocalDate
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/** 星空街市轮换玩法分类（语义对齐上游 #1523）。 */
enum class BazaarActivityCategory {
    INTERACTIVE,
    PROFIT,
    COLLECTIBLE,
}

/** 星空街市轮换玩法标识。 */
enum class BazaarActivityType {
    STORY_AUCTION,
    RHYTHM_CHALLENGE,
    BRIDGE_FISHING,
    AMILA_TABLE,
    STARLIGHT_EXCHANGE,
    HEADWEAR_GIFTBOX,
}

/** 当前档期状态。 */
enum class BazaarScheduleStatus {
    ACTIVE,
    UPCOMING,
}

/**
 * 周期推算模式：
 * - [CycleWindow]：固定起始基准日 + 周期天数 + 每期连续开放天数（数学取模支持任意过去/未来日期）；
 * - [WeeklyDays]：每周固定开放星期集合（适合常驻周轮换活动）。
 */
sealed interface BazaarCadence {
    data class CycleWindow(
        val anchorDate: LocalDate,
        val cycleDays: Int,
        val activeDays: Int,
    ) : BazaarCadence {
        init {
            require(cycleDays >= 1) { "cycleDays must be >= 1" }
            require(activeDays in 1..cycleDays) { "activeDays must be in 1..cycleDays" }
        }
    }

    data class WeeklyDays(
        val activeDaysOfWeek: Set<DayOfWeek>,
    ) : BazaarCadence {
        init {
            require(activeDaysOfWeek.isNotEmpty()) { "activeDaysOfWeek must not be empty" }
        }
    }
}

/** 单条星空街市轮换活动周期规则。 */
data class BazaarRotationRule(
    val id: String,
    val type: BazaarActivityType,
    val category: BazaarActivityCategory,
    val cadence: BazaarCadence,
    val priority: Int = 0,
)

/** 单次档期窗口（含闭区间起止游戏日）。 */
data class BazaarOccurrenceWindow(
    val startDate: LocalDate,
    val endDate: LocalDate,
) {
    val durationDays: Int get() = (endDate.toEpochDay() - startDate.toEpochDay()).toInt() + 1
}

/** 某一轮换玩法在指定时刻的推算快照。 */
data class BazaarActivitySchedule(
    val rule: BazaarRotationRule,
    val status: BazaarScheduleStatus,
    val window: BazaarOccurrenceWindow,
    /** 进行中表示距离本档期结束剩余毫秒；未开始表示距离下期开启剩余毫秒。 */
    val countdownMs: Long,
    val nextWindow: BazaarOccurrenceWindow,
)

/** 单游戏日的街市开放矩阵条目。 */
data class BazaarDaySchedule(
    val date: LocalDate,
    val dayKey: String,
    val isToday: Boolean,
    val activeRules: List<BazaarRotationRule>,
)

/**
 * 星空街市轮换日历确定性推算引擎（纯 Kotlin，零 Android 依赖）。
 *
 * 所有日期切分严格遵循游戏内每日 06:00 刷新机制（复用 [serverGameDate] 与 [gameDayStartEpochMs]），
 * 确保凌晨 00:00–05:59 与游戏服务器归属同一游戏日。
 */
object BazaarRotationCalendarEngine {

    /** 星空街市轮换周期参考规则表（按 06:00 游戏日推算）。 */
    val DEFAULT_RULES: List<BazaarRotationRule> = listOf(
        BazaarRotationRule(
            id = "story_auction",
            type = BazaarActivityType.STORY_AUCTION,
            category = BazaarActivityCategory.INTERACTIVE,
            cadence = BazaarCadence.CycleWindow(
                anchorDate = LocalDate.of(2026, 1, 5),
                cycleDays = 14,
                activeDays = 7,
            ),
            priority = 100,
        ),
        BazaarRotationRule(
            id = "rhythm_challenge",
            type = BazaarActivityType.RHYTHM_CHALLENGE,
            category = BazaarActivityCategory.INTERACTIVE,
            cadence = BazaarCadence.CycleWindow(
                anchorDate = LocalDate.of(2026, 1, 12),
                cycleDays = 14,
                activeDays = 7,
            ),
            priority = 90,
        ),
        BazaarRotationRule(
            id = "bridge_fishing",
            type = BazaarActivityType.BRIDGE_FISHING,
            category = BazaarActivityCategory.PROFIT,
            cadence = BazaarCadence.WeeklyDays(
                activeDaysOfWeek = setOf(
                    DayOfWeek.MONDAY,
                    DayOfWeek.WEDNESDAY,
                    DayOfWeek.FRIDAY,
                    DayOfWeek.SATURDAY,
                    DayOfWeek.SUNDAY,
                ),
            ),
            priority = 80,
        ),
        BazaarRotationRule(
            id = "amila_table",
            type = BazaarActivityType.AMILA_TABLE,
            category = BazaarActivityCategory.INTERACTIVE,
            cadence = BazaarCadence.WeeklyDays(
                activeDaysOfWeek = setOf(
                    DayOfWeek.TUESDAY,
                    DayOfWeek.THURSDAY,
                    DayOfWeek.SATURDAY,
                    DayOfWeek.SUNDAY,
                ),
            ),
            priority = 70,
        ),
        BazaarRotationRule(
            id = "starlight_exchange",
            type = BazaarActivityType.STARLIGHT_EXCHANGE,
            category = BazaarActivityCategory.PROFIT,
            cadence = BazaarCadence.CycleWindow(
                anchorDate = LocalDate.of(2026, 1, 1),
                cycleDays = 7,
                activeDays = 7,
            ),
            priority = 60,
        ),
        BazaarRotationRule(
            id = "headwear_giftbox",
            type = BazaarActivityType.HEADWEAR_GIFTBOX,
            category = BazaarActivityCategory.COLLECTIBLE,
            cadence = BazaarCadence.CycleWindow(
                anchorDate = LocalDate.of(2026, 1, 3),
                cycleDays = 7,
                activeDays = 3,
            ),
            priority = 50,
        ),
    )

    fun isRuleActiveOn(rule: BazaarRotationRule, gameDate: LocalDate): Boolean = when (val c = rule.cadence) {
        is BazaarCadence.CycleWindow -> {
            val diffDays = gameDate.toEpochDay() - c.anchorDate.toEpochDay()
            val posInCycle = Math.floorMod(diffDays, c.cycleDays.toLong()).toInt()
            posInCycle < c.activeDays
        }
        is BazaarCadence.WeeklyDays -> gameDate.dayOfWeek in c.activeDaysOfWeek
    }

    /** 计算给定规则在 [nowMs] 时刻的当前/下期档期与精确倒计时。 */
    fun evaluateRule(
        rule: BazaarRotationRule,
        nowMs: Long,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): BazaarActivitySchedule {
        val gameDate = serverGameDate(nowMs, zoneId)
        val activeNow = isRuleActiveOn(rule, gameDate)
        val currentOrNext = if (activeNow) {
            contiguousActiveWindowContaining(rule, gameDate)
        } else {
            nextActiveWindowAfter(rule, gameDate)
        }
        val nextWindow = nextActiveWindowAfter(rule, currentOrNext.endDate)

        val boundaryDate = if (activeNow) {
            currentOrNext.endDate.plusDays(1)
        } else {
            currentOrNext.startDate
        }
        val boundaryMs = gameDayStartEpochMs(boundaryDate.format(DateTimeFormatter.ISO_LOCAL_DATE), zoneId)
        val countdownMs = (boundaryMs - nowMs).coerceAtLeast(0L)

        return BazaarActivitySchedule(
            rule = rule,
            status = if (activeNow) BazaarScheduleStatus.ACTIVE else BazaarScheduleStatus.UPCOMING,
            window = currentOrNext,
            countdownMs = countdownMs,
            nextWindow = nextWindow,
        )
    }

    fun evaluateAll(
        nowMs: Long,
        zoneId: ZoneId = ZoneId.systemDefault(),
        rules: List<BazaarRotationRule> = DEFAULT_RULES,
    ): List<BazaarActivitySchedule> = rules
        .map { evaluateRule(it, nowMs, zoneId) }
        .sortedWith(
            compareBy<BazaarActivitySchedule> { it.status.ordinal }
                .thenBy { it.countdownMs }
                .thenByDescending { it.rule.priority },
        )

    fun filterSchedules(
        schedules: List<BazaarActivitySchedule>,
        category: BazaarActivityCategory? = null,
        status: BazaarScheduleStatus? = null,
    ): List<BazaarActivitySchedule> = schedules.filter { item ->
        (category == null || item.rule.category == category) &&
            (status == null || item.status == status)
    }

    /** 推算从当前游戏日起未来 [horizonDays] 天的每日开放矩阵。 */
    fun buildUpcomingCalendar(
        nowMs: Long,
        horizonDays: Int = 14,
        zoneId: ZoneId = ZoneId.systemDefault(),
        rules: List<BazaarRotationRule> = DEFAULT_RULES,
    ): List<BazaarDaySchedule> {
        val safeDays = horizonDays.coerceIn(1, 60)
        val today = serverGameDate(nowMs, zoneId)
        return (0 until safeDays).map { offset ->
            val date = today.plusDays(offset.toLong())
            val active = rules
                .filter { isRuleActiveOn(it, date) }
                .sortedByDescending { it.priority }
            BazaarDaySchedule(
                date = date,
                dayKey = date.format(DateTimeFormatter.ISO_LOCAL_DATE),
                isToday = offset == 0,
                activeRules = active,
            )
        }
    }

    /** 推算指定规则从 [fromDate]（含）起的后续 [count] 个档期窗口。 */
    fun nextOccurrences(
        rule: BazaarRotationRule,
        fromDate: LocalDate,
        count: Int,
    ): List<BazaarOccurrenceWindow> {
        if (count <= 0) return emptyList()
        val result = ArrayList<BazaarOccurrenceWindow>(count)
        var cursor = if (isRuleActiveOn(rule, fromDate)) {
            contiguousActiveWindowContaining(rule, fromDate)
        } else {
            nextActiveWindowAfter(rule, fromDate)
        }
        result.add(cursor)
        while (result.size < count) {
            cursor = nextActiveWindowAfter(rule, cursor.endDate)
            result.add(cursor)
        }
        return result
    }

    private fun contiguousActiveWindowContaining(
        rule: BazaarRotationRule,
        activeDate: LocalDate,
    ): BazaarOccurrenceWindow = when (val c = rule.cadence) {
        is BazaarCadence.CycleWindow -> {
            val diffDays = activeDate.toEpochDay() - c.anchorDate.toEpochDay()
            val posInCycle = Math.floorMod(diffDays, c.cycleDays.toLong()).toInt()
            val start = activeDate.minusDays(posInCycle.toLong())
            val end = start.plusDays((c.activeDays - 1).toLong())
            BazaarOccurrenceWindow(startDate = start, endDate = end)
        }
        is BazaarCadence.WeeklyDays -> {
            if (c.activeDaysOfWeek.size == 7) {
                BazaarOccurrenceWindow(startDate = activeDate, endDate = activeDate.plusDays(6))
            } else {
                var start = activeDate
                var guard = 0
                while (guard < 7 && isRuleActiveOn(rule, start.minusDays(1))) {
                    start = start.minusDays(1)
                    guard++
                }
                var end = activeDate
                guard = 0
                while (guard < 7 && isRuleActiveOn(rule, end.plusDays(1))) {
                    end = end.plusDays(1)
                    guard++
                }
                BazaarOccurrenceWindow(startDate = start, endDate = end)
            }
        }
    }

    private fun nextActiveWindowAfter(
        rule: BazaarRotationRule,
        afterDate: LocalDate,
    ): BazaarOccurrenceWindow = when (val c = rule.cadence) {
        is BazaarCadence.CycleWindow -> {
            val candidate = afterDate.plusDays(1)
            val diffDays = candidate.toEpochDay() - c.anchorDate.toEpochDay()
            val posInCycle = Math.floorMod(diffDays, c.cycleDays.toLong()).toInt()
            val start = if (posInCycle < c.activeDays) {
                candidate
            } else {
                candidate.plusDays((c.cycleDays - posInCycle).toLong())
            }
            val end = start.plusDays((c.activeDays - 1).toLong())
            BazaarOccurrenceWindow(startDate = start, endDate = end)
        }
        is BazaarCadence.WeeklyDays -> {
            var probe = afterDate.plusDays(1)
            for (step in 0 until 7) {
                if (isRuleActiveOn(rule, probe)) {
                    return contiguousActiveWindowContaining(rule, probe)
                }
                probe = probe.plusDays(1)
            }
            BazaarOccurrenceWindow(startDate = probe, endDate = probe)
        }
    }
}
