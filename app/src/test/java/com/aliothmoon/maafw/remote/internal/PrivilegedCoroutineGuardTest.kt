package com.aliothmoon.maafw.remote.internal

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

@OptIn(ExperimentalCoroutinesApi::class)
class PrivilegedCoroutineGuardTest {

    @get:Rule
    val temp = TemporaryFolder()

    private var savedDefaultHandler: Thread.UncaughtExceptionHandler? = null

    @Before
    fun setUp() {
        savedDefaultHandler = Thread.getDefaultUncaughtExceptionHandler()
        PrivilegedCoroutineGuard.resetForTest()
    }

    @After
    fun tearDown() {
        PrivilegedCoroutineGuard.resetForTest()
        Thread.setDefaultUncaughtExceptionHandler(savedDefaultHandler)
    }

    @Test
    fun `createGuardedScope catches RuntimeException without invoking default handler and writes redacted forensics`() =
        runTest {
            val logDir = temp.newFolder("priv_log_coro")
            PrivilegedCoroutineGuard.setLogDirProvider { logDir.absolutePath }

            val defaultHandlerCalls = AtomicInteger(0)
            Thread.setDefaultUncaughtExceptionHandler { _, _ ->
                defaultHandlerCalls.incrementAndGet()
            }

            val failureRef = AtomicReference<Throwable?>(null)
            val dispatcher = StandardTestDispatcher(testScheduler)
            val scope = PrivilegedCoroutineGuard.createGuardedScope(
                tag = "AppWatchdog",
                dispatcher = dispatcher,
                onFailure = { failureRef.set(it) },
            )

            scope.launch {
                throw RuntimeException("probe failed UID: 12345678 token=secret_abc_999")
            }
            advanceUntilIdle()

            assertEquals("Non-fatal coroutine exception must not reach default handler", 0, defaultHandlerCalls.get())
            assertNotNull("onFailure callback should receive the exception", failureRef.get())
            assertTrue(failureRef.get() is RuntimeException)

            val deathDir = File(logDir, "privileged_death")
            val files = deathDir.listFiles { f ->
                f.isFile && f.name.startsWith("death_coroutine_") && f.name.endsWith(".txt")
            }.orEmpty()
            assertEquals("Expected one coroutine forensics file", 1, files.size)

            val content = files.single().readText(Charsets.UTF_8)
            assertTrue(content.contains("Tag      : AppWatchdog"))
            assertTrue(content.contains("java.lang.RuntimeException"))
            assertFalse("UID must be redacted in forensics: $content", content.contains("12345678"))
            assertFalse("Secret token must be redacted in forensics: $content", content.contains("secret_abc_999"))
            assertTrue("Expected UID redaction marker: $content", content.contains("[REDACTED_UID]"))
            assertTrue("Expected secret redaction marker: $content", content.contains("[REDACTED_SECRET]"))
        }

    @Test
    fun `CancellationException cancels cleanly without forensics or onFailure`() = runTest {
        val logDir = temp.newFolder("priv_log_cancel")
        PrivilegedCoroutineGuard.setLogDirProvider { logDir.absolutePath }

        val defaultHandlerCalls = AtomicInteger(0)
        Thread.setDefaultUncaughtExceptionHandler { _, _ ->
            defaultHandlerCalls.incrementAndGet()
        }

        val onFailureCalls = AtomicInteger(0)
        val dispatcher = StandardTestDispatcher(testScheduler)
        val scope = PrivilegedCoroutineGuard.createGuardedScope(
            tag = "StaleFrameGuard",
            dispatcher = dispatcher,
            onFailure = { onFailureCalls.incrementAndGet() },
        )

        val job = scope.launch {
            throw CancellationException("normal stop")
        }
        advanceUntilIdle()

        assertTrue(job.isCancelled)
        assertEquals(0, onFailureCalls.get())
        assertEquals(0, defaultHandlerCalls.get())

        // runGuardedStep 与 runGuardedSuspendStep 必须原样透传 CancellationException
        var caughtSync = false
        try {
            PrivilegedCoroutineGuard.runGuardedStep("SyncCancel") {
                throw CancellationException("sync cancel")
            }
            fail("Expected CancellationException to propagate from runGuardedStep")
        } catch (_: CancellationException) {
            caughtSync = true
        }
        assertTrue(caughtSync)

        var caughtSuspend = false
        try {
            PrivilegedCoroutineGuard.runGuardedSuspendStep("SuspendCancel") {
                throw CancellationException("suspend cancel")
            }
            fail("Expected CancellationException to propagate from runGuardedSuspendStep")
        } catch (_: CancellationException) {
            caughtSuspend = true
        }
        assertTrue(caughtSuspend)

        val deathDir = File(logDir, "privileged_death")
        val files = deathDir.listFiles().orEmpty()
        assertTrue("Cancellation must never emit forensics files", files.isEmpty())
    }

