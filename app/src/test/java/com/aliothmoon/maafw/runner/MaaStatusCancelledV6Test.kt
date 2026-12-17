package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.IMaaRunnerCallback
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.remote.AgentHost
import com.aliothmoon.maafw.remote.MaaRunner
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/** MaaFramework v6.0.0 MaaStatus_Cancelled(6000) 与 PostTask/PostStop 停机竞态单测。 */
class MaaStatusCancelledV6Test {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer.createConstant(0x5678L)

    @Test
    fun `MaaStatus CANCELLED is 6000 and treated as done`() {
        assertEquals(6000, MaaStatus.CANCELLED)
        assertTrue(MaaStatus.isDone(MaaStatus.CANCELLED))
        assertEquals("CANCELLED", RunDispatchCoordinator.statusText(MaaStatus.CANCELLED))
    }

    @Test
    fun `RunDispatchCoordinator distinguishes user cancel 6000 from real failure and agent self-stop`() {
        val task = DispatchTaskSpec(0, "PetitClaimMail", "PetitClaimMail", "m1", 1)

        // 1) 正常成功
        run {
            val c = RunDispatchCoordinator("exec-ok")
            val s = c.settleExecutedTask(task, MaaStatus.SUCCEEDED, receipt = null)
            assertEquals(TaskOutcome.SUCCEEDED.name, s.outcome.outcome)
            assertTrue(s.outcome.success)
            assertFalse(s.outcome.cancelled)
            assertFalse(s.haltRemainingTasks)
        }

        // 2) 用户主动停止 + 框架返回 CANCELLED(6000) -> CANCELLED，不误报失败
        run {
            val c = RunDispatchCoordinator("exec-cancel")
            c.markUserStopRequested()
            val s = c.settleExecutedTask(task, MaaStatus.CANCELLED, receipt = null)
            assertEquals(TaskOutcome.CANCELLED.name, s.outcome.outcome)
            assertFalse(s.outcome.success)
            assertTrue(s.outcome.cancelled)
            assertEquals(RunErrorCode.TASK_CANCELLED, s.outcome.errorCode)
            assertEquals("CANCELLED", s.outcome.frameworkStatus)
            assertTrue(s.haltRemainingTasks)
            assertEquals(RunOutcome.CANCELLED, c.buildRunSummary().runOutcome)
        }

        // 3) Agent 自己 PostStop 返回 CANCELLED(6000)，但用户未叫停 -> 算失败
        run {
            val c = RunDispatchCoordinator("exec-agent-stop")
            val s = c.settleExecutedTask(task, MaaStatus.CANCELLED, receipt = null)
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertFalse(s.outcome.cancelled)
            assertEquals(RunErrorCode.FRAMEWORK_TASK_FAILED, s.outcome.errorCode)
            assertEquals(StopOrigin.BUSINESS_FAILURE.name, s.outcome.stopOrigin)
            assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, c.buildRunSummary().runOutcome)
        }

