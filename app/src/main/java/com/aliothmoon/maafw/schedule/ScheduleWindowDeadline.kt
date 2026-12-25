package com.aliothmoon.maafw.schedule

import java.time.Instant
import java.time.LocalTime
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.time.format.DateTimeParseException

/**
 * 定时启动时段的可选跨天结束时间解析与校验（对应 MaaPetit #1517）
 *
 * - 结束时间严格校验为 `HH:mm`（00:00..23:59）且不可与开始时间相同；
 * - 若结束时刻早于开始时刻（如 `23:00` → `02:00`），视为跨天结束，落到触发日期的次日；
 * - 否则落到触发日期的当日。
 */
object ScheduleWindowDeadline {

    val CLOCK_FORMAT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")

    fun formatClock(time: LocalTime): String = time.format(CLOCK_FORMAT)

    fun parseClockTime(raw: String?): LocalTime? {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.length != 5 || trimmed[2] != ':') return null
        return try {
            LocalTime.parse(trimmed, CLOCK_FORMAT)
        } catch (_: DateTimeParseException) {
            null
        }
    }

    /** 结束时间有效且与开始时间不同 */
    fun isValidEndTime(startTime: LocalTime, endTimeRaw: String?): Boolean {
        val end = parseClockTime(endTimeRaw) ?: return false
        return end != startTime
    }

    /** 结束时刻早于开始时刻即跨天窗口（如 23:00 -> 02:00） */
    fun isOvernight(startTime: LocalTime, endTime: LocalTime): Boolean = endTime.isBefore(startTime)

    /**
     * 按本次触发的原定时刻解析结束截止 epochMs。
     * 结束时间留空或与开始时刻相同返回 null；跨天时自动加 1 天并在 [zone] 下求 ZonedDateTime，兼容夏令时切换。
     */
    fun resolveDeadlineEpochMs(
        scheduledTimeMs: Long,
        endTimeRaw: String?,
        zone: ZoneId = ZoneId.systemDefault(),
    ): Long? {
        if (scheduledTimeMs <= 0L) return null
        val endTime = parseClockTime(endTimeRaw) ?: return null
        val startZoned = Instant.ofEpochMilli(scheduledTimeMs).atZone(zone)
        val startTime = startZoned.toLocalTime().withSecond(0).withNano(0)
        if (endTime == startTime) return null
        val endDate = if (isOvernight(startTime, endTime)) {
            startZoned.toLocalDate().plusDays(1)
        } else {
            startZoned.toLocalDate()
        }
        return endDate.atTime(endTime).atZone(zone).toInstant().toEpochMilli()
    }

    /** 查找固定时间规则里对应原定触发时刻的结束时间配置（格式 `HH:mm`） */
    fun endTimeFor(
        strategy: ScheduleStrategy,
        scheduledTimeMs: Long,
        zone: ZoneId = ZoneId.systemDefault(),
    ): String? {
        if (strategy.scheduleType != ScheduleType.FIXED_TIME) return null
        if (strategy.executionEndTimes.isEmpty() || scheduledTimeMs <= 0L) return null
        val startKey = Instant.ofEpochMilli(scheduledTimeMs)
            .atZone(zone)
            .toLocalTime()
            .withSecond(0)
            .withNano(0)
            .format(CLOCK_FORMAT)
        return strategy.executionEndTimes[startKey]
    }
}