    @Test
    fun `runGuardedStep isolates IllegalStateException so polling loop keeps running and rate limits duplicates`() {
        val logDir = temp.newFolder("priv_log_step")
        PrivilegedCoroutineGuard.setLogDirProvider { logDir.absolutePath }

        var fakeClock = 1_700_000_000_000L
        PrivilegedCoroutineGuard.clockMs = { fakeClock }

        val results = mutableListOf<Boolean>()
        var ticks = 0
        for (i in 0 until 4) {
            val ok = PrivilegedCoroutineGuard.runGuardedStep("AppWatchdog.tick") {
                ticks++
                if (i == 0 || i == 1) {
                    throw IllegalStateException("transient binder glitch #$i")
                }
            }
            results += ok
            fakeClock += 1_000L
        }

        assertEquals(4, ticks)
        assertEquals(listOf(false, false, true, true), results)

        val deathDir = File(logDir, "privileged_death")
        val initialFiles = deathDir.listFiles { f -> f.name.startsWith("death_coroutine_") }.orEmpty()
        assertEquals("Duplicate exception within cooldown must be rate-limited to 1 file", 1, initialFiles.size)

        // 超过冷却期后再次异常允许落盘第二份
        fakeClock += 10_000L
        assertFalse(
            PrivilegedCoroutineGuard.runGuardedStep("AppWatchdog.tick") {
                throw IllegalStateException("later glitch")
            },
        )
        val afterCooldown = deathDir.listFiles { f -> f.name.startsWith("death_coroutine_") }.orEmpty()
        assertEquals(2, afterCooldown.size)
    }

