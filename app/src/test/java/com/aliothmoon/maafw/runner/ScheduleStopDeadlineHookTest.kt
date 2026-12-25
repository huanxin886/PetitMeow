package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneOffset

@OptIn(ExperimentalCoroutinesApi::class)
class ScheduleStopDeadlineHookTest {

    private val plan = RunPlan(
        projectName = "demo",
        projectVersion = "1",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("官服", listOf("./base")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = emptyList(),
    )

    @Test
    fun `skips manual trigger and schedule without deadline`() = runTest {
        val port = mockk<RunnerPort>(relaxed = true)
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { 1_000L })

        val manual = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, plan, journal = DiscardingRunJournal)
        val noEnd = RunContext(RunTrigger.Schedule("s1"), RunMode.BACKGROUND, plan, journal = DiscardingRunJournal)

        assertTrue(hook.engage(manual) is EngageResult.Skipped)
        assertTrue(hook.engage(noEnd) is EngageResult.Skipped)
    }

    @Test
    fun `stops matching execution at deadline and marks stoppedAtLimit`() = runTest {
        var now = 1_000_000L
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 20_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-1",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-1",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = null,
                    completedTaskCount = 0,
                    totalTaskCount = 0,
                    taskResults = emptyList(),
                ),
            ),
        )
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } returns RunnerCommandResult.Accepted
        }
        val hook = ScheduleStopDeadlineHook(
            runnerPort = port,
            scope = backgroundScope,
            clockMs = { now },
            zoneId = { ZoneOffset.UTC },
            pollIntervalMs = 5_000L,
        )

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 10_000L
        advanceTimeBy(10_000L)
        runCurrent()
        assertFalse(ctx.stoppedAtLimit.get())

        now += 10_000L
        advanceTimeBy(10_000L)
        runCurrent()
        assertTrue(ctx.stoppedAtLimit.get())
        coVerify(exactly = 1) { port.stop() }
        engaged.release(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))
    }

    @Test
    fun `does not stop a different subsequent execution`() = runTest {
        var now = 1_000_000L
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 5_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-1",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-2",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = null,
                    completedTaskCount = 0,
                    totalTaskCount = 0,
                    taskResults = emptyList(),
                ),
            ),
        )
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } returns RunnerCommandResult.Accepted
        }
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { now }, pollIntervalMs = 2_000L)

        hook.engage(ctx)
        now += 6_000L
        advanceTimeBy(6_000L)
        runCurrent()

        assertFalse(ctx.stoppedAtLimit.get())
        coVerify(exactly = 0) { port.stop() }
    }

    @Test
    fun `reverts stoppedAtLimit if stop command is rejected`() = runTest {
        var now = 1_000_000L
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 1_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-1",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-1",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = null,
                    completedTaskCount = 0,
                    totalTaskCount = 0,
                    taskResults = emptyList(),
                ),
            ),
        )
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } returns RunnerCommandResult.Rejected(uiTextFromFramework("busy"))
        }
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { now }, pollIntervalMs = 1_000L)

        hook.engage(ctx)
        now += 2_000L
        advanceTimeBy(2_000L)
        runCurrent()

        assertFalse(ctx.stoppedAtLimit.get())
        coVerify(exactly = 1) { port.stop() }
    }
}