        // 4) 真实 FAILED(4000) 即使在用户迟到停止时也不误记为取消
        run {
            val c = RunDispatchCoordinator("exec-real-fail")
            c.markUserStopRequested()
            val s = c.settleExecutedTask(task, MaaStatus.FAILED, receipt = null)
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertFalse(s.outcome.cancelled)
            assertEquals(RunErrorCode.FRAMEWORK_TASK_FAILED, s.outcome.errorCode)
        }
    }

    @Test
    fun `RunDispatchCoordinator settles providesWorldReady task cancelled 6000 in Q3 and Q4b`() {
        val startTask = DispatchTaskSpec(
            index = 0,
            taskName = "启动游戏",
            entry = "PetitStartGame",
            taskInstanceId = "start-1",
            taskAttempt = 1,
            providesWorldReady = true,
        )

        // Q3: 业务回执成功且确认主世界，但外层框架因用户主动停止返回 CANCELLED(6000)
        run {
            val c = RunDispatchCoordinator("exec-world-q3", frozenDisplayGeneration = 1L)
            c.markUserStopRequested()
            val receipt = AgentTaskResultWire(
                executionId = "exec-world-q3",
                taskInstanceId = "start-1",
                taskAttempt = 1,
                action = "PetitStartGame",
                outcome = TaskOutcome.SUCCEEDED.name,
                success = true,
                hudConfirmed = true,
                worldReady = true,
                displayGeneration = 1L,
            )
            val s = c.settleExecutedTask(startTask, MaaStatus.CANCELLED, receipt = receipt)
            assertEquals(TaskOutcome.CANCELLED.name, s.outcome.outcome)
            assertTrue(s.outcome.cancelled)
            assertEquals(RunErrorCode.TASK_CANCELLED, s.outcome.errorCode)
            assertTrue(s.haltRemainingTasks)
            assertEquals(RunOutcome.CANCELLED, c.buildRunSummary().runOutcome)
        }

        // Q4b: 无业务回执 + 用户主动停止 + 框架返回 CANCELLED(6000) -> 取消而非失败
        run {
            val c = RunDispatchCoordinator("exec-world-q4b-cancel", frozenDisplayGeneration = 1L)
            c.markUserStopRequested()
            val s = c.settleExecutedTask(startTask, MaaStatus.CANCELLED, receipt = null)
            assertEquals(TaskOutcome.CANCELLED.name, s.outcome.outcome)
            assertTrue(s.outcome.cancelled)
            assertEquals(RunErrorCode.TASK_CANCELLED, s.outcome.errorCode)
            assertTrue(s.haltRemainingTasks)
            assertEquals(RunOutcome.CANCELLED, c.buildRunSummary().runOutcome)
        }

        // Q4b: 无业务回执 + 用户未停止 + 框架返回 CANCELLED(6000) -> 失败
        run {
            val c = RunDispatchCoordinator("exec-world-q4b-fail", frozenDisplayGeneration = 1L)
            val s = c.settleExecutedTask(startTask, MaaStatus.CANCELLED, receipt = null)
            assertEquals(TaskOutcome.FAILED.name, s.outcome.outcome)
            assertFalse(s.outcome.cancelled)
            assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, c.buildRunSummary().runOutcome)
        }
    }

    @Test
    fun `MaaRunner re-issues PostStop when stop lands between pre-check and PostTask and halts on 6000`() {
        val resultDir = temp.newFolder("race-res")
        val postedEntries = mutableListOf<String>()
        val runner = MaaRunner(
            agentHost = mockk<AgentHost>(relaxed = true),
            currentDisplayGeneration = { 1L },
        )
        val outcomes = mutableListOf<TaskOutcomeWire>()
        runner.setCallback(
            object : IMaaRunnerCallback {
                override fun asBinder() = null
                override fun onEvent(message: String?, detailsJson: String?) = Unit
                override fun onTaskStarted(taskName: String?, index: Int, total: Int) = Unit
                override fun onTaskFinished(taskName: String?, success: Boolean, message: String?, cancelled: Boolean) = Unit
                override fun onFinished(outcome: Int, reason: String?) = Unit
                override fun onAgentOutput(line: String?, fromStderr: Boolean) = Unit
                override fun onAgentConnected(index: Int, total: Int, exec: String?) = Unit
                override fun onAgentExited(index: Int, exec: String?, exitCode: Int, crashReport: String?) = Unit
                override fun onTaskOutcomeJson(executionId: String?, outcomeJson: String?) {
                    if (!outcomeJson.isNullOrBlank()) {
                        outcomes += runPlanWireJson.decodeFromString<TaskOutcomeWire>(outcomeJson)
                    }
                }
                override fun onRunSummaryJson(executionId: String?, summaryJson: String?) = Unit
            },
        )

        val coordinator = RunDispatchCoordinator("exec-race-v6", frozenDisplayGeneration = 1L)
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                // 模拟用户在前置检查通过后、PostTask 返回前按下停止
                coordinator.markUserStopRequested()
                42L
            }
            every { MaaTaskerWait(dummyTasker, 42L) } returns MaaStatus.CANCELLED
            every { MaaTaskerStopping(dummyTasker) } returns 0.toByte()
        }

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-race-v6",
            displayGeneration = 1L,
            tasks = listOf(
                RuntimeTaskPayload("TaskA", "TaskA", emptyList(), "t1", 1),
                RuntimeTaskPayload("TaskB", "TaskB", emptyList(), "t2", 1),
            ),
        )

        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )

        verify(atLeast = 1) { lib.MaaTaskerPostStop(dummyTasker) }
        assertEquals(listOf("TaskA"), postedEntries)
        assertEquals(1, outcomes.size)
        assertEquals(TaskOutcome.CANCELLED.name, outcomes[0].outcome)
        assertTrue(outcomes[0].cancelled)
        assertEquals(RunOutcome.CANCELLED, summary.runOutcome)
    }
}
