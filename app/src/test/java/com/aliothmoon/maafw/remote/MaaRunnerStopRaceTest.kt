package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import java.util.concurrent.atomic.AtomicInteger
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class MaaRunnerStopRaceTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer(0x7099L)

    @Test
    fun reissuesPostStopWhenStopLandsDuringPostTaskWindow() {
        val resultDir = temp.newFolder("stop-race")
        val postStopCalls = AtomicInteger(0)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { 1L },
        )
        // Simulate active runner lifecycle so stopWithLibrary sets userStopRequested=true
        val runningField = MaaRunner::class.java.getDeclaredField("running").apply { isAccessible = true }
        val taskerField = MaaRunner::class.java.getDeclaredField("tasker").apply { isAccessible = true }
        runningField.setBoolean(runner, true)
        taskerField.set(runner, dummyTasker)

        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.PRIMARY,
            executionId = "exec-stop-race",
            displayGeneration = 1L,
            strictDisplayVerification = false,
            tasks = listOf(
                RuntimeTaskPayload(
                    taskName = "DailyTask",
                    entry = "DailyEntry",
                    pipelineOverrides = emptyList(),
                    taskInstanceId = "t1",
                    taskAttempt = 1,
                    providesWorldReady = false,
                    requiresWorldReady = false,
                ),
            ),
        )

        lateinit var lib: MaaFrameworkLibrary
        lib = mockk(relaxed = true) {
            every { MaaTaskerPostStop(dummyTasker) } answers {
                postStopCalls.incrementAndGet().toLong()
            }
            every { MaaTaskerPostTask(dummyTasker, "DailyEntry", any()) } answers {
                // Stop arrives in the race window right before/during PostTask
                runner.stopWithLibrary(lib)
                101L
            }
            every { MaaTaskerWait(dummyTasker, 101L) } returns MaaStatus.FAILED
            every { MaaTaskerStopping(dummyTasker) } returns 0
        }

        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = false,
        )

        runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )

        // 1st PostStop inside stopWithLibrary, 2nd PostStop re-issued immediately after MaaTaskerPostTask
        assertEquals(2, postStopCalls.get())
    }
}
