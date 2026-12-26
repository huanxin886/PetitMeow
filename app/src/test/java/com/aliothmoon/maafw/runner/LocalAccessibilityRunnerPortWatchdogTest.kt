package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.pm.ApplicationInfo
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.maa.PetitInProcAgentLibrary
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.project.PiInstaller
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.take
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.util.concurrent.atomic.AtomicInteger

/**
 * Regression tests for 03-01:
 * - Per-run RunState isolates terminal CAS, watchdog, pointers, and stop flags across runs.
 * - Watchdog abort commits logical terminal state without destroying native C++ pointers (no Native UAF).
 * - Native lease blocks a concurrent new run while an aborted worker is still unwinding native calls.
 * - Late worker cleanup never touches a newer run's watchdog, gestures, capture session, or terminal CAS.
 */
class LocalAccessibilityRunnerPortWatchdogTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun newPort(
        cancelGesturesCount: AtomicInteger = AtomicInteger(0),
        stopCaptureCount: AtomicInteger = AtomicInteger(0),
    ): LocalAccessibilityRunnerPort {
        val appInfo = ApplicationInfo().apply {
            sourceDir = "/apk"
            nativeLibraryDir = "/lib"
        }
        val context = mockk<Context>(relaxed = true) {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { cacheDir } returns temp.newFolder("cache")
        }
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns temp.newFolder("pi")
        return LocalAccessibilityRunnerPort(
            context = context,
            installer = installer,
            runMode = { RunMode.FOREGROUND },
            debugMode = { false },
            saveOnError = { true },
        ).apply {
            onCancelGestures = { cancelGesturesCount.incrementAndGet() }
            onStopCapture = { stopCaptureCount.incrementAndGet() }
        }
    }

    private fun samplePlan(configId: String = "cfg-1") = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.3.5",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("default", listOf("./resource")),
        runConfigurationId = RunConfigurationId(configId),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList(),
                label = "Coastal",
                taskInstanceId = "inst-1",
                taskAttempt = 1,
            ),
        ),
        agents = emptyList(),
    )

    @Test
    fun `watchdog abort commits terminal state without destroying native handles and holds native lease until worker unwinds`() =
        runBlocking {
            val cancelGesturesCount = AtomicInteger(0)
            val stopCaptureCount = AtomicInteger(0)
            val nativeDestroyCount = AtomicInteger(0)
            val port = newPort(cancelGesturesCount, stopCaptureCount)

            val events = mutableListOf<RunnerEventEnvelope>()
            val ready = CompletableDeferred<Unit>()
            val collector = launch {
                ready.complete(Unit)
                port.events.take(1).toList(events)
            }
            ready.await()

            val runA = port.tryAcquireRun(samplePlan(), "exec-A")
            assertNotNull(runA)
            runA!!
            val watchdogA = Job()
            runA.watchdogJob = watchdogA
            runA.tasker = Pointer(0x1001L)

            // Watchdog aborts unresponsive run A while old worker is still blocked in native.
            assertTrue(port.abortUnresponsive(runA))

            // Logical state returns to Idle, watchdog A is cancelled, activeRun is cleared,
            // and native handles are NOT destroyed by watchdog thread (prevents Native UAF).
            assertEquals(RunnerPhase.Idle, port.state.value.phase)
            assertTrue(port.state.value.latestResult is ExecutionResult.Failed)
            assertTrue(watchdogA.isCancelled)
            assertNull(port.activeRunForTest())
            assertEquals(0, nativeDestroyCount.get())
            assertEquals(1, cancelGesturesCount.get())
            assertEquals(1, stopCaptureCount.get())

            // Native lease is still held by run A until old worker finishes native teardown,
            // preventing run B from concurrently mutating MaaGlobalSetOption / ScreenCaptureSession.
            assertSame(runA, port.nativeLeaseHolderForTest())
            assertNull(port.tryAcquireRun(samplePlan(), "exec-B-while-leased"))

            // Old worker finally wakes up and destroys its own native handles on its thread.
            port.finalizeWorkerRun(
                run = runA,
                finalResult = ExecutionResult.Completed(emptyList()),
                destroyNativeResources = { nativeDestroyCount.incrementAndGet() },
            )

            assertEquals(1, nativeDestroyCount.get())
            assertNull(port.nativeLeaseHolderForTest())
            // Late worker must NOT cancel gestures or stop capture again since runA is no longer active.
            assertEquals(1, cancelGesturesCount.get())
            assertEquals(1, stopCaptureCount.get())

            collector.join()
            assertEquals(1, events.size)
            assertEquals("exec-A", events.single().executionId)
            assertTrue(events.single().event is RunnerEvent.ExecutionFinished)
            assertTrue((events.single().event as RunnerEvent.ExecutionFinished).result is ExecutionResult.Failed)
        }

    @Test
    fun `late finishRun from aborted run A never disrupts active run B watchdog state or terminal CAS`() =
        runBlocking {
            val cancelGesturesCount = AtomicInteger(0)
            val stopCaptureCount = AtomicInteger(0)
            val port = newPort(cancelGesturesCount, stopCaptureCount)

            val runA = port.tryAcquireRun(samplePlan(), "exec-A")!!
            val watchdogA = Job()
            runA.watchdogJob = watchdogA

            assertTrue(port.abortUnresponsive(runA))
            assertEquals(1, cancelGesturesCount.get())
            assertEquals(1, stopCaptureCount.get())

            // Simulate worker A releasing native handles before its late finishRun() executes.
            port.finalizeWorkerRun(runA, ExecutionResult.Completed(emptyList())) {}
            assertNull(port.nativeLeaseHolderForTest())

            // Run B starts cleanly with its own RunState and watchdog.
            val runB = port.tryAcquireRun(samplePlan(), "exec-B")!!
            val watchdogB = Job()
            runB.watchdogJob = watchdogB
            runB.tasker = Pointer(0x2002L)
            runB.stopRequested.set(true)

            // Even if late code from run A invokes finishRun(runA, ...) while run B is active:
            assertFalse(port.finishRun(runA, ExecutionResult.Completed(emptyList()), cancelActivePlatformHandles = true))

            // Run B's watchdog, activeRun, stop flag, gestures, capture, and RunnerState are untouched.
            assertFalse(watchdogB.isCancelled)
            assertSame(runB, port.activeRunForTest())
            assertEquals(RunnerPhase.Preparing, port.state.value.phase)
            assertEquals("exec-B", port.state.value.activeExecution?.executionId)
            assertTrue(runB.stopRequested.get())
            assertEquals(1, cancelGesturesCount.get())
            assertEquals(1, stopCaptureCount.get())

            // Run B finishes normally and transitions cleanly to Idle (no stuck Running state).
            port.finalizeWorkerRun(runB, ExecutionResult.Completed(emptyList())) {}
            assertEquals(RunnerPhase.Idle, port.state.value.phase)
            assertTrue(port.state.value.latestResult is ExecutionResult.Completed)
            assertTrue(watchdogB.isCancelled)
            assertNull(port.activeRunForTest())
            assertNull(port.nativeLeaseHolderForTest())
            assertEquals(2, cancelGesturesCount.get())
            assertEquals(2, stopCaptureCount.get())
        }

    @Test
    fun `watchdog does not abort a run that already entered workerFinalizing`() {
        val port = newPort()
        val run = port.tryAcquireRun(samplePlan(), "exec-normal")!!
        run.workerFinalizing.set(true)
        assertFalse(port.abortUnresponsive(run))
        assertSame(run, port.activeRunForTest())
    }

    @Test
    fun `AR-068 watchdog abortUnresponsive seals worker executeTaskLoop against dispatching remaining tasks`() {
        val port = newPort()
        val twoTaskPlan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.3.7",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("default", listOf("./resource")),
            runConfigurationId = RunConfigurationId("cfg-watchdog-seal"),
            tasks = listOf(
                RuntimeTask(
                    taskName = "PetitStartApp",
                    entry = "PetitStartApp",
                    pipelineOverrides = emptyList(),
                    label = "启动游戏",
                    taskInstanceId = "start-1",
                    taskAttempt = 1,
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    taskCategory = TaskCategory.WORLD_PROVIDER,
                ),
                RuntimeTask(
                    taskName = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    pipelineOverrides = emptyList(),
                    label = "海岸巡海",
                    taskInstanceId = "fish-2",
                    taskAttempt = 1,
                    providesWorldReady = false,
                    requiresWorldReady = true,
                    taskCategory = TaskCategory.BUSINESS,
                ),
            ),
            agents = emptyList(),
        )

        val run = port.tryAcquireRun(twoTaskPlan, "exec-ar068")!!
        val coordinator = RunDispatchCoordinator("exec-ar068", frozenDisplayGeneration = 0L, strictDisplayGeneration = false)
        synchronized(run.lock) {
            run.coordinator = coordinator
        }
        val dummyTasker = Pointer(0x3003L)
        val postedEntries = mutableListOf<String>()
        val postStopCount = AtomicInteger(0)
        val taskResultsOut = mutableListOf<TaskResult>()

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            var nextId = 1L
            every { MaaTaskerPostTask(dummyTasker, any(), any()) } answers {
                postedEntries += secondArg<String>()
                nextId++
            }
            every { MaaTaskerWait(dummyTasker, any()) } answers {
                // 模拟 worker 卡在首个任务期间，看门狗触发 abortUnresponsive 逻辑终结。
                assertTrue(port.abortUnresponsive(run))
                MaaStatus.SUCCEEDED
            }
            every { MaaTaskerPostStop(dummyTasker) } answers {
                postStopCount.incrementAndGet()
                1L
            }
        }

        val channel = AgentResultChannel(temp.newFolder("ar068-results"))
        port.executeTaskLoop(
            lib = lib,
            tasker = dummyTasker,
            plan = twoTaskPlan,
            coordinator = coordinator,
            resultChannel = channel,
            hasAgents = false,
            taskResultsOut = taskResultsOut,
            receiptWaitMs = 20L,
            runState = run,
        )

        // 看门狗逻辑终结后必须封口停止位与循环：绝不再派发第二个任务，且不向终结后会话补发伪造结果。
        assertTrue(run.terminalCommitted.get())
        assertTrue(run.failureStopRequested.get())
        assertEquals(listOf("PetitStartApp"), postedEntries)
        assertTrue(taskResultsOut.isEmpty())
        assertTrue(postStopCount.get() >= 1)
    }

    @Test
    fun `abortUnresponsive wakes stuck worker with requestStop and PostStop and awaits lease drain or stale reclaim`() =
        runBlocking {
            val port = newPort()
            val postStopCalls = AtomicInteger(0)
            val requestStopCalls = AtomicInteger(0)
            val dummyTasker = Pointer(0x4004L)
            val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                every { MaaTaskerPostStop(dummyTasker) } answers {
                    postStopCalls.incrementAndGet().toLong()
                }
            }
            port.libraryProvider = { lib }

            val fakeInProcLib = object : PetitInProcAgentLibrary {
                override fun petit_agent_inproc_register(
                    maaResource: Pointer,
                    workingDir: String,
                    envJson: String?,
                    logCb: PetitInProcAgentLibrary.PetitAgentLogCallback?,
                    userData: Pointer?,
                ): Pointer = Pointer(0x4444L)
                override fun petit_agent_inproc_unregister(handle: Pointer) = Unit
                override fun petit_agent_inproc_request_stop(handle: Pointer) {
                    requestStopCalls.incrementAndGet()
                }
                override fun petit_agent_inproc_reset_stop(handle: Pointer) = Unit
                override fun petit_agent_inproc_update_run_env(handle: Pointer, envJson: String?) = Unit
                override fun petit_agent_inproc_action_count(): Int = 50
                override fun petit_agent_inproc_set_audio_active(active: Int) = Unit
                override fun petit_agent_inproc_feed_audio_pcm16(samples: ShortArray, sampleCount: Int, sampleRateHz: Int) = Unit
                override fun petit_agent_inproc_set_audio_demand_callback(
                    cb: PetitInProcAgentLibrary.PetitAgentAudioDemandCallback?,
                    userData: Pointer?,
                ) = Unit
                override fun petit_agent_inproc_disarm_knock_audio() = Unit
                override fun petit_agent_inproc_is_knock_audio_armed(): Int = 0
            }
            val inProc = PetitInProcAgentSession.register(
                lib = fakeInProcLib,
                resource = Pointer(0x4005L),
                workingDir = "/tmp/pi",
                piEnv = emptyMap(),
                onOutputLine = { _, _ -> },
                audioCaptureFactory = { null },
                runAudioToggleAsync = { it() },
            )!!

            // 场景 1：abortUnresponsive 主动唤醒旧 worker，下一轮等待旧 worker 在有限时间内释放租约后顺利放行
            var nowMs = 1_000L
            port.clockMs = { nowMs }
            port.nativeLeaseDrainTimeoutMs = 1_500L
            port.staleLeaseReclaimTimeoutMs = 5_000L

            val runA = port.tryAcquireRun(samplePlan(), "exec-drain-A")!!
            runA.attachTasker(dummyTasker)
            runA.inProcAgents = listOf(inProc)
            assertTrue(port.abortUnresponsive(runA))
            assertEquals("abortUnresponsive 必须主动发送 inProc requestStop", 1, requestStopCalls.get())
            assertEquals("abortUnresponsive 必须主动发送 MaaTaskerPostStop", 1, postStopCalls.get())
            assertSame(runA, port.nativeLeaseHolderForTest())

            val releaser = launch(Dispatchers.Default) {
                delay(60L)
                port.finalizeWorkerRun(runA, ExecutionResult.Completed(emptyList())) {
                    inProc.close()
                }
            }
            assertTrue(
                "下一轮 start 等待旧 worker 释放租约后应放行而非瞬间拒单",
                port.awaitLingeringNativeLeaseIfNeeded("exec-drain-B"),
            )
            releaser.join()
            assertNull(port.nativeLeaseHolderForTest())

            // 场景 2：旧 worker 彻底卡死不退出 -> 超过 staleLeaseReclaimTimeoutMs 后自动回收陈旧租约，避免永久拒单
            port.nativeLeaseDrainTimeoutMs = 200L
            port.staleLeaseReclaimTimeoutMs = 100L
            val runC = port.tryAcquireRun(samplePlan(), "exec-wedged-C")!!
            assertTrue(port.abortUnresponsive(runC))
            assertSame(runC, port.nativeLeaseHolderForTest())
            nowMs += 150L
            assertTrue(
                "超过陈旧租约回收阈值后必须自动放行下一轮",
                port.awaitLingeringNativeLeaseIfNeeded("exec-recovered-D"),
            )
            assertNull(port.nativeLeaseHolderForTest())
            val runD = port.tryAcquireRun(samplePlan(), "exec-recovered-D")
            assertNotNull(runD)
            port.finalizeWorkerRun(runD!!, ExecutionResult.Completed(emptyList())) {}
        }
}
