package com.aliothmoon.maafw

import android.content.SharedPreferences
import com.aliothmoon.maafw.capability.CapabilityContext
import com.aliothmoon.maafw.capability.CapabilityRegistry
import com.aliothmoon.maafw.log.CrashHandler
import com.aliothmoon.maafw.mcp.McpForegroundBridge
import com.aliothmoon.maafw.mcp.McpServerManager
import com.aliothmoon.maafw.mcp.McpSettingsStore
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import io.mockk.mockk
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.file.Files
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * [AppShutdownCoordinator]、[McpServerManager.shutdownRuntime]、[CrashHandler] 紧急钩子与
 * [RemoteServiceManager.shutdownServiceAndUnbind] 闭环单测。
 */
class AppShutdownCoordinatorTest {

    @Before
    fun setUp() {
        AppShutdownCoordinator.resetForTest()
    }

    @After
    fun tearDown() {
        AppShutdownCoordinator.resetForTest()
    }

    @Test
    fun taskRemovedShutsDownInOrderWithoutMutatingPersistedMcpEnabled() = runBlocking {
        val freePort = ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { it.localPort }
        val prefs = InMemoryPrefs()
        val store = McpSettingsStore(prefs)
        store.setPort(freePort)
        store.setEnabled(true)

        val events = CopyOnWriteArrayList<String>()
        val stopFgsBridgeCount = AtomicInteger(0)
        val bridge = object : McpForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() {
                stopFgsBridgeCount.incrementAndGet()
            }
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
        val mcpManager = McpServerManager(
            settingsStore = store,
            registry = CapabilityRegistry(emptyList(), emptyList()),
            capabilityContext = mockk<CapabilityContext>(relaxed = true),
            appScope = scope,
            appVersion = "1.0.0-test",
            foregroundBridge = bridge,
            lanAddressProvider = { emptyList() },
            logInfo = {},
            logWarn = { _, _ -> },
        )

        try {
            mcpManager.syncNow()
            assertTrue("MCP server should be running before task removal", mcpManager.runtimeState.value.running)
            assertTrue("Persisted MCP enabled should start true", store.current().enabled)

            val exited = AtomicBoolean(false)
            AppShutdownCoordinator.resetForTest(
                AppShutdownCoordinator.RuntimeHooks(
                    stopRunner = { events += "stop_runner" },
                    stopMcpRuntime = {
                        events += "stop_mcp"
                        mcpManager.shutdownRuntime()
                    },
                    shutdownRemote = { _ -> events += "shutdown_remote" },
                    stopOverlaysAndNotifications = { events += "stop_overlays" },
                    stopForegroundServices = { events += "stop_fgs" },
                    exitAction = {
                        events += "exit"
                        exited.set(true)
                    },
                ),
            )

            AppShutdownCoordinator.shutdownForTaskRemoved("mcp_fgs_task_removed", timeoutMs = 1_500L)
            // 同步入口必须立即置位停机标志以阻断重连
            assertTrue(AppShutdownCoordinator.isShuttingDown)

            // 重复调用必须幂等忽略（例如两个 FGS 同时收到 onTaskRemoved）
            AppShutdownCoordinator.shutdownForTaskRemoved("run_fgs_task_removed", timeoutMs = 1_500L)

            assertTrue(
                "task-removed shutdown should complete promptly",
                AppShutdownCoordinator.awaitTaskRemovedForTest(3_000L),
            )

            assertTrue(exited.get())
            assertEquals(
                listOf("stop_runner", "stop_mcp", "shutdown_remote", "stop_overlays", "stop_fgs", "exit"),
                events.toList(),
            )
            assertFalse("MCP runtime should be stopped", mcpManager.runtimeState.value.running)
            assertTrue("stopForeground should be invoked", stopFgsBridgeCount.get() >= 1)
            // 关键红线：绝不改写用户持久化的 McpSettingsStore.enabled
            assertTrue("Persisted MCP enabled must remain true after graceful shutdown", store.current().enabled)
            // 端口必须已释放，立即可重新绑定
            ServerSocket(freePort, 1, InetAddress.getByName("127.0.0.1")).use { rebound ->
                assertEquals(freePort, rebound.localPort)
            }
        } finally {
            mcpManager.shutdown()
            scope.cancel()
        }
    }

