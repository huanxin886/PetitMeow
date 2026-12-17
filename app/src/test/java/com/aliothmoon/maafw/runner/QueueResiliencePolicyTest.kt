package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.maa.MaaStatus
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

    @Test
    fun subsequentStartGameSuccessResetsWorldProviderFailedForRecoveryChain() {
        val coordinator = RunDispatchCoordinator(
            executionId = "exec-recovery",
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = true,
        )
        val startFailSpec = DispatchTaskSpec(
            index = 0,
            taskName = "启动游戏",
            entry = "PetitStartApp",
            taskInstanceId = "start-1",
            providesWorldReady = true,
            requiresWorldReady = false,
            taskCategory = TaskCategory.WORLD_PROVIDER,
        )
        val stopSpec = DispatchTaskSpec(
            index = 1,
            taskName = "关闭游戏",
            entry = "PetitStopApp",
            taskInstanceId = "stop-1",
            providesWorldReady = false,
            requiresWorldReady = false,
            taskCategory = TaskCategory.SYSTEM_CLEANUP,
        )
        val startRecoverSpec = DispatchTaskSpec(
            index = 2,
            taskName = "启动游戏",
            entry = "PetitStartApp",
            taskInstanceId = "start-2",
            providesWorldReady = true,
            requiresWorldReady = false,
            taskCategory = TaskCategory.WORLD_PROVIDER,
        )
        val dailySpec = DispatchTaskSpec(
            index = 3,
            taskName = "日常任务",
            entry = "PetitRoutineDaily",
            taskInstanceId = "daily-1",
            providesWorldReady = false,
            requiresWorldReady = true,
            taskCategory = TaskCategory.BUSINESS,
        )

        // 1. 首次进游超时失败 -> worldProviderFailed = true
        val failReceipt = AgentTaskResultWire(
            executionId = "exec-recovery",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            displayGeneration = 1L,
            outcome = TaskOutcome.FAILED.name,
            success = false,
            worldReady = false,
            hudConfirmed = false,
            errorCode = RunErrorCode.WORLD_HUD_TIMEOUT,
        )
        val s1 = coordinator.settleExecutedTask(startFailSpec, MaaStatus.SUCCEEDED, failReceipt, 1L)
        assertEquals(TaskOutcome.FAILED.name, s1.outcome.outcome)
        assertTrue(coordinator.worldProviderFailed)

        // 2. StopGame (SYSTEM_CLEANUP) 不被 worldProviderFailed 阻断
        assertEquals(DispatchDecision.ExecuteTask, coordinator.evaluateBeforeDispatch(stopSpec, 1L))
        coordinator.settleExecutedTask(stopSpec, MaaStatus.SUCCEEDED, null, 1L)

        // 3. 第二次 StartGame 恢复成功 -> 解除 worldProviderFailed 并确认主世界就绪
        assertEquals(DispatchDecision.ExecuteTask, coordinator.evaluateBeforeDispatch(startRecoverSpec, 1L))
        val okReceipt = AgentTaskResultWire(
            executionId = "exec-recovery",
            taskInstanceId = "start-2",
            taskAttempt = 1,
            displayGeneration = 1L,
            outcome = TaskOutcome.SUCCEEDED.name,
            success = true,
            worldReady = true,
            hudConfirmed = true,
        )
        val s3 = coordinator.settleExecutedTask(startRecoverSpec, MaaStatus.SUCCEEDED, okReceipt, 1L)
        assertEquals(TaskOutcome.SUCCEEDED.name, s3.outcome.outcome)
        assertFalse(coordinator.worldProviderFailed)
        assertTrue(coordinator.worldReadyConfirmed)

        // 4. 后续业务任务得以放行，且整轮汇总仍诚实保留先前失败记录
        assertEquals(DispatchDecision.ExecuteTask, coordinator.evaluateBeforeDispatch(dailySpec, 1L))
        coordinator.settleExecutedTask(dailySpec, MaaStatus.SUCCEEDED, null, 1L)

        val summary = coordinator.buildRunSummary(currentDisplayGeneration = 1L)
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(RunErrorCode.WORLD_HUD_TIMEOUT, summary.primaryErrorCode)
    }
}
