package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import com.aliothmoon.maafw.runner.StopSignalWire
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 08-F 与 MIC-01 回归单测：
 * - [MaaRunner.releaseTouchesSafely] 在 [onReleaseTouches] 返回 `false` 或抛出异常时均必须记录 `cleanupError`；
 * - 主屏 `DisplayMode.PRIMARY` 下向 [onReleaseTouches] 传入 `displayId = 0` 与 `executionId`；
 * - [RemoteServiceImpl] 接线必须直接传递 `::releaseAutomationTouches`，严禁套用 `runCatching` 吞掉异常，
 *   且公开 `cancelTouches()` 保持 `displayId > 0` 安全边界不放宽。
 */
class MaaRunnerTouchCleanupPropagationTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dummyTasker = Pointer(0x7021L)

    private fun twoTaskPayload(executionId: String): RunPlanPayload = RunPlanPayload(
        resourcePaths = listOf("./resource"),
        screenWidth = 1280,
        screenHeight = 720,
        displayMode = DisplayMode.PRIMARY,
        executionId = executionId,
        displayGeneration = 1L,
        strictDisplayVerification = false,
        tasks = listOf(
            RuntimeTaskPayload("Task1", "Entry1", emptyList(), "t1", 1, requiresWorldReady = false),
            RuntimeTaskPayload("Task2", "Entry2", emptyList(), "t2", 1, requiresWorldReady = false),
        ),
    )

    private fun firstFailsSecondSucceedsLib(): MaaFrameworkLibrary = mockk(relaxed = true) {
        var nextId = 0L
        every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers { ++nextId }
        every { MaaTaskerWait(dummyTasker, 1L) } returns MaaStatus.FAILED
        every { MaaTaskerWait(dummyTasker, 2L) } returns MaaStatus.SUCCEEDED
    }

    @Test
    fun `onReleaseTouches 抛异常时 MaaRunner 捕获并写入 coordinator cleanupErrors`() {
        val resultDir = temp.newFolder("cleanup-err-propagates")
        val payload = twoTaskPayload("exec-touch-cleanup-throw")
        val observedCalls = mutableListOf<Pair<String, Int>>()
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { runId, displayId ->
                observedCalls += runId to displayId
                throw IllegalStateException("cancelTouches_inject_boom")
            },
            currentDisplayGeneration = { 1L },
        )
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = false,
        )

        val summary = runner.executeTaskQueue(
            lib = firstFailsSecondSucceedsLib(),
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )

        assertEquals(listOf("exec-touch-cleanup-throw" to 0), observedCalls)
        val secondEvidence = summary.taskOutcomes.last().evidence["cleanupErrors"].orEmpty()
        assertTrue(
            "expected cleanupErrors to record cancelTouches failure, got='$secondEvidence'",
            secondEvidence.contains("touchCleanup: cancelTouches_inject_boom"),
        )
    }

    @Test
    fun `onReleaseTouches 返回 false 时 MaaRunner 必须将其记入 coordinator cleanupErrors`() {
        val resultDir = temp.newFolder("cleanup-err-false")
        val payload = twoTaskPayload("exec-touch-cleanup-false")
        val observedCalls = mutableListOf<Pair<String, Int>>()
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { runId, displayId ->
                observedCalls += runId to displayId
                false
            },
            currentDisplayGeneration = { 1L },
        )
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = false,
        )

        val summary = runner.executeTaskQueue(
            lib = firstFailsSecondSucceedsLib(),
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )

        assertEquals(listOf("exec-touch-cleanup-false" to 0), observedCalls)
        val secondEvidence = summary.taskOutcomes.last().evidence["cleanupErrors"].orEmpty()
        assertTrue(
            "expected cleanupErrors to record false return, got='$secondEvidence'",
            secondEvidence.contains("touchCleanup: returned false (displayId=0)"),
        )
    }

    @Test
    fun `若外层用 runCatching 吞掉异常并返回 true 则 cleanupErrors 丢失（反证接线必须透传）`() {
        val resultDir = temp.newFolder("cleanup-err-swallowed")
        val payload = twoTaskPayload("exec-touch-cleanup-swallow")
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { _, _ ->
                runCatching { throw IllegalStateException("masked_boom") }
                true
            },
            currentDisplayGeneration = { 1L },
        )
        val coordinator = RunDispatchCoordinator(
            executionId = payload.executionId,
            frozenDisplayGeneration = payload.displayGeneration,
            strictDisplayGeneration = false,
        )

        val summary = runner.executeTaskQueue(
            lib = firstFailsSecondSucceedsLib(),
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordinator,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )

        assertNull(summary.taskOutcomes.last().evidence["cleanupErrors"])
    }

    @Test
    fun `RemoteServiceImpl 直接绑定 releaseAutomationTouches 引用给 MaaRunner 且公开 cancelTouches 保持虚拟屏边界`() {
        val src = TestSources.resolve("src/main/java/com/aliothmoon/maafw/remote/RemoteServiceImpl.kt")
            .readText(Charsets.UTF_8)
        assertTrue(
            "RemoteServiceImpl must pass ::releaseAutomationTouches directly to MaaRunner",
            src.contains("onReleaseTouches = ::releaseAutomationTouches"),
        )
        assertFalse(
            "RemoteServiceImpl must not swallow touch cleanup failures via runCatching",
            src.contains("onReleaseTouches = { runCatching { cancelTouches() } }"),
        )
        assertTrue(
            "Public cancelTouches must retain displayId > 0 guard",
            src.contains("override fun cancelTouches(): Boolean") && src.contains("if (displayId <= 0) return false"),
        )
    }

    @Test
    fun `late user stop after stopForFailure must not overwrite stop_signal json`() {
        val resultDir = temp.newFolder("stop-signal-precedence")
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true)
        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val coordinator = RunDispatchCoordinator(
            executionId = "exec-white-lock-1",
            frozenDisplayGeneration = 1L,
            strictDisplayGeneration = true,
        )
        val channel = AgentResultChannel(resultDir)
        runner.attachRunningContextForTest(coordinator, channel, dummyTasker)

        assertTrue(runner.stopForFailureWithLibrary(lib, "FRAME_WHITE_PERSISTENT", "persistent solid white"))
        // 模拟白屏熔断后、C++ 读盘前收到迟到的用户停止调用
        assertTrue(runner.stopWithLibrary(lib))

        val signalFile = File(resultDir, AgentResultChannel.STOP_SIGNAL_FILE)
        assertTrue(signalFile.isFile)
        val parsed = runPlanWireJson.decodeFromString<StopSignalWire>(signalFile.readText(Charsets.UTF_8))
        assertEquals("exec-white-lock-1", parsed.executionId)
        assertEquals("BUSINESS_FAILURE", parsed.stopOrigin)
        assertEquals("FRAME_WHITE_PERSISTENT", parsed.errorCode)

        // 纯用户主动停止（未锁定业务失败）仍正常写入 USER_CANCEL
        val userDir = temp.newFolder("stop-signal-user-only")
        val userRunner = MaaRunner(agentHost = mockk(relaxed = true))
        val userCoord = RunDispatchCoordinator("exec-user-1", 1L, true)
        userRunner.attachRunningContextForTest(userCoord, AgentResultChannel(userDir), dummyTasker)
        assertTrue(userRunner.stopWithLibrary(lib))
        val userSignal = runPlanWireJson.decodeFromString<StopSignalWire>(
            File(userDir, AgentResultChannel.STOP_SIGNAL_FILE).readText(Charsets.UTF_8),
        )
        assertEquals("exec-user-1", userSignal.executionId)
        assertEquals("USER_CANCEL", userSignal.stopOrigin)
        assertEquals("TASK_CANCELLED", userSignal.errorCode)
    }

    @Test
    fun `finally 收尾触控清理返回 false 或抛异常时必须传播进最终 RunSummaryWire`() {
        val resultDir = temp.newFolder("cleanup-err-finally")
        val payload = twoTaskPayload("exec-finally-cleanup")

        // 1. 正常完赛（双任务均成功，executeTaskQueue 期间未触发清理）但 finally 收尾清理返回 false -> 写入末任务 cleanupErrors
        val allSucceedLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 0L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers { ++nextId }
            every { MaaTaskerWait(dummyTasker, any()) } returns MaaStatus.SUCCEEDED
        }
        val falseRunner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { _, _ -> false },
            currentDisplayGeneration = { 1L },
        )
        val coordFalse = RunDispatchCoordinator(payload.executionId, payload.displayGeneration, false)
        val rawSummary = falseRunner.executeTaskQueue(
            lib = allSucceedLib,
            currentTasker = dummyTasker,
            payload = payload,
            coordinator = coordFalse,
            resultChannel = AgentResultChannel(resultDir),
            hasAgents = false,
            receiptWaitMs = 20L,
        )
        assertNull(rawSummary.taskOutcomes.last().evidence["cleanupErrors"])

        val finalizedFalse = falseRunner.finalizeRunCleanupAndSummary(
            payload = payload,
            coordinator = coordFalse,
            summary = rawSummary,
            currentDisplayGen = 1L,
        )
        val falseEvidence = finalizedFalse.taskOutcomes.last().evidence["cleanupErrors"].orEmpty()
        assertTrue(
            "finally false cleanup must propagate into final summary, got='$falseEvidence'",
            falseEvidence.contains("touchCleanup: returned false (displayId=0)"),
        )

        // 2. prepare 失败（无 taskOutcomes）时 finally 抛异常 -> 附入 summary.reason 且保留原失败首因
        val throwRunner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { _, _ -> throw IllegalStateException("finally_touch_boom") },
            currentDisplayGeneration = { 1L },
        )
        val coordPrepare = RunDispatchCoordinator("exec-prepare-fail", 1L, false)
        val prepareFailSummary = coordPrepare.buildRunSummary(
            fatalOutcome = com.aliothmoon.maafw.runner.RunOutcome.PREPARE_FAILED,
            fatalReason = "CAPTURE_NOT_STARTED",
            currentDisplayGeneration = 1L,
        )
        val finalizedThrow = throwRunner.finalizeRunCleanupAndSummary(
            payload = payload,
            coordinator = coordPrepare,
            summary = prepareFailSummary,
            currentDisplayGen = 1L,
        )
        assertTrue(finalizedThrow.reason.contains("CAPTURE_NOT_STARTED"))
        assertTrue(finalizedThrow.reason.contains("touchCleanup: finally_touch_boom"))
    }
}
