package com.aliothmoon.maafw.runner

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class QueueResiliencePolicyTest {

    private fun outcome(taskName: String, outcome: TaskOutcome) = TaskOutcomeWire(
        executionId = "exec-1",
        taskInstanceId = "inst-$taskName",
        taskAttempt = 1,
        index = 0,
        taskName = taskName,
        outcome = outcome.name,
        success = outcome == TaskOutcome.SUCCEEDED,
    )

    @Test
    fun defaultConfigPreservesStrictBehavior() {
        val tracker = QueueResilienceTracker()
        val act = tracker.onTaskSettled(
            outcome = outcome("PetitClaimFootprints", TaskOutcome.FAILED),
            userCancelled = false,
            displayInvalid = false,
        )
        assertEquals(QueueResilienceAction.DefaultPolicy, act)
        assertEquals(0, tracker.consecutiveFailures)
        assertNull(tracker.formatSkippedSummary())
    }

    @Test
    fun continueOnFailureAllowsRecoveryAndTripsCircuitBreakerAtLimit() {
        val tracker = QueueResilienceTracker(
            QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 2),
        )

        val act1 = tracker.onTaskSettled(
            outcome = outcome("PetitClaimFootprints", TaskOutcome.FAILED),
            userCancelled = false,
            displayInvalid = false,
        )
        assertTrue(act1 is QueueResilienceAction.ContinueAfterFailure)
        assertEquals(1, tracker.consecutiveFailures)
        assertFalse(tracker.circuitBreakerTripped)

        // Recovery step succeeds -> resets consecutive streak
        val act2 = tracker.onTaskSettled(
            outcome = outcome("PetitStartApp", TaskOutcome.SUCCEEDED),
            userCancelled = false,
            displayInvalid = false,
        )
        assertEquals(QueueResilienceAction.ResetAndContinue, act2)
        assertEquals(0, tracker.consecutiveFailures)

        // Two consecutive failures trip the circuit breaker
        val act3 = tracker.onTaskSettled(
            outcome = outcome("TaskA", TaskOutcome.FAILED),
            userCancelled = false,
            displayInvalid = false,
        )
        assertTrue(act3 is QueueResilienceAction.ContinueAfterFailure)

        val act4 = tracker.onTaskSettled(
            outcome = outcome("TaskB", TaskOutcome.RESULT_MISSING),
            userCancelled = false,
            displayInvalid = false,
        )
        assertTrue(act4 is QueueResilienceAction.TripCircuitBreaker)
        assertTrue(tracker.circuitBreakerTripped)
        assertEquals(listOf("PetitClaimFootprints", "TaskA", "TaskB"), tracker.skippedFailedTasks)
        val summary = tracker.formatSkippedSummary()
        assertNotNull(summary)
        assertTrue(summary!!.contains("circuit_breaker_tripped=2/2"))
    }

    @Test
    fun userCancelAndDisplayInvalidNeverBypassed() {
        val tracker = QueueResilienceTracker(
            QueueResilienceConfig(continueOnFailure = true, maxConsecutiveFailures = 3),
        )
        assertEquals(
            QueueResilienceAction.DefaultPolicy,
            tracker.onTaskSettled(outcome("T1", TaskOutcome.FAILED), userCancelled = true, displayInvalid = false),
        )
        assertEquals(
            QueueResilienceAction.DefaultPolicy,
            tracker.onTaskSettled(outcome("T2", TaskOutcome.FAILED), userCancelled = false, displayInvalid = true),
        )
        assertEquals(0, tracker.consecutiveFailures)
    }
}
