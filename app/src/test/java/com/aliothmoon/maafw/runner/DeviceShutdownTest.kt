package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.ShutdownOnTaskEnd
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.notification.ShutdownNotice
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class DeviceShutdownTest {

    private class Harness(
        val testScope: TestScope,
        initialMode: ShutdownOnTaskEnd = ShutdownOnTaskEnd.ONCE,
        var shutdownResult: Boolean = true,
        var guardBusy: Boolean = false,
    ) {
        val runnerState = MutableStateFlow(RunnerState(phase = RunnerPhase.Idle))
        val hasWaiters = MutableStateFlow(false)
        var mode: ShutdownOnTaskEnd = initialMode
        var shutdownCalls = 0
        var wakeLocksReleased = 0
        var cancelCallback: (() -> Unit)? = null
        val notice: ShutdownNotice = mockk(relaxed = true) {
            every { showCountdown(any(), any()) } answers {
                cancelCallback = secondArg()
            }
        }
        val scope = CoroutineScope(SupervisorJob() + StandardTestDispatcher(testScope.testScheduler))
        val shutdown = DeviceShutdown(
            acquireWakeLock = { { wakeLocksReleased++ } },
            runnerState = runnerState,
            hasWaitersFlow = hasWaiters,
            withShutdownGuard = { block -> if (guardBusy) null else block() },
            awaitPendingNotifications = {},
            requestRemoteShutdown = {
                shutdownCalls++
                shutdownResult
            },
            notice = notice,
            mode = { mode },
            setMode = { mode = it },
            scope = scope,
            countdownMs = 10_000L,
            notifyFlushTimeoutMs = 2_000L,
            ipcTimeoutMs = 2_000L,
            shutdownGraceMs = 5_000L,
        )

        fun close() = scope.cancel()
    }

    @Test
    fun `completing countdown requests shutdown and consumes ONCE`() = runTest {
        val h = Harness(this, initialMode = ShutdownOnTaskEnd.ONCE, shutdownResult = true)
        try {
            h.shutdown.onRunEnded(RunEndReason.Ran(ExecutionResult.Completed(emptyList())), stoppedAtLimit = false, RunMode.BACKGROUND)
            runCurrent()
            assertEquals(ShutdownOnTaskEnd.OFF, h.mode)
            assertEquals(0, h.shutdownCalls)

            advanceTimeBy(10_000L)
            runCurrent()
            assertEquals(1, h.shutdownCalls)

            // 宽限期满进程仍在说明关机未生效，弹出失败通知并释放锁
            advanceTimeBy(5_000L)
            runCurrent()
            verify { h.notice.showFailed() }
            assertEquals(1, h.wakeLocksReleased)
        } finally {
            h.close()
        }
    }

    @Test
    fun `cancelling during countdown aborts shutdown cleanly`() = runTest {
        val h = Harness(this, initialMode = ShutdownOnTaskEnd.ALWAYS)
        try {
            h.shutdown.onRunEnded(RunEndReason.Ran(ExecutionResult.Completed(emptyList())), stoppedAtLimit = false, RunMode.BACKGROUND)
            runCurrent()
            advanceTimeBy(3_000L)
            h.cancelCallback?.invoke()
            advanceTimeBy(10_000L)
            runCurrent()

            assertEquals(0, h.shutdownCalls)
            assertEquals(ShutdownOnTaskEnd.ALWAYS, h.mode)
            verify { h.notice.dismiss() }
            verify(exactly = 0) { h.notice.showFailed() }
            assertEquals(1, h.wakeLocksReleased)
        } finally {
            h.close()
        }
    }

    @Test
    fun `manual stop never shuts down but consumes ONCE`() = runTest {
        val h = Harness(this, initialMode = ShutdownOnTaskEnd.ONCE)
        try {
            assertFalse(h.shutdown.armedFor(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())), stoppedAtLimit = false, RunMode.BACKGROUND))
            h.shutdown.onRunEnded(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())), stoppedAtLimit = false, RunMode.BACKGROUND)
            runCurrent()

            assertEquals(ShutdownOnTaskEnd.OFF, h.mode)
            assertEquals(0, h.shutdownCalls)
        } finally {
            h.close()
        }
    }

    @Test
    fun `duration or schedule deadline stop still arms shutdown`() = runTest {
        val h = Harness(this, initialMode = ShutdownOnTaskEnd.ONCE)
        try {
            assertTrue(h.shutdown.armedFor(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())), stoppedAtLimit = true, RunMode.BACKGROUND))
            assertFalse(h.shutdown.armedFor(RunEndReason.Ran(ExecutionResult.Completed(emptyList())), stoppedAtLimit = false, RunMode.FOREGROUND))
            assertFalse(
                h.shutdown.armedFor(
                    RunEndReason.NotRun(NotRunCause.HookFailed, uiTextFromFramework("fail")),
                    stoppedAtLimit = false,
                    RunMode.BACKGROUND,
                ),
            )
        } finally {
            h.close()
        }
    }

    @Test
    fun `new waiter arriving during countdown aborts shutdown`() = runTest {
        val h = Harness(this, initialMode = ShutdownOnTaskEnd.ALWAYS)
        try {
            h.shutdown.onRunEnded(RunEndReason.Ran(ExecutionResult.Failed(uiTextFromFramework("err"))), stoppedAtLimit = false, RunMode.BACKGROUND)
            runCurrent()
            advanceTimeBy(4_000L)
            h.hasWaiters.value = true
            advanceTimeBy(10_000L)
            runCurrent()

            assertEquals(0, h.shutdownCalls)
            verify { h.notice.dismiss() }
        } finally {
            h.close()
        }
    }
}