    @Test
    fun taskRemovedIsolatesStepFailuresAndHonorsTimeoutWhenStepHangs() {
        val events = CopyOnWriteArrayList<String>()
        val blockerRelease = CountDownLatch(1)
        val exited = CountDownLatch(1)

        AppShutdownCoordinator.resetForTest(
            AppShutdownCoordinator.RuntimeHooks(
                stopRunner = {
                    events += "stop_runner_hang"
                    blockerRelease.await(10, TimeUnit.SECONDS)
                },
                stopMcpRuntime = {
                    events += "stop_mcp_throw"
                    throw IllegalStateException("simulated mcp failure")
                },
                shutdownRemote = { _ -> events += "shutdown_remote" },
                stopOverlaysAndNotifications = { events += "stop_overlays" },
                stopForegroundServices = { events += "stop_fgs" },
                exitAction = {
                    events += "exit"
                    exited.countDown()
                },
            ),
        )

        val startNanos = System.nanoTime()
        try {
            AppShutdownCoordinator.shutdownForTaskRemoved("timeout_test", timeoutMs = 320L)
            assertTrue("exitAction must still run when an earlier step hangs", exited.await(2_000L, TimeUnit.MILLISECONDS))
            assertTrue(AppShutdownCoordinator.awaitTaskRemovedForTest(2_000L))
            val elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos)
            assertTrue("shutdown should finish near timeout budget, elapsed=${elapsedMs}ms", elapsedMs < 1_200L)
            assertTrue(events.contains("stop_mcp_throw"))
            assertTrue(events.contains("shutdown_remote"))
            assertTrue(events.contains("stop_overlays"))
            assertTrue(events.contains("stop_fgs"))
            assertTrue(events.contains("exit"))
        } finally {
            blockerRelease.countDown()
        }
    }

    @Test
    fun emergencyShutdownOnCrashRunsConcurrentlyWithinTimeoutAndNeverCallsExitAction() {
        val blockerRelease = CountDownLatch(1)
        val mcpDone = AtomicBoolean(false)
        val remoteDone = AtomicBoolean(false)
        val exitCalled = AtomicBoolean(false)

        AppShutdownCoordinator.resetForTest(
            AppShutdownCoordinator.RuntimeHooks(
                stopRunner = { blockerRelease.await(10, TimeUnit.SECONDS) },
                stopMcpRuntime = { mcpDone.set(true) },
                shutdownRemote = { _ -> remoteDone.set(true) },
                stopOverlaysAndNotifications = { throw AssertionError("crash path should skip UI overlays") },
                stopForegroundServices = { throw AssertionError("crash path should not stop FGS via UI hook") },
                exitAction = { exitCalled.set(true) },
            ),
        )

        val startNanos = System.nanoTime()
        try {
            AppShutdownCoordinator.emergencyShutdownOnCrash("unit_test_crash", timeoutMs = 250L)
            val elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos)
            assertTrue(AppShutdownCoordinator.isShuttingDown)
            assertTrue("MCP stop should finish concurrently even if runner hangs", mcpDone.get())
            assertTrue("Remote shutdown should finish concurrently even if runner hangs", remoteDone.get())
            assertFalse("Crash shutdown must never invoke exitAction/exitProcess", exitCalled.get())
            assertTrue("Crash shutdown must return within bounded timeout, elapsed=${elapsedMs}ms", elapsedMs < 1_000L)
        } finally {
            blockerRelease.countDown()
        }
    }

    @Test
    fun crashHandlerInvokesEmergencyHookBeforeDelegatingOriginalExceptionToPreviousHandler() {
        val tempDir = Files.createTempDirectory("crash-handler-test").toFile()
        val prevHandler = Thread.getDefaultUncaughtExceptionHandler()
        val delegatedThread = AtomicReference<Thread?>(null)
        val delegatedThrowable = AtomicReference<Throwable?>(null)
        val order = CopyOnWriteArrayList<String>()

        try {
            Thread.setDefaultUncaughtExceptionHandler { t, e ->
                order += "previous_handler"
                delegatedThread.set(t)
                delegatedThrowable.set(e)
            }
            val handler = CrashHandler(
                onBeforeSystemCrash = { _, _ ->
                    order += "emergency_hook"
                    // 即便紧急钩子内部意外抛错，也绝不可吞掉原始崩溃异常
                    throw RuntimeException("hook boom")
                },
                logDir = tempDir,
            )
            handler.install()

            val originalBoom = IllegalStateException("original app crash")
            val currentThread = Thread.currentThread()
            handler.uncaughtException(currentThread, originalBoom)

            assertEquals(listOf("emergency_hook", "previous_handler"), order.toList())
            assertSame(currentThread, delegatedThread.get())
            assertSame(originalBoom, delegatedThrowable.get())
        } finally {
            Thread.setDefaultUncaughtExceptionHandler(prevHandler)
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun remoteServiceManagerShutdownStopsDisplayThenDestroysEvenWhenStopDisplayHangs() {
        val callOrder = CopyOnWriteArrayList<String>()
        val fakeNormal = object : FakePrivilegedService() {
            override fun stopRun(): Boolean {
                callOrder += "stopRun"
                return true
            }

            override fun cancelTouches(): Boolean {
                callOrder += "cancelTouches"
                return true
            }

            override fun stopVirtualDisplay() {
                callOrder += "stopVirtualDisplay"
            }

            override fun destroy() {
                callOrder += "destroy"
            }
        }

        RemoteServiceManager.shutdownServiceAndUnbind(
            service = fakeNormal,
            remoteCallTimeoutMs = 500L,
            unbindLocal = { callOrder += "unbindLocal" },
            unbindLogcat = { callOrder += "unbindLogcat" },
        )
        assertEquals(
            listOf("stopRun", "cancelTouches", "stopVirtualDisplay", "destroy", "unbindLocal", "unbindLogcat"),
            callOrder.toList(),
        )

        // 模拟 stopVirtualDisplay 卡死在显示锁中：超时后仍必须发送 oneway destroy 并解绑
        val hangLatch = CountDownLatch(1)
        val hangCalls = CopyOnWriteArrayList<String>()
        val hangingService = object : FakePrivilegedService() {
            override fun stopVirtualDisplay() {
                hangCalls += "stopVirtualDisplay_enter"
                hangLatch.await(10, TimeUnit.SECONDS)
            }

            override fun destroy() {
                hangCalls += "destroy"
            }
        }
        val startNanos = System.nanoTime()
        try {
            RemoteServiceManager.shutdownServiceAndUnbind(
                service = hangingService,
                remoteCallTimeoutMs = 120L,
                unbindLocal = { hangCalls += "unbindLocal" },
                unbindLogcat = { hangCalls += "unbindLogcat" },
            )
            val elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos)
            assertTrue("stuck stopVirtualDisplay must be bounded, elapsed=${elapsedMs}ms", elapsedMs < 800L)
            assertTrue(hangCalls.contains("destroy"))
            assertTrue(hangCalls.contains("unbindLocal"))
            assertTrue(hangCalls.contains("unbindLogcat"))
        } finally {
            hangLatch.countDown()
        }
    }

    @Test
    fun remoteServiceManagerBindIsBlockedDuringShutdown() {
        AppShutdownCoordinator.resetForTest(
            AppShutdownCoordinator.RuntimeHooks(exitAction = {}),
        )
        AppShutdownCoordinator.shutdownForTaskRemoved("block_bind_test", timeoutMs = 200L)
        assertTrue(AppShutdownCoordinator.isShuttingDown)
        // 停机守卫必须在访问 RemoteAccessCoordinator 之前直接早退，不抛异常、不触发重连
        RemoteServiceManager.bind()
        assertTrue(AppShutdownCoordinator.awaitTaskRemovedForTest(2_000L))
    }

    @Test
    fun taskRemovedAlwaysStopsForegroundServicesEvenWhenEarlierStepsExhaustBudget() {
        val events = CopyOnWriteArrayList<String>()
        val blocker = CountDownLatch(1)
        val fgsCalled = CountDownLatch(1)
        val exited = CountDownLatch(1)

        AppShutdownCoordinator.resetForTest(
            AppShutdownCoordinator.RuntimeHooks(
                stopRunner = { blocker.await(5, TimeUnit.SECONDS) },
                stopMcpRuntime = { blocker.await(5, TimeUnit.SECONDS) },
                shutdownRemote = { _ -> blocker.await(5, TimeUnit.SECONDS) },
                stopOverlaysAndNotifications = { blocker.await(5, TimeUnit.SECONDS) },
                stopForegroundServices = {
                    events += "stop_fgs"
                    fgsCalled.countDown()
                },
                exitAction = {
                    events += "exit"
                    exited.countDown()
                },
            ),
        )

        try {
            // Minimum 100ms budget is completely consumed by the 4 hanging prior steps.
            AppShutdownCoordinator.shutdownForTaskRemoved("exhausted_budget_fgs_test", timeoutMs = 100L)
            assertTrue("stopForegroundServices must still execute when budget is exhausted", fgsCalled.await(2_000L, TimeUnit.MILLISECONDS))
            assertTrue("exitAction must still execute", exited.await(2_000L, TimeUnit.MILLISECONDS))
            assertTrue(AppShutdownCoordinator.awaitTaskRemovedForTest(2_000L))
            assertEquals(listOf("stop_fgs", "exit"), events.toList())
        } finally {
            blocker.countDown()
        }
    }

    @Test
    fun taskRemovedBoundsHangingStopForegroundServicesAndStillExits() {
        val fgsBlocker = CountDownLatch(1)
        val fgsEntered = CountDownLatch(1)
        val exited = CountDownLatch(1)

        AppShutdownCoordinator.resetForTest(
            AppShutdownCoordinator.RuntimeHooks(
                stopForegroundServices = {
                    fgsEntered.countDown()
                    fgsBlocker.await(10, TimeUnit.SECONDS)
                },
                exitAction = { exited.countDown() },
            ),
        )

        val startNanos = System.nanoTime()
        try {
            AppShutdownCoordinator.shutdownForTaskRemoved("hanging_fgs_test", timeoutMs = 150L)
            assertTrue(fgsEntered.await(1_000L, TimeUnit.MILLISECONDS))
            assertTrue("exitAction must run even when stopForegroundServices hangs", exited.await(1_500L, TimeUnit.MILLISECONDS))
            assertTrue(AppShutdownCoordinator.awaitTaskRemovedForTest(1_500L))
            val elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos)
            assertTrue("Hanging stopForegroundServices must remain bounded, elapsed=${elapsedMs}ms", elapsedMs < 1_000L)
        } finally {
            fgsBlocker.countDown()
        }
    }

    private class InMemoryPrefs : SharedPreferences {
        private val map = linkedMapOf<String, Any?>()

        override fun getAll(): MutableMap<String, *> = map.toMutableMap()
        override fun getString(key: String?, defValue: String?): String? = map[key] as? String ?: defValue
        @Suppress("UNCHECKED_CAST")
        override fun getStringSet(key: String?, defValues: MutableSet<String>?): MutableSet<String>? =
            map[key] as? MutableSet<String> ?: defValues
        override fun getInt(key: String?, defValue: Int): Int = map[key] as? Int ?: defValue
        override fun getLong(key: String?, defValue: Long): Long = map[key] as? Long ?: defValue
        override fun getFloat(key: String?, defValue: Float): Float = map[key] as? Float ?: defValue
        override fun getBoolean(key: String?, defValue: Boolean): Boolean = map[key] as? Boolean ?: defValue
        override fun contains(key: String?): Boolean = map.containsKey(key)
        override fun registerOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit

        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val pending = linkedMapOf<String, Any?>()
            private var clearAll = false

            override fun putString(key: String?, value: String?) = apply { if (key != null) pending[key] = value }
            override fun putStringSet(key: String?, values: MutableSet<String>?) = apply { if (key != null) pending[key] = values }
            override fun putInt(key: String?, value: Int) = apply { if (key != null) pending[key] = value }
            override fun putLong(key: String?, value: Long) = apply { if (key != null) pending[key] = value }
            override fun putFloat(key: String?, value: Float) = apply { if (key != null) pending[key] = value }
            override fun putBoolean(key: String?, value: Boolean) = apply { if (key != null) pending[key] = value }
            override fun remove(key: String?) = apply { if (key != null) pending[key] = null }
            override fun clear() = apply { clearAll = true }
            override fun commit(): Boolean {
                apply()
                return true
            }

            override fun apply() {
                if (clearAll) map.clear()
                for ((k, v) in pending) {
                    if (v == null) map.remove(k) else map[k] = v
                }
            }
        }
    }
}
