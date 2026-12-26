package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.remote.internal.RunSessionTracker
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.RuntimeTaskPayload
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import kotlinx.serialization.encodeToString
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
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

    @Test
    fun onRunFinishedExecutesBeforeReleasingRunningFlag() {
        val observedRunningInsideCallback = AtomicBoolean(false)
        val observedSessionSeq = AtomicLong(-1L)
        val callbackEntered = CountDownLatch(1)
        val allowCallbackReturn = CountDownLatch(1)
        val finishedLatch = CountDownLatch(1)

        lateinit var runner: MaaRunner
        runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            frameworkLibraryProvider = { null },
            onRunFinishedForSession = { seq ->
                observedSessionSeq.set(seq)
                observedRunningInsideCallback.set(runner.isRunning())
                callbackEntered.countDown()
                assertTrue(allowCallbackReturn.await(3, TimeUnit.SECONDS))
            },
            onRunFinished = {
                finishedLatch.countDown()
            },
        )

        val payloadJson = runPlanWireJson.encodeToString(
            RunPlanPayload(
                resourcePaths = listOf("./resource"),
                screenWidth = 1280,
                screenHeight = 720,
                displayMode = DisplayMode.PRIMARY,
                executionId = "exec-order-1",
                tasks = emptyList(),
            ),
        )

        assertTrue(runner.start(payloadJson, runSessionSeq = 7L))
        assertTrue("onRunFinishedForSession must be invoked", callbackEntered.await(3, TimeUnit.SECONDS))
        // 在旧轮 onRunFinished 尚未完成期间，running 必须仍为 true，物理阻断下一轮 start() 抢跑交错
        assertTrue("runner.isRunning() must remain true while onRunFinished executes", observedRunningInsideCallback.get())
        assertEquals(7L, observedSessionSeq.get())
        assertFalse("new start() must be rejected until old onRunFinished completes", runner.start(payloadJson, runSessionSeq = 8L))

        allowCallbackReturn.countDown()
        assertTrue(finishedLatch.await(3, TimeUnit.SECONDS))
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(3)
        while (runner.isRunning() && System.nanoTime() < deadline) {
            Thread.sleep(5)
        }
        assertFalse("runner.isRunning() must become false after onRunFinished returns", runner.isRunning())
        runner.destroy()
    }

    @Test
    fun runSessionTrackerBlocksStaleFinishAndStaleStopFromDisruptingNewRunWatchers() {
        val tracker = RunSessionTracker()
        val watcherStoppedSeqs = mutableListOf<Long>()
        val abortedTouchSeqs = mutableListOf<Long>()

        fun simulateOnRunnerFinished(seq: Long): Boolean {
            if (!tracker.tryClaimFinish(seq)) return false
            abortedTouchSeqs += seq
            if (tracker.matchesCurrent(seq)) {
                watcherStoppedSeqs += seq
            }
            return true
        }

        fun simulateStopWatchers(seq: Long): Boolean {
            if (!tracker.matchesCurrent(seq)) return false
            watcherStoppedSeqs += seq
            return true
        }

        val seq1 = tracker.beginStart()
        assertEquals(1L, seq1)
        assertTrue(tracker.isSessionActive(seq1))

        // 启动第 2 轮（例如紧邻切换或并发抢入）
        val seq2 = tracker.beginStart()
        assertEquals(2L, seq2)
        assertFalse(tracker.isSessionActive(seq1))
        assertTrue(tracker.isSessionActive(seq2))

        // 旧轮 1 迟到的 onRunnerFinished(1) 与 stopDisplayWatchers(1) 必须被全部拒收，绝不误杀新轮 2 守护与触控
        assertFalse(simulateOnRunnerFinished(seq1))
        assertFalse(simulateStopWatchers(seq1))
        assertTrue(abortedTouchSeqs.isEmpty())
        assertTrue(watcherStoppedSeqs.isEmpty())
        assertTrue(tracker.isSessionActive(seq2))

        // 当前轮 2 正常收尾：立即清除活跃态（让保活降档）并停止本轮守护
        assertTrue(simulateOnRunnerFinished(seq2))
        assertFalse(tracker.isSessionActive())
        assertEquals(listOf(2L), abortedTouchSeqs)
        assertEquals(listOf(2L), watcherStoppedSeqs)

        // 若某轮 runner.start 拒收，rollbackStart 仅清活跃态而不回退单调 seq
        val seq3 = tracker.beginStart()
        assertEquals(3L, seq3)
        tracker.rollbackStart(seq3)
        assertFalse(tracker.isSessionActive())
        assertEquals(3L, tracker.currentSeq())
    }

    @Test
    fun staleStopWithOldSessionSeqDoesNotStopActiveNewRun() {
        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val lib = mockk<MaaFrameworkLibrary>(relaxed = true)
        val postStopCalls = AtomicInteger(0)
        every { lib.MaaTaskerPostStop(dummyTasker) } answers { postStopCalls.incrementAndGet().toLong() }

        val runningField = MaaRunner::class.java.getDeclaredField("running").apply { isAccessible = true }
        val activeSeqField = MaaRunner::class.java.getDeclaredField("activeSessionSeq").apply { isAccessible = true }
        val taskerField = MaaRunner::class.java.getDeclaredField("tasker").apply { isAccessible = true }
        runningField.setBoolean(runner, true)
        activeSeqField.setLong(runner, 2L)
        taskerField.set(runner, dummyTasker)

        // 旧轮 1 的迟到 stop 不能误停当前轮 2
        assertTrue(runner.stopWithLibrary(lib, expectedSessionSeq = 1L))
        assertEquals(0, postStopCalls.get())

        // 归属轮 2 的 stop 正常生效
        assertTrue(runner.stopWithLibrary(lib, expectedSessionSeq = 2L))
        assertEquals(1, postStopCalls.get())
    }
}