    @Test
    fun `installProcessUncaughtExceptionHandler isolates non-main worker exceptions and forwards main or fatal errors after forensics`() {
        val logDir = temp.newFolder("priv_log_proc")
        val mainMarkerThread = Thread("fake-main-looper")
        val forwarded = mutableListOf<Pair<String, Throwable>>()
        val previousHandler = Thread.UncaughtExceptionHandler { thread, throwable ->
            forwarded += thread.name to throwable
        }
        Thread.setDefaultUncaughtExceptionHandler(previousHandler)

        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { it === mainMarkerThread },
        )
        // 幂等重复安装不得覆盖 previousHandler 或引入自环
        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { it === mainMarkerThread },
        )

        val installed = Thread.getDefaultUncaughtExceptionHandler()
        assertNotNull(installed)

        // 1. 非主线程非致命异常：隔离不转发 previousHandler，并写脱敏 death_thread_*.txt
        val workerLatch = CountDownLatch(1)
        val worker = Thread({
            try {
                throw RuntimeException("worker boom uid=99887766")
            } finally {
                workerLatch.countDown()
            }
        }, "game-fps-sampler")
        worker.start()
        worker.join(3_000L)
        assertTrue(workerLatch.await(3, TimeUnit.SECONDS))
        assertTrue("Non-main non-fatal exception must NOT forward to previousHandler", forwarded.isEmpty())

        val deathDir = File(logDir, "privileged_death")
        val threadFiles = deathDir.listFiles { f ->
            f.isFile && f.name.startsWith("death_thread_") && f.name.endsWith(".txt")
        }.orEmpty()
        assertEquals(1, threadFiles.size)
        val threadReport = threadFiles.single().readText(Charsets.UTF_8)
        assertFalse("Worker forensics must redact UID", threadReport.contains("99887766"))
        assertTrue(threadReport.contains("[REDACTED_UID]"))

        // 2. 主线程异常：先写 death_fatal_*.txt，再转发 previousHandler
        val mainErr = IllegalStateException("main looper failure")
        installed!!.uncaughtException(mainMarkerThread, mainErr)
        assertEquals(1, forwarded.size)
        assertEquals("fake-main-looper", forwarded[0].first)
        assertEquals(mainErr, forwarded[0].second)

        // 3. 后台线程抛出 OutOfMemoryError（致命错误）：先写 death_fatal_*.txt，再转发 previousHandler
        val oom = OutOfMemoryError("simulated heap exhaustion")
        installed.uncaughtException(Thread("bg-worker"), oom)
        assertEquals(2, forwarded.size)
        assertEquals("bg-worker", forwarded[1].first)
        assertEquals(oom, forwarded[1].second)

        val fatalFiles = deathDir.listFiles { f ->
            f.isFile && f.name.startsWith("death_fatal_") && f.name.endsWith(".txt")
        }.orEmpty()
        assertEquals("Both main-thread failure and OOM must emit fatal forensics", 2, fatalFiles.size)
    }

    @Test
    fun `createGuardedScope delegates fatal VirtualMachineError to previous handler after writing fatal forensics`() {
        val logDir = temp.newFolder("priv_log_coro_fatal")
        val forwardedLatch = CountDownLatch(1)
        val forwardedRef = AtomicReference<Throwable?>(null)
        Thread.setDefaultUncaughtExceptionHandler { _, throwable ->
            forwardedRef.set(throwable)
            forwardedLatch.countDown()
        }
        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { false },
        )

        val onFailureCalls = AtomicInteger(0)
        val scope = PrivilegedCoroutineGuard.createGuardedScope(
            tag = "DisplayPinEnforcer",
            dispatcher = Dispatchers.Default,
            onFailure = { onFailureCalls.incrementAndGet() },
        )

        val fatal = OutOfMemoryError("coro oom")
        scope.launch {
            throw fatal
        }

        assertTrue("Fatal coroutine error must delegate to previous handler", forwardedLatch.await(3, TimeUnit.SECONDS))
        assertEquals(fatal, forwardedRef.get())
        assertEquals("Fatal error must not invoke non-fatal onFailure callback", 0, onFailureCalls.get())

        val deathDir = File(logDir, "privileged_death")
        val fatalFiles = deathDir.listFiles { f ->
            f.isFile && f.name.startsWith("death_fatal_") && f.name.endsWith(".txt")
        }.orEmpty()
        assertEquals(1, fatalFiles.size)
    }

    @Test
    fun `reinstalling after third-party wrapper preserves original previous handler and prevents recursive delegation`() {
        val logDir = temp.newFolder("priv_log_reentry")
        val originalCalls = AtomicInteger(0)
        val originalHandler = Thread.UncaughtExceptionHandler { _, _ ->
            originalCalls.incrementAndGet()
        }
        Thread.setDefaultUncaughtExceptionHandler(originalHandler)

        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { false },
        )
        val installed = Thread.getDefaultUncaughtExceptionHandler()!!

        // 模拟第三方 SDK 包装了已安装的守卫处理器
        val wrapper = Thread.UncaughtExceptionHandler { t, e ->
            installed.uncaughtException(t, e)
        }
        Thread.setDefaultUncaughtExceptionHandler(wrapper)

        // 重新安装必须恢复 installed 且不把 wrapper 覆盖进 previousDefaultHandler，杜绝递归死循环
        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { false },
        )
        assertEquals(installed, Thread.getDefaultUncaughtExceptionHandler())

        installed.uncaughtException(Thread("bg-fatal"), OutOfMemoryError("fatal check"))
        assertEquals("Original handler must be called exactly once without recursion", 1, originalCalls.get())

        // 极端自环防护：若原处理器反向调用 installed，ThreadLocal 重入守卫也必须阻断爆栈
        PrivilegedCoroutineGuard.resetForTest()
        val loopCalls = AtomicInteger(0)
        val selfLoopPrev = Thread.UncaughtExceptionHandler { t, e ->
            loopCalls.incrementAndGet()
            Thread.getDefaultUncaughtExceptionHandler()?.uncaughtException(t, e)
        }
        Thread.setDefaultUncaughtExceptionHandler(selfLoopPrev)
        PrivilegedCoroutineGuard.installProcessUncaughtExceptionHandler(
            logDirProvider = { logDir.absolutePath },
            isMainThread = { false },
        )
        Thread.getDefaultUncaughtExceptionHandler()!!
            .uncaughtException(Thread("bg-loop"), OutOfMemoryError("loop check"))
        assertEquals("Re-entrancy guard must break recursive loop cleanly", 1, loopCalls.get())
    }

    @Test
    fun `concurrent same-millisecond non-fatal forensics allocate unique files without overwriting`() {
        val logDir = temp.newFolder("priv_log_concurrent")
        PrivilegedCoroutineGuard.setLogDirProvider { logDir.absolutePath }
        PrivilegedCoroutineGuard.clockMs = { 1766500000000L }

        val workers = 8
        val startGate = CountDownLatch(1)
        val doneGate = CountDownLatch(workers)
        val written = mutableListOf<File>()
        val threads = (0 until workers).map { idx ->
            Thread({
                startGate.await(3, TimeUnit.SECONDS)
                try {
                    val f = PrivilegedCoroutineGuard.writeNonFatalCrashForensics(
                        tag = "ConcurrentWorker#$idx",
                        threadName = "worker-$idx",
                        throwable = IllegalStateException("concurrent crash #$idx"),
                    )
                    if (f != null) {
                        synchronized(written) { written += f }
                    }
                } finally {
                    doneGate.countDown()
                }
            }, "concurrent-forensics-$idx")
        }
        threads.forEach(Thread::start)
        startGate.countDown()
        assertTrue(doneGate.await(5, TimeUnit.SECONDS))
        threads.forEach { it.join(3_000L) }

        assertEquals("All 8 concurrent same-ms forensics must produce distinct files", workers, written.size)
        assertEquals(workers, written.map { it.name }.toSet().size)
        val deathDir = File(logDir, "privileged_death")
        val filesOnDisk = deathDir.listFiles { f ->
            f.isFile && f.name.startsWith("death_coroutine_") && f.name.endsWith(".txt")
        }.orEmpty()
        assertEquals(workers, filesOnDisk.size)
    }
}
