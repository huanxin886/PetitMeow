package com.aliothmoon.maafw.remote

import android.content.ComponentCallbacks2
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.PetitInProcAgentSession
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.aliothmoon.maafw.runner.runPlanWireJson
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.AbstractExecutorService
import java.util.concurrent.Callable
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Delayed
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

@Suppress("DEPRECATION")
class MaaRunnerIdleMemoryReaperTest {

    @Test
    fun `classifyRemoteTrimAction always ignores while running and maps tiers accurately while idle`() {
        val allLevels = listOf(
            0,
            4,
            ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE,
            ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW,
            ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL,
            ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN,
            ComponentCallbacks2.TRIM_MEMORY_BACKGROUND,
            ComponentCallbacks2.TRIM_MEMORY_MODERATE,
            ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
        )
        allLevels.forEach { level ->
            assertEquals(
                "running task must never be torn down on level=$level",
                RemoteTrimAction.NONE,
                classifyRemoteTrimAction(level = level, isRunning = true),
            )
        }

        assertEquals(RemoteTrimAction.NONE, classifyRemoteTrimAction(0, isRunning = false))
        assertEquals(RemoteTrimAction.NONE, classifyRemoteTrimAction(4, isRunning = false))
        assertEquals(
            RemoteTrimAction.RELEASE_AGENTS,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_AGENTS,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_AGENTS,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_AGENTS,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_AGENTS,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_MODERATE, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_ALL,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL, isRunning = false),
        )
        assertEquals(
            RemoteTrimAction.RELEASE_ALL,
            classifyRemoteTrimAction(ComponentCallbacks2.TRIM_MEMORY_COMPLETE, isRunning = false),
        )
    }

    @Test
    fun `reaper cancels prior release on new run and blocks stale ABA generation callback`() {
        val fakeScheduler = ManualScheduledExecutor()
        val reaper = MaaRunnerIdleMemoryReaper(idleTtlMs = 90_000L, scheduler = fakeScheduler)
        val firedGens = mutableListOf<Long>()

        val gen1 = reaper.onRunStarted()
        assertEquals(1L, gen1)
        assertTrue(reaper.onRunFinished(gen1) { firedGens += it })
        assertEquals(1, fakeScheduler.tasks.size)
        assertEquals(90_000L, fakeScheduler.tasks[0].delayMs)

        // 新任务在 TTL 到期前启动：必须取消前一次待执行任务并递增代次
        val gen2 = reaper.onRunStarted()
        assertEquals(2L, gen2)
        assertTrue(fakeScheduler.tasks[0].cancelled.get())

        // 模拟 ABA / 竞态：即便旧定时器回调在 cancel 瞬间已经进入线程体，也必须被 generation 门禁丢弃
        fakeScheduler.tasks[0].rawRunnable.run()
        assertTrue("stale gen1 callback must be ignored", firedGens.isEmpty())

        // 过期的 onRunFinished(gen1) 绝不覆盖当前 gen2
        assertFalse(reaper.onRunFinished(gen1) { firedGens += it })
        assertEquals(1, fakeScheduler.tasks.size)

        // gen2 正常结束并到期后，回调触发且只触发一次
        assertTrue(reaper.onRunFinished(gen2) { firedGens += it })
        assertEquals(2, fakeScheduler.tasks.size)
        fakeScheduler.tasks[1].rawRunnable.run()
        assertEquals(listOf(gen2), firedGens)

        reaper.close()
    }

    @Test
    fun `reaper cancelPending suppresses timer and close shuts down owned scheduler with zero leak`() {
        val fakeScheduler = ManualScheduledExecutor()
        val fakeReaper = MaaRunnerIdleMemoryReaper(idleTtlMs = 5_000L, scheduler = fakeScheduler)
        val fired = AtomicInteger(0)

        val gen = fakeReaper.onRunStarted()
        assertTrue(fakeReaper.onRunFinished(gen) { fired.incrementAndGet() })
        fakeReaper.cancelPending()
        assertTrue(fakeScheduler.tasks[0].cancelled.get())
        assertTrue("cancelPending must keep current generation intact", fakeReaper.isCurrentGeneration(gen))

        // 代次敏感取消：旧代次 cancelPendingIfGeneration(oldGen) 绝不得误杀新一轮 newGen 的待执行 TTL 定时器
        val oldGen = fakeReaper.onRunStarted()
        assertTrue(fakeReaper.onRunFinished(oldGen) { fired.incrementAndGet() })
        val newGen = fakeReaper.onRunStarted()
        assertTrue(fakeReaper.onRunFinished(newGen) { fired.incrementAndGet() })
        val newGenTask = fakeScheduler.tasks.last()
        assertFalse(fakeReaper.cancelPendingIfGeneration(oldGen))
        assertFalse("stale cancelPendingIfGeneration(oldGen) must NOT cancel newGen timer", newGenTask.cancelled.get())
        assertTrue(fakeReaper.cancelPendingIfGeneration(newGen))
        assertTrue("matching cancelPendingIfGeneration(newGen) must cancel newGen timer", newGenTask.cancelled.get())

        // 自有守护定时器：close() 必须取消任务并立即关闭 ScheduledExecutorService，杜绝线程泄漏
        val ownedReaper = MaaRunnerIdleMemoryReaper(idleTtlMs = 60_000L)
        val ownedGen = ownedReaper.onRunStarted()
        assertTrue(ownedReaper.onRunFinished(ownedGen) { fired.incrementAndGet() })
        assertFalse(ownedReaper.isClosed)
        assertFalse(ownedReaper.isSchedulerShutdown)

        ownedReaper.close()
        assertTrue(ownedReaper.isClosed)
        assertTrue(ownedReaper.isSchedulerShutdown)
        assertFalse(ownedReaper.isCurrentGeneration(ownedGen))
        assertFalse(ownedReaper.onRunFinished(ownedGen) { fired.incrementAndGet() })
        assertEquals(0, fired.get())
    }

    @Test
    fun `MaaRunner idle TTL releases tasker and agents after run while preserving controller and resource`() {
        val taskerPtr = Pointer(0x4101L)
        val ctrlPtr = Pointer(0x4102L)
        val resPtr = Pointer(0x4103L)
        val events = CopyOnWriteArrayList<String>()
        val agentClosedLatch = CountDownLatch(1)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerRunning(taskerPtr) } returns 0.toByte()
            every { MaaTaskerStopping(taskerPtr) } returns 0.toByte()
            every { MaaTaskerPostStop(taskerPtr) } answers {
                events += "tasker_stop"
                1L
            }
            every { MaaTaskerDestroy(taskerPtr) } answers {
                events += "tasker_destroy"
            }
            every { MaaControllerDestroy(ctrlPtr) } answers { events += "ctrl_destroy" }
            every { MaaResourceDestroy(resPtr) } answers { events += "res_destroy" }
        }
        val inProc = mockk<PetitInProcAgentSession>(relaxed = true) {
            every { close() } answers {
                events += "agent_close"
                agentClosedLatch.countDown()
            }
        }

        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            idleAgentReleaseDelayMs = 40L,
            frameworkLibraryProvider = { lib },
        )
        try {
            seedRunnerHandles(runner, taskerPtr, ctrlPtr, resPtr, inProc)

            val payloadJson = runPlanWireJson.encodeToString(
                RunPlanPayload(
                    resourcePaths = listOf("./resource"),
                    tasks = emptyList(),
                    displayMode = DisplayMode.PRIMARY,
                    screenWidth = 1280,
                    screenHeight = 720,
                ),
            )
            assertTrue(runner.start(payloadJson))

            assertTrue("idle TTL should close agents promptly", agentClosedLatch.await(3, TimeUnit.SECONDS))
            drainWorker(runner)
            // 释放顺序必须是 tasker -> agents，且保留 controller 与 resource
            assertEquals(listOf("tasker_stop", "tasker_destroy", "agent_close"), events.toList())
            assertNull(readField(runner, "tasker"))
            assertTrue((readField(runner, "agents") as List<*>).isEmpty())
            assertTrue((readField(runner, "loadedAgents") as List<*>).isEmpty())
            assertNull(readField(runner, "loadedPiEnv"))
            assertNotNull("controller must survive idle TTL release", readField(runner, "controller"))
            assertNotNull("resource must survive idle TTL release", readField(runner, "resource"))
            verify(exactly = 0) { lib.MaaControllerDestroy(any()) }
            verify(exactly = 0) { lib.MaaResourceDestroy(any()) }
        } finally {
            runner.destroy()
        }
    }

    @Test
    fun `MaaRunner trimMemory ignores running state and applies tiered release when idle`() {
        val taskerPtr = Pointer(0x5101L)
        val ctrlPtr = Pointer(0x5102L)
        val resPtr = Pointer(0x5103L)
        val events = CopyOnWriteArrayList<String>()
        val lightDone = CountDownLatch(1)
        val criticalDone = CountDownLatch(1)

        val lib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerRunning(any()) } returns 0.toByte()
            every { MaaTaskerPostStop(any()) } answers {
                events += "tasker_stop"
                1L
            }
            every { MaaTaskerDestroy(any()) } answers {
                events += "tasker_destroy"
            }
            every { MaaControllerDestroy(ctrlPtr) } answers {
                events += "ctrl_destroy"
            }
            every { MaaResourceDestroy(resPtr) } answers {
                events += "res_destroy"
                criticalDone.countDown()
            }
        }
        val inProc = mockk<PetitInProcAgentSession>(relaxed = true) {
            every { close() } answers {
                events += "agent_close"
                lightDone.countDown()
            }
        }

        val runner = MaaRunner(
            agentHost = mockk(relaxed = true),
            idleAgentReleaseDelayMs = 60_000L,
            frameworkLibraryProvider = { lib },
        )
        try {
            seedRunnerHandles(runner, taskerPtr, ctrlPtr, resPtr, inProc)

            // 1. 运行中收到任意 trimMemory（含 CRITICAL / COMPLETE）绝不拆卸会话
            setField(runner, "running", true)
            runner.trimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL)
            runner.trimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE)
            Thread.sleep(60L)
            assertTrue("trimMemory while running must do nothing", events.isEmpty())
            assertNotNull(readField(runner, "tasker"))
            assertNotNull(readField(runner, "controller"))
            assertNotNull(readField(runner, "resource"))

            // 2. 空闲态收到 LIGHT (UI_HIDDEN=20)：仅释放 tasker + agents，保留 controller + resource
            setField(runner, "running", false)
            runner.trimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN)
            assertTrue("LIGHT trim should release agents", lightDone.await(3, TimeUnit.SECONDS))
            drainWorker(runner)
            assertEquals(listOf("tasker_stop", "tasker_destroy", "agent_close"), events.toList())
            assertNull(readField(runner, "tasker"))
            assertTrue((readField(runner, "agents") as List<*>).isEmpty())
            assertNotNull(readField(runner, "controller"))
            assertNotNull(readField(runner, "resource"))

            // 2b. 空闲态收到 MODERATE (60)：同样仅释放 tasker + agents，保留 controller + resource
            events.clear()
            val modDone = CountDownLatch(1)
            val modInProc = mockk<PetitInProcAgentSession>(relaxed = true) {
                every { close() } answers {
                    events += "agent_close"
                    modDone.countDown()
                }
            }
            seedRunnerHandles(runner, taskerPtr, ctrlPtr, resPtr, modInProc)
            runner.trimMemory(ComponentCallbacks2.TRIM_MEMORY_MODERATE)
            assertTrue("MODERATE trim should release agents", modDone.await(3, TimeUnit.SECONDS))
            drainWorker(runner)
            assertEquals(listOf("tasker_stop", "tasker_destroy", "agent_close"), events.toList())
            assertNotNull(readField(runner, "controller"))
            assertNotNull(readField(runner, "resource"))

            // 3. 空闲态重新挂回句柄后收到 CRITICAL (RUNNING_CRITICAL=15)：按序全量释放 tasker -> agents -> controller -> resource
            events.clear()
            val secondInProc = mockk<PetitInProcAgentSession>(relaxed = true) {
                every { close() } answers { events += "agent_close" }
            }
            seedRunnerHandles(runner, taskerPtr, ctrlPtr, resPtr, secondInProc)
            runner.trimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL)
            assertTrue("CRITICAL trim should release resource too", criticalDone.await(3, TimeUnit.SECONDS))
            drainWorker(runner)
            assertEquals(
                listOf("tasker_stop", "tasker_destroy", "agent_close", "ctrl_destroy", "res_destroy"),
                events.toList(),
            )
            assertNull(readField(runner, "tasker"))
            assertTrue((readField(runner, "agents") as List<*>).isEmpty())
            assertNull(readField(runner, "controller"))
            assertNull(readField(runner, "resource"))
        } finally {
            runner.destroy()
            assertTrue(runner.idleReaper.isClosed)
            assertTrue(runner.idleReaper.isSchedulerShutdown)
        }
    }

    private fun drainWorker(runner: MaaRunner) {
        val worker = readField(runner, "worker") as java.util.concurrent.ExecutorService
        worker.submit {}.get(3, TimeUnit.SECONDS)
    }

    private fun seedRunnerHandles(
        runner: MaaRunner,
        taskerPtr: Pointer,
        ctrlPtr: Pointer,
        resPtr: Pointer,
        inProc: PetitInProcAgentSession,
    ) {
        val activeAgentClass = Class.forName("com.aliothmoon.maafw.remote.MaaRunner\$ActiveAgent")
        val ctor = activeAgentClass.declaredConstructors.first { it.parameterCount == 4 }.apply {
            isAccessible = true
        }
        val activeAgent = ctor.newInstance(null, null, inProc, null)
        setField(runner, "tasker", taskerPtr)
        setField(runner, "controller", ctrlPtr)
        setField(runner, "resource", resPtr)
        setField(runner, "agents", listOf(activeAgent))
        setField(runner, "loadedAgents", listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = emptyList())))
        setField(runner, "loadedPiEnv", mapOf("PETIT_DISPLAY_MODE" to "primary"))
    }

    private fun readField(target: Any, name: String): Any? =
        target.javaClass.getDeclaredField(name).apply { isAccessible = true }.get(target)

    private fun setField(target: Any, name: String, value: Any?) {
        target.javaClass.getDeclaredField(name).apply { isAccessible = true }.set(target, value)
    }

    /** 确定性手动推进调度器：无真实 sleep，精确验证取消与 ABA 代次竞态。 */
    private class ManualScheduledExecutor : AbstractExecutorService(), ScheduledExecutorService {
        data class RecordedTask(
            val delayMs: Long,
            val rawRunnable: Runnable,
            val cancelled: AtomicBoolean = AtomicBoolean(false),
        ) : ScheduledFuture<Unit> {
            override fun cancel(mayInterruptIfRunning: Boolean): Boolean = true.also { cancelled.set(true) }
            override fun isCancelled(): Boolean = cancelled.get()
            override fun isDone(): Boolean = cancelled.get()
            override fun get() = Unit
            override fun get(timeout: Long, unit: TimeUnit) = Unit
            override fun getDelay(unit: TimeUnit): Long = unit.convert(delayMs, TimeUnit.MILLISECONDS)
            override fun compareTo(other: Delayed): Int = delayMs.compareTo(other.getDelay(TimeUnit.MILLISECONDS))
        }

        val tasks = mutableListOf<RecordedTask>()
        private var shutdownFlag = false

        override fun schedule(command: Runnable, delay: Long, unit: TimeUnit): ScheduledFuture<*> =
            RecordedTask(unit.toMillis(delay), command).also { tasks += it }

        override fun <V : Any?> schedule(callable: Callable<V>, delay: Long, unit: TimeUnit): ScheduledFuture<V> =
            throw UnsupportedOperationException()

        override fun scheduleAtFixedRate(c: Runnable, i: Long, p: Long, u: TimeUnit): ScheduledFuture<*> =
            throw UnsupportedOperationException()

        override fun scheduleWithFixedDelay(c: Runnable, i: Long, d: Long, u: TimeUnit): ScheduledFuture<*> =
            throw UnsupportedOperationException()

        override fun shutdown() { shutdownFlag = true }
        override fun shutdownNow(): MutableList<Runnable> = mutableListOf<Runnable>().also { shutdownFlag = true }
        override fun isShutdown(): Boolean = shutdownFlag
        override fun isTerminated(): Boolean = shutdownFlag
        override fun awaitTermination(timeout: Long, unit: TimeUnit): Boolean = shutdownFlag
        override fun execute(command: Runnable) = command.run()
    }
}
