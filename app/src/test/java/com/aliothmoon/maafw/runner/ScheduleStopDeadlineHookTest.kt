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
import io.mockk.slot
import java.time.ZoneOffset
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class ScheduleStopDeadlineHookTest {

    private fun sampleTask(
        name: String,
        entry: String = name,
        instanceId: String = "inst-$name",
        category: TaskCategory = TaskCategory.BUSINESS,
    ) = RuntimeTask(
        taskName = name,
        entry = entry,
        pipelineOverrides = emptyList(),
        label = name,
        taskInstanceId = instanceId,
        taskCategory = category,
    )

    private fun samplePlan(tasks: List<RuntimeTask> = emptyList()) = RunPlan(
        projectName = "demo",
        projectVersion = "1",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("official", listOf("./base")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = tasks,
        continueOnFailure = true,
        autoRelaunchEnabled = true,
        autoRelaunchOnUnexpectedTaskFailure = true,
    )

    @Test
    fun `skips manual trigger and schedule without deadline`() = runTest {
        val port = mockk<RunnerPort>(relaxed = true)
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { 1_000L })

        val manual = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)
        val noEnd = RunContext(RunTrigger.Schedule("s1"), RunMode.BACKGROUND, samplePlan(), journal = DiscardingRunJournal)

        assertTrue(hook.engage(manual) is EngageResult.Skipped)
        assertTrue(hook.engage(noEnd) is EngageResult.Skipped)
    }

    @Test
    fun `stops matching execution at deadline and marks stoppedAtLimit when no trailing stop app`() = runTest {
        var now = 1_000_000L
        val plan = samplePlan(listOf(sampleTask("PetitFixedFishing")))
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
                    currentTaskName = "PetitFixedFishing",
                    completedTaskCount = 0,
                    totalTaskCount = 1,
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
        coVerify(exactly = 0) { port.start(any(), any()) }

        state.value = RunnerState(
            phase = RunnerPhase.Idle,
            latestResult = ExecutionResult.Cancelled(emptyList()),
        )
        engaged.release(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))
        coVerify(exactly = 0) { port.start(any(), any()) }
    }

    @Test
    fun `does not stop a different subsequent execution`() = runTest {
        var now = 1_000_000L
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 5_000L)),
            runMode = RunMode.BACKGROUND,
            plan = samplePlan(),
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
    fun `reverts stoppedAtLimit and disarms tail close if stop command is rejected`() = runTest {
        var now = 1_000_000L
        val plan = samplePlan(
            listOf(
                sampleTask("PetitFixedFishing"),
                sampleTask("PetitStopApp", category = TaskCategory.SYSTEM_CLEANUP),
            ),
        )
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
                    currentTaskName = "PetitFixedFishing",
                    completedTaskCount = 0,
                    totalTaskCount = 2,
                    taskResults = emptyList(),
                ),
            ),
        )
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } returns RunnerCommandResult.Rejected(uiTextFromFramework("busy"))
        }
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { now }, pollIntervalMs = 1_000L)

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 2_000L
        advanceTimeBy(2_000L)
        runCurrent()

        assertFalse(ctx.stoppedAtLimit.get())
        coVerify(exactly = 1) { port.stop() }

        state.value = RunnerState(phase = RunnerPhase.Idle, latestResult = ExecutionResult.Cancelled(emptyList()))
        engaged.release(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))
        coVerify(exactly = 0) { port.start(any(), any()) }
    }

    @Test
    fun `splits trailing PetitStopApp cleanly while preserving mid-queue stop tasks in body`() {
        val midStop = sampleTask("PetitStopApp", instanceId = "inst-mid-stop", category = TaskCategory.SYSTEM_CLEANUP)
        val fishing = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val tailStop = sampleTask("PetitStopApp", instanceId = "inst-tail-stop", category = TaskCategory.SYSTEM_CLEANUP)

        val plan = samplePlan(listOf(midStop, fishing, tailStop))
        val split = ScheduleTailClosePlan.split(plan)

        assertEquals(listOf(midStop, fishing), split.bodyTasks)
        assertEquals(listOf(tailStop), split.trailingCloseTasks)
        assertTrue(split.hasBody)
        assertTrue(split.hasTrailingClose)

        val cleanupPlan = ScheduleTailClosePlan.buildCleanupPlan(plan, split)
        assertNotNull(cleanupPlan)
        assertEquals(listOf(tailStop), cleanupPlan!!.tasks)
        assertFalse(cleanupPlan.continueOnFailure)
        assertFalse(cleanupPlan.autoRelaunchEnabled)
        assertFalse(cleanupPlan.autoRelaunchOnUnexpectedTaskFailure)

        val noTailSplit = ScheduleTailClosePlan.split(samplePlan(listOf(fishing)))
        assertFalse(noTailSplit.hasTrailingClose)
        assertNull(ScheduleTailClosePlan.buildCleanupPlan(samplePlan(listOf(fishing)), noTailSplit))
    }

    @Test
    fun `executes trailing PetitStopApp atomically after stopping body at deadline`() = runTest {
        var now = 2_000_000L
        val startTask = sampleTask("PetitStartApp", instanceId = "inst-start", category = TaskCategory.WORLD_PROVIDER)
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val plan = samplePlan(listOf(startTask, fishTask, closeTask))
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 5_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-tail-1",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-tail-1",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = "PetitFixedFishing",
                    currentTaskInstanceId = "inst-fish",
                    completedTaskCount = 1,
                    totalTaskCount = 3,
                    taskResults = listOf(TaskResult("PetitStartApp", true, taskInstanceId = "inst-start")),
                ),
            ),
        )
        val capturedPlan = slot<RunPlan>()
        val capturedExecId = slot<String>()
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } answers {
                state.value = RunnerState(
                    phase = RunnerPhase.Idle,
                    activeExecution = null,
                    latestResult = ExecutionResult.Cancelled(
                        listOf(
                            TaskResult("PetitStartApp", true, taskInstanceId = "inst-start"),
                            TaskResult("PetitFixedFishing", false, taskInstanceId = "inst-fish", outcome = TaskOutcome.CANCELLED),
                        ),
                    ),
                )
                RunnerCommandResult.Accepted
            }
            coEvery { start(capture(capturedPlan), capture(capturedExecId)) } answers {
                val execId = capturedExecId.captured
                state.value = RunnerState(
                    phase = RunnerPhase.Running,
                    activeExecution = ActiveExecution(
                        executionId = execId,
                        runConfigurationId = RunConfigurationId("c1"),
                        currentTaskName = "PetitStopApp",
                        currentTaskInstanceId = "inst-close",
                        completedTaskCount = 0,
                        totalTaskCount = 1,
                        taskResults = emptyList(),
                    ),
                )
                backgroundScope.launch {
                    delay(200L)
                    state.value = RunnerState(
                        phase = RunnerPhase.Idle,
                        activeExecution = null,
                        latestResult = ExecutionResult.Completed(
                            listOf(TaskResult("PetitStopApp", true, taskInstanceId = "inst-close")),
                        ),
                    )
                }
                RunnerCommandResult.Accepted
            }
        }
        val hook = ScheduleStopDeadlineHook(
            runnerPort = port,
            scope = backgroundScope,
            clockMs = { now },
            zoneId = { ZoneOffset.UTC },
            pollIntervalMs = 1_000L,
            cleanupTimeoutMs = 4_000L,
        )

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 5_000L
        advanceTimeBy(5_000L)
        runCurrent()

        assertTrue(ctx.stoppedAtLimit.get())
        coVerify(exactly = 1) { port.stop() }
        // 模拟 RunLauncher.finalize 按逆序调用 release（先于 CloseTargetAppHook/AutoSleepHook/CollapseAfterRunHook）
        val releaseJob = launch {
            engaged.release(RunEndReason.Ran(state.value.latestResult!!))
        }
        advanceTimeBy(500L)
        runCurrent()
        releaseJob.join()

        coVerify(exactly = 1) { port.start(any(), any()) }
        assertEquals(listOf(closeTask), capturedPlan.captured.tasks)
        assertEquals(ScheduleTailClosePlan.cleanupExecutionId("exec-tail-1"), capturedExecId.captured)
        assertFalse(capturedPlan.captured.autoRelaunchEnabled)
        assertTrue(state.value.latestResult is ExecutionResult.Completed)
    }

    @Test
    fun `does not interrupt running trailing PetitStopApp when deadline arrives during cleanup`() = runTest {
        var now = 3_000_000L
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val plan = samplePlan(listOf(fishTask, closeTask))
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 2_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-in-cleanup",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-in-cleanup",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = "PetitStopApp",
                    currentTaskInstanceId = "inst-close",
                    completedTaskCount = 1,
                    totalTaskCount = 2,
                    taskResults = listOf(TaskResult("PetitFixedFishing", true, taskInstanceId = "inst-fish")),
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
            pollIntervalMs = 1_000L,
        )

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 3_000L
        advanceTimeBy(3_000L)
        runCurrent()

        assertFalse(ctx.stoppedAtLimit.get())
        coVerify(exactly = 0) { port.stop() }
        coVerify(exactly = 0) { port.start(any(), any()) }
        engaged.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        coVerify(exactly = 0) { port.start(any(), any()) }
    }

    @Test
    fun `manual hard stop overrides scheduled deadline and suppresses tail close`() = runTest {
        var now = 4_000_000L
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val plan = samplePlan(listOf(fishTask, closeTask))
        val signals = RunSignals().apply { requestCancel() }
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 1_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            signals = signals,
            journal = DiscardingRunJournal,
            executionId = "exec-manual-cancel",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-manual-cancel",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = "PetitFixedFishing",
                    currentTaskInstanceId = "inst-fish",
                    completedTaskCount = 0,
                    totalTaskCount = 2,
                    taskResults = emptyList(),
                    stopOrigin = StopOrigin.USER_CANCEL,
                ),
            ),
        )
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } returns RunnerCommandResult.Accepted
        }
        val hook = ScheduleStopDeadlineHook(port, backgroundScope, clockMs = { now }, pollIntervalMs = 500L)

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 2_000L
        advanceTimeBy(2_000L)
        runCurrent()

        assertFalse(ctx.stoppedAtLimit.get())
        coVerify(exactly = 0) { port.stop() }
        engaged.release(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))
        coVerify(exactly = 0) { port.start(any(), any()) }
    }

    @Test
    fun `skips duplicate tail close if trailing PetitStopApp already completed before release`() {
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val split = ScheduleTailClosePlan.split(samplePlan(listOf(fishTask, closeTask)))

        val alreadyDone = listOf(
            TaskResult("PetitFixedFishing", true, taskInstanceId = "inst-fish", outcome = TaskOutcome.SUCCEEDED),
            TaskResult("PetitStopApp", true, taskInstanceId = "inst-close", outcome = TaskOutcome.SUCCEEDED),
        )
        assertTrue(ScheduleTailClosePlan.didTrailingCloseAlreadyRun(split, alreadyDone))

        val cancelledTail = listOf(
            TaskResult("PetitFixedFishing", false, taskInstanceId = "inst-fish", outcome = TaskOutcome.CANCELLED),
            TaskResult("PetitStopApp", false, taskInstanceId = "inst-close", outcome = TaskOutcome.CANCELLED),
        )
        assertFalse(ScheduleTailClosePlan.didTrailingCloseAlreadyRun(split, cancelledTail))
    }

    @Test
    fun `stops remote cleanup execution inside NonCancellable when release is externally cancelled`() = runTest {
        var now = 5_000_000L
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val plan = samplePlan(listOf(fishTask, closeTask))
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 2_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-cancel-cleanup",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-cancel-cleanup",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = "PetitFixedFishing",
                    currentTaskInstanceId = "inst-fish",
                    completedTaskCount = 0,
                    totalTaskCount = 2,
                    taskResults = emptyList(),
                ),
            ),
        )
        val cleanupExecId = ScheduleTailClosePlan.cleanupExecutionId("exec-cancel-cleanup")
        var stopCalls = 0
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } answers {
                stopCalls += 1
                state.value = RunnerState(
                    phase = RunnerPhase.Idle,
                    activeExecution = null,
                    latestResult = ExecutionResult.Cancelled(emptyList()),
                )
                RunnerCommandResult.Accepted
            }
            coEvery { start(any(), any()) } answers {
                state.value = RunnerState(
                    phase = RunnerPhase.Running,
                    activeExecution = ActiveExecution(
                        executionId = cleanupExecId,
                        runConfigurationId = RunConfigurationId("c1"),
                        currentTaskName = "PetitStopApp",
                        currentTaskInstanceId = "inst-close",
                        completedTaskCount = 0,
                        totalTaskCount = 1,
                        taskResults = emptyList(),
                    ),
                )
                RunnerCommandResult.Accepted
            }
        }
        val hook = ScheduleStopDeadlineHook(
            runnerPort = port,
            scope = backgroundScope,
            clockMs = { now },
            pollIntervalMs = 1_000L,
        )

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 2_000L
        advanceTimeBy(2_000L)
        runCurrent()
        assertEquals(1, stopCalls) // 正文到点停机

        var caughtCancellation = false
        val releaseJob = launch {
            try {
                engaged.release(RunEndReason.Ran(state.value.latestResult!!))
            } catch (ce: CancellationException) {
                caughtCancellation = true
                throw ce
            }
        }
        advanceTimeBy(500L)
        runCurrent()
        assertEquals(cleanupExecId, state.value.activeExecution?.executionId)

        // 模拟外层 RunLauncher 强取消 release 协程：必须先在 NonCancellable 中止远端 cleanupExecId 再重抛取消
        releaseJob.cancel()
        runCurrent()
        releaseJob.join()

        assertTrue(caughtCancellation)
        assertEquals(2, stopCalls)
        assertNull(state.value.activeExecution)
    }

    @Test
    fun `shrinks cleanup timeout dynamically within 8_5s total release budget and stops timed-out cleanup`() = runTest {
        var now = 6_000_000L
        var monoMs = 10_000L
        val fishTask = sampleTask("PetitFixedFishing", instanceId = "inst-fish")
        val closeTask = sampleTask("PetitStopApp", instanceId = "inst-close", category = TaskCategory.SYSTEM_CLEANUP)
        val plan = samplePlan(listOf(fishTask, closeTask))
        val ctx = RunContext(
            trigger = RunTrigger.Schedule("s1", ScheduleRunOptions(scheduledStopAtEpochMs = now + 1_000L)),
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = "exec-budget",
        )
        val state = MutableStateFlow(
            RunnerState(
                phase = RunnerPhase.Running,
                activeExecution = ActiveExecution(
                    executionId = "exec-budget",
                    runConfigurationId = RunConfigurationId("c1"),
                    currentTaskName = "PetitFixedFishing",
                    currentTaskInstanceId = "inst-fish",
                    completedTaskCount = 0,
                    totalTaskCount = 2,
                    taskResults = emptyList(),
                ),
            ),
        )
        val cleanupExecId = ScheduleTailClosePlan.cleanupExecutionId("exec-budget")
        var stopCalls = 0
        val port = mockk<RunnerPort> {
            every { this@mockk.state } returns state
            coEvery { stop() } answers {
                stopCalls += 1
                state.value = RunnerState(
                    phase = RunnerPhase.Idle,
                    activeExecution = null,
                    latestResult = ExecutionResult.Cancelled(emptyList()),
                )
                RunnerCommandResult.Accepted
            }
            coEvery { start(any(), any()) } answers {
                // 模拟正文等待与启动已耗去 6_000ms -> 剩余清理预算应被压到 8_500 - 6_000 = 2_500ms
                monoMs += 6_000L
                state.value = RunnerState(
                    phase = RunnerPhase.Running,
                    activeExecution = ActiveExecution(
                        executionId = cleanupExecId,
                        runConfigurationId = RunConfigurationId("c1"),
                        currentTaskName = "PetitStopApp",
                        currentTaskInstanceId = "inst-close",
                        completedTaskCount = 0,
                        totalTaskCount = 1,
                        taskResults = emptyList(),
                    ),
                )
                RunnerCommandResult.Accepted
            }
        }
        val hook = ScheduleStopDeadlineHook(
            runnerPort = port,
            scope = backgroundScope,
            clockMs = { now },
            pollIntervalMs = 1_000L,
            monotonicClockMs = { monoMs },
        )

        val engaged = hook.engage(ctx) as EngageResult.Engaged
        now += 1_000L
        advanceTimeBy(1_000L)
        runCurrent()
        assertEquals(1, stopCalls)

        val releaseJob = launch {
            engaged.release(RunEndReason.Ran(state.value.latestResult!!))
        }
        // 推进 2_400ms 时不应超时（剩余 2_500ms）
        advanceTimeBy(2_400L)
        runCurrent()
        assertEquals(1, stopCalls)

        // 再推进 200ms 越过 2_500ms 动态预算 -> 自动触发 stop()，远早于外层 10s RELEASE_TIMEOUT_MS
        advanceTimeBy(200L)
        runCurrent()
        releaseJob.join()
        assertEquals(2, stopCalls)
        assertNull(state.value.activeExecution)
    }
}
