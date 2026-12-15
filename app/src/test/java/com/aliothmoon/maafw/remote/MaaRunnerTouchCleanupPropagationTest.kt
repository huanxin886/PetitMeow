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
 * 08-F 前半回归单测：
 * - [MaaRunner.releaseTouchesSafely] 在 [onReleaseTouches] 抛出异常时必须捕获并记录 `cleanupError`；
 * - [RemoteServiceImpl] 接线必须直接传递 `::cancelTouches`，严禁套用 `runCatching` 吞掉异常。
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
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { throw IllegalStateException("cancelTouches_inject_boom") },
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

        val secondEvidence = summary.taskOutcomes.last().evidence["cleanupErrors"].orEmpty()
        assertTrue(
            "expected cleanupErrors to record cancelTouches failure, got='$secondEvidence'",
            secondEvidence.contains("touchCleanup: cancelTouches_inject_boom"),
        )
    }

    @Test
    fun `若外层用 runCatching 吞掉异常则 cleanupErrors 丢失（反证接线必须透传）`() {
        val resultDir = temp.newFolder("cleanup-err-swallowed")
        val payload = twoTaskPayload("exec-touch-cleanup-swallow")
        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            onReleaseTouches = { runCatching { throw IllegalStateException("masked_boom") } },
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
    fun `RemoteServiceImpl 直接绑定 cancelTouches 引用给 MaaRunner 不再包裹 runCatching`() {
        val src = TestSources.resolve("src/main/java/com/aliothmoon/maafw/remote/RemoteServiceImpl.kt")
            .readText(Charsets.UTF_8)
        assertTrue(
            "RemoteServiceImpl must pass ::cancelTouches directly to MaaRunner",
            src.contains("onReleaseTouches = ::cancelTouches"),
        )
        assertFalse(
            "RemoteServiceImpl must not swallow cancelTouches failures via runCatching",
            src.contains("onReleaseTouches = { runCatching { cancelTouches() } }"),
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
}
