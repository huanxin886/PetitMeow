package com.aliothmoon.maafw.schedule

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.DayOfWeek
import java.time.LocalDate
import java.time.LocalTime
import java.time.ZoneId
import java.time.ZoneOffset

class ScheduleWindowDeadlineTest {

    private val utc: ZoneId = ZoneOffset.UTC

    @Test
    fun `same day end time resolves to same calendar date`() {
        val startMs = LocalDate.of(2026, 12, 25).atTime(8, 0).atZone(utc).toInstant().toEpochMilli()
        val expectedEndMs = LocalDate.of(2026, 12, 25).atTime(10, 30).atZone(utc).toInstant().toEpochMilli()

        assertFalse(ScheduleWindowDeadline.isOvernight(LocalTime.of(8, 0), LocalTime.of(10, 30)))
        assertEquals(expectedEndMs, ScheduleWindowDeadline.resolveDeadlineEpochMs(startMs, "10:30", utc))
    }

    @Test
    fun `overnight end time resolves to next calendar date`() {
        val startMs = LocalDate.of(2026, 12, 25).atTime(23, 0).atZone(utc).toInstant().toEpochMilli()
        val expectedEndMs = LocalDate.of(2026, 12, 26).atTime(2, 0).atZone(utc).toInstant().toEpochMilli()

        assertTrue(ScheduleWindowDeadline.isOvernight(LocalTime.of(23, 0), LocalTime.of(2, 0)))
        assertEquals(expectedEndMs, ScheduleWindowDeadline.resolveDeadlineEpochMs(startMs, "02:00", utc))
    }

    @Test
    fun `equal start and end time or blank input is rejected`() {
        val startMs = LocalDate.of(2026, 12, 25).atTime(23, 0).atZone(utc).toInstant().toEpochMilli()
        assertFalse(ScheduleWindowDeadline.isValidEndTime(LocalTime.of(23, 0), "23:00"))
        assertFalse(ScheduleWindowDeadline.isValidEndTime(LocalTime.of(23, 0), "25:00"))
        assertNull(ScheduleWindowDeadline.resolveDeadlineEpochMs(startMs, "23:00", utc))
        assertNull(ScheduleWindowDeadline.resolveDeadlineEpochMs(startMs, "", utc))
        assertNull(ScheduleWindowDeadline.resolveDeadlineEpochMs(startMs, null, utc))
    }

    @Test
    fun `endTimeFor looks up fixed time map by HHmm clock key`() {
        val strategy = ScheduleStrategy(
            name = "Night",
            runConfigurationId = "cfg-1",
            scheduleType = ScheduleType.FIXED_TIME,
            daysOfWeek = setOf(DayOfWeek.FRIDAY),
            executionTimes = listOf(LocalTime.of(8, 0), LocalTime.of(23, 0)),
            executionEndTimes = mapOf("23:00" to "02:00"),
        )
        val nightMs = LocalDate.of(2026, 12, 25).atTime(23, 0, 12).atZone(utc).toInstant().toEpochMilli()
        val morningMs = LocalDate.of(2026, 12, 25).atTime(8, 0).atZone(utc).toInstant().toEpochMilli()

        assertEquals("02:00", ScheduleWindowDeadline.endTimeFor(strategy, nightMs, utc))
        assertNull(ScheduleWindowDeadline.endTimeFor(strategy, morningMs, utc))
        assertTrue(strategy.isValid)
    }

    @Test
    fun `strategy validation rejects equal end time or orphaned start key`() {
        val base = ScheduleStrategy(
            name = "Night",
            runConfigurationId = "cfg-1",
            scheduleType = ScheduleType.FIXED_TIME,
            daysOfWeek = setOf(DayOfWeek.FRIDAY),
            executionTimes = listOf(LocalTime.of(23, 0)),
        )
        assertTrue(ScheduleFieldError.END_TIMES in base.copy(executionEndTimes = mapOf("23:00" to "23:00")).validationErrors)
        assertTrue(ScheduleFieldError.END_TIMES in base.copy(executionEndTimes = mapOf("22:00" to "02:00")).validationErrors)
        assertTrue(base.copy(executionEndTimes = mapOf("23:00" to "02:00")).validationErrors.isEmpty())
    }
}
