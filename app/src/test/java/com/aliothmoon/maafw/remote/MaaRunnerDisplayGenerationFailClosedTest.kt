package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.AgentTaskResultWire
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunOutcome
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import com.aliothmoon.maafw.runner.StopOrigin
import com.aliothmoon.maafw.runner.TaskOutcome
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import kotlinx.serialization.encodeToString
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * Regression tests for 05-01:
 * - Strict background display verification remains fail-closed when payload.displayGeneration <= 0L.
 * - Live displayGeneration <= 0L never falls back to stale payload.displayGeneration.
 * - Display generation drift during live world probe or before MaaTaskerPostTask is re-read and blocked via coordinator.
 */
class MaaRunnerDisplayGenerationFailClosedTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer(0x7001L)

    private fun writeReceipt(resultDir: File, receipt: AgentTaskResultWire) {
        val safeExec = receipt.executionId.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val safeInst = receipt.taskInstanceId.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val file = File(resultDir, "${safeExec}__${safeInst}__a${receipt.taskAttempt}.json")
        file.writeText(runPlanWireJson.encodeToString(receipt), Charsets.UTF_8)
    }

    @Test
    fun `strict background mode stays fail-closed when payload displayGeneration is zero`() {
        val resultDir = temp.newFolder("gen-zero")
        val postedEntries = mutableListOf<String>()
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { 5L },
        )
        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-zero-gen",
            displayGeneration = 0L,
            strictDisplayVerification = true,
            tasks = listOf(
                RuntimeTaskPayload(
                    "PetitStartApp",
                    "PetitStartApp",
                    emptyList(),
                    "s1",
                    1,
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    taskCategory = "world_provider",
                ),
            ),
        )

        assertTrue(runner.isStrictDisplayVerification(payload))
        assertFalse(runner.isStrictDisplayVerification(payload.copy(displayMode = DisplayMode.PRIMARY)))

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                1L
            }
        }
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = runner.isStrictDisplayVerification(payload),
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

        assertTrue("Zero tasks should be posted when frozen displayGeneration is 0", postedEntries.isEmpty())
        assertEquals(RunOutcome.COMPLETED_WITH_FAILURES, summary.runOutcome)
        assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes.single().outcome)
        assertEquals(RunErrorCode.DISPLAY_NOT_READY, summary.taskOutcomes.single().errorCode)
        assertEquals(StopOrigin.DISPLAY_INVALID.name, summary.stopOrigin)
    }

    @Test
    fun `live displayGeneration dropping to zero fails closed instead of falling back to stale payload generation`() {
        val resultDir = temp.newFolder("gen-drop-zero")
        val postedEntries = mutableListOf<String>()
        val liveGen = AtomicLong(0L)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { liveGen.get() },
        )
        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-drop-zero",
            displayGeneration = 7L,
            strictDisplayVerification = true,
            tasks = listOf(
                RuntimeTaskPayload(
                    "PetitStartApp",
                    "PetitStartApp",
                    emptyList(),
                    "s1",
                    1,
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    taskCategory = "world_provider",
                ),
            ),
        )
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                1L
            }
        }
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = true,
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

        assertTrue("Dead virtual display (live=0) must block with zero MaaTaskerPostTask", postedEntries.isEmpty())
        assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes.single().outcome)
        assertEquals(RunErrorCode.DISPLAY_NOT_READY, summary.taskOutcomes.single().errorCode)
        assertEquals(StopOrigin.DISPLAY_INVALID.name, summary.stopOrigin)
    }

    @Test
    fun `displayGeneration changing during live world probe is re-read and blocks business task`() {
        val resultDir = temp.newFolder("gen-probe-drift")
        val postedEntries = mutableListOf<String>()
        val liveGen = AtomicLong(3L)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            currentDisplayGeneration = { liveGen.get() },
        )
        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-probe-drift",
            displayGeneration = 3L,
            strictDisplayVerification = true,
            tasks = listOf(
                RuntimeTaskPayload("PetitCoastalFishing", "PetitCoastalFishing", emptyList(), "p1", 1, requiresWorldReady = true),
            ),
        )
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                val entry = secondArg<String>()
                postedEntries += entry
                if (entry == "PetitStartGame") {
                    writeReceipt(
                        resultDir,
                        AgentTaskResultWire(
                            executionId = payload.executionId,
                            taskInstanceId = "${payload.executionId}:world_probe:0",
                            taskAttempt = 1,
                            displayGeneration = 3L,
                            success = true,
                            worldReady = true,
                            hudConfirmed = true,
                        ),
                    )
                }
                1L
            }
            every { MaaTaskerWait(dummyTasker, any()) } answers {
                // Virtual display recreates while the probe is executing.
                liveGen.set(4L)
                MaaStatus.SUCCEEDED
            }
        }
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = 3L,
            strictDisplayGeneration = true,
        )

        val summary = runner.executeTaskQueue(
            lib = lib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = true,
            receiptWaitMs = 20L,
        )

        // Probe ran, then business task was blocked because live displayGeneration drifted 3 -> 4 during probe.
        assertEquals(listOf("PetitStartGame"), postedEntries)
        assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes.single().outcome)
        assertEquals(RunErrorCode.DISPLAY_GENERATION_STALE, summary.taskOutcomes.single().errorCode)
        assertEquals(StopOrigin.DISPLAY_INVALID.name, summary.stopOrigin)
    }

    @Test
    fun `displayGeneration dropping right before MaaTaskerPostTask fails closed via coordinator recheck`() {
        val resultDir = temp.newFolder("gen-prepost-drop")
        val postedEntries = mutableListOf<String>()
        val calls = AtomicInteger(0)
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            // First read (evaluateBeforeDispatch) sees valid gen 5; second read (pre-post recheck) sees dropped gen 0.
            currentDisplayGeneration = { if (calls.incrementAndGet() == 1) 5L else 0L },
        )
        val payload = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = "exec-prepost-drop",
            displayGeneration = 5L,
            strictDisplayVerification = true,
            tasks = listOf(
                RuntimeTaskPayload(
                    "PetitStartApp",
                    "PetitStartApp",
                    emptyList(),
                    "s1",
                    1,
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    taskCategory = "world_provider",
                ),
            ),
        )
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                1L
            }
        }
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = 5L,
            strictDisplayGeneration = true,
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

        assertTrue("Pre-post recheck must block before MaaTaskerPostTask is invoked", postedEntries.isEmpty())
        assertEquals(TaskOutcome.BLOCKED.name, summary.taskOutcomes.single().outcome)
        assertEquals(RunErrorCode.DISPLAY_NOT_READY, summary.taskOutcomes.single().errorCode)
    }
}
