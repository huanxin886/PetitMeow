package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.qqbot.QqBotStatusSnapshotProvider
import com.aliothmoon.maafw.telemetry.RunsTelemetryReporter
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class EatDiagnosticsTest {

    @Test
    fun allEatStopReasonsHaveUniqueCodeLabelAndAdvice() {
        val codes = EatStopReason.entries.map { it.code }
        assertEquals(12, EatStopReason.entries.size)
        assertEquals(EatStopReason.entries.size, codes.toSet().size)
        for (reason in EatStopReason.entries) {
            assertTrue("code must start with eat_", reason.code.startsWith("eat_"))
            assertEquals(reason, EatDiagnostics.fromCode(reason.code))
            assertEquals(reason, EatDiagnostics.fromCode("  ${reason.code.uppercase()}  "))
            assertTrue(EatDiagnostics.isEatReason(reason.code))
            assertEquals(reason.labelRes, EatDiagnostics.resolveLabelRes(reason.code))
            assertEquals(reason.adviceRes, EatDiagnostics.resolveAdviceRes(reason.code))
        }
        assertEquals(EatStopReason.SLOT_HIDDEN, EatDiagnostics.fromCode("eat_slot_hidden"))
        assertTrue(EatDiagnostics.isEatReason("eat_slot_hidden"))
        assertEquals(R.string.eat_diag_reason_slot_hidden, EatDiagnostics.resolveLabelRes("eat_slot_hidden"))
        assertEquals(R.string.eat_diag_advice_slot_hidden, EatDiagnostics.resolveAdviceRes("eat_slot_hidden"))
        assertNull(EatDiagnostics.fromCode(null))
        assertNull(EatDiagnostics.fromCode(""))
        assertNull(EatDiagnostics.fromCode("network_fatal"))
        assertFalse(EatDiagnostics.isEatReason("bag_full"))
    }

    @Test
    fun qqBotResolverMapsAllEatStopReasons() {
        for (reason in EatStopReason.entries) {
            val rendered = QqBotStatusSnapshotProvider.resolveFishingInterruptReason(
                raw = reason.code,
                renderText = { "res:${reason.code}" },
            )
            assertEquals("res:${reason.code}", rendered)
        }
    }

    @Test
    fun runsTelemetryReporterPreservesSanitizedEatStopReasonCode() {
        val session = FishingSessionRecord(
            sessionId = "s1",
            dayKey = "2026-12-16",
            mode = FishingMode.POND.wire,
            startedAtMs = 1_000L,
            endedAtMs = 61_000L,
            updatedAtMs = 61_000L,
            durationSecs = 60L,
            status = FishingSessionRecord.STATUS_INTERRUPTED,
            interruptReason = EatStopReason.FOOD_NOT_CONFIGURED.code,
            casts = 3,
            catches = 2,
            eats = 1,
        )
        val dto = RunsTelemetryReporter.buildFishingStats(listOf(session))
        assertNotNull(dto)
        assertEquals("eat_food_not_configured", dto!!.interruptReason)
    }
}
