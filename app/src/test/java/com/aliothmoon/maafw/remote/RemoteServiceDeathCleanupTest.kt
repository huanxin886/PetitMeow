package com.aliothmoon.maafw.remote

import android.os.DeadObjectException
import android.os.IBinder
import android.os.RemoteException
import com.aliothmoon.maafw.RemoteService
import io.mockk.every
import io.mockk.mockk
import io.mockk.slot
import io.mockk.verify
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.CopyOnWriteArrayList

/**
 * 特权进程死亡自毁兜底单测：
 * - [ClientDeathLink] 绑定 `IBinder.DeathRecipient` 毫秒级触发销毁、替换旧令牌先解绑防泄漏、死令牌即刻销毁；
 * - [executeRemoteDestroyCleanup] 严格确保 `AppWatchdog.stopWatching()` 与释放触点早于拆虚拟屏，且单步异常隔离；
 * - [RemoteServiceImpl.HEARTBEAT_INTERVAL_MS] 缩短至 1_000L 兜底探测。
 */
class RemoteServiceDeathCleanupTest {

    @Test
    fun binderDeathTriggersImmediateDestroyCallback() {
        val triggers = CopyOnWriteArrayList<String>()
        val link = ClientDeathLink(
            onClientDied = { reason -> triggers += reason },
            logInfo = {},
            logWarn = {},
        )
        val recipientSlot = slot<IBinder.DeathRecipient>()
        val token = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(capture(recipientSlot), 0) } returns Unit
        }

        link.register(token)
        assertTrue(recipientSlot.isCaptured)
        assertTrue(triggers.isEmpty())

        // 模拟内核在主进程 SIGKILL / Native 崩溃瞬间回调 binderDied
        recipientSlot.captured.binderDied()

        assertEquals(listOf("client_death_token_died"), triggers.toList())
    }

    @Test
    fun replacingTokenUnlinksPreviousTokenAndIgnoresStaleDeathCallback() {
        val triggers = CopyOnWriteArrayList<String>()
        val link = ClientDeathLink(
            onClientDied = { reason -> triggers += reason },
            logInfo = {},
            logWarn = {},
        )
        val firstRecipient = slot<IBinder.DeathRecipient>()
        val firstToken = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(capture(firstRecipient), 0) } returns Unit
            every { unlinkToDeath(any(), 0) } returns true
        }
        val secondRecipient = slot<IBinder.DeathRecipient>()
        val secondToken = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(capture(secondRecipient), 0) } returns Unit
            every { unlinkToDeath(any(), 0) } returns true
        }

        link.register(firstToken)
        link.register(secondToken)

        verify(exactly = 1) { firstToken.unlinkToDeath(firstRecipient.captured, 0) }

        // 旧令牌迟到的死亡回调必须被身份比对丢弃
        firstRecipient.captured.binderDied()
        assertTrue("stale token callback must not trigger destroy", triggers.isEmpty())

        // 仅新令牌死亡才触发自毁
        secondRecipient.captured.binderDied()
        assertEquals(listOf("client_death_token_died"), triggers.toList())
    }

    @Test
    fun linkToDeathThrowingRemoteExceptionTriggersDestroyImmediately() {
        val triggers = CopyOnWriteArrayList<String>()
        val link = ClientDeathLink(
            onClientDied = { reason -> triggers += reason },
            logInfo = {},
            logWarn = {},
        )
        val deadToken = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(any(), 0) } throws DeadObjectException("client already gone")
        }

        link.register(deadToken)

        assertEquals(listOf("client_death_token_dead_on_register"), triggers.toList())

        val genericErrorTriggers = CopyOnWriteArrayList<String>()
        val genericLink = ClientDeathLink(
            onClientDied = { reason -> genericErrorTriggers += reason },
            logInfo = {},
            logWarn = {},
        )
        val brokenToken = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(any(), 0) } throws RemoteException("binder transaction failed")
        }

        genericLink.register(brokenToken)
        assertEquals(listOf("client_death_token_dead_on_register"), genericErrorTriggers.toList())
    }

    @Test
    fun unlinkClosesMonitorAndNullTokenIsSafelyIgnored() {
        val triggers = CopyOnWriteArrayList<String>()
        val link = ClientDeathLink(
            onClientDied = { reason -> triggers += reason },
            logInfo = {},
            logWarn = {},
        )
        link.register(null)
        assertTrue(triggers.isEmpty())

        val recipientSlot = slot<IBinder.DeathRecipient>()
        val token = mockk<IBinder>(relaxed = true) {
            every { linkToDeath(capture(recipientSlot), 0) } returns Unit
            every { unlinkToDeath(any(), 0) } returns true
        }
        link.register(token)
        link.unlink()

        verify(exactly = 1) { token.unlinkToDeath(recipientSlot.captured, 0) }
        // 销毁收尾后即使迟到回调到达也不再重入
        recipientSlot.captured.binderDied()
        assertTrue(triggers.isEmpty())
    }

    @Test
    fun destroyCleanupStopsWatchdogAndTouchesStrictlyBeforeTearingDownVirtualDisplay() {
        val order = CopyOnWriteArrayList<String>()
        val errors = CopyOnWriteArrayList<String>()

        executeRemoteDestroyCleanup(
            unlinkClientDeath = { order += "death_link" },
            stopWatchdog = { order += "watchdog" },
            stopStaleFrameGuard = { order += "stale_frame" },
            stopRunner = { order += "runner_stop" },
            cancelTouches = { order += "cancel_touches" },
            clearTouchCallback = { order += "touch_callback" },
            clearTextSink = { order += "text_sink" },
            stopGameFps = { order += "game_fps" },
            destroyScreenSize = { order += "screen_size" },
            destroyPower = { order += "power" },
            restoreXmsf = { order += "xmsf" },
            stopPrimaryDisplay = { order += "primary_display" },
            stopVirtualDisplay = { order += "virtual_display" },
            shutdownPreview = { order += "preview" },
            destroyRunner = { order += "runner_destroy" },
            onStepError = { name, _ -> errors += name },
        )

        assertTrue(errors.isEmpty())
        val watchdogIdx = order.indexOf("watchdog")
        val runnerStopIdx = order.indexOf("runner_stop")
        val staleFrameIdx = order.indexOf("stale_frame")
        val touchesIdx = order.indexOf("cancel_touches")
        val xmsfIdx = order.indexOf("xmsf")
        val screenIdx = order.indexOf("screen_size")
        val virtualDisplayIdx = order.indexOf("virtual_display")
        val runnerDestroyIdx = order.indexOf("runner_destroy")

        assertTrue("runner must stop before stale frame guard stops", runnerStopIdx in 0 until staleFrameIdx)
        assertTrue("watchdog must stop before virtual display teardown", watchdogIdx in 0 until virtualDisplayIdx)
        assertTrue("touches must be cancelled before virtual display teardown", touchesIdx in 0 until virtualDisplayIdx)
        assertTrue("screen size must restore before virtual display teardown", screenIdx in 0 until virtualDisplayIdx)
        assertTrue("xmsf firewall must restore before virtual display teardown", xmsfIdx in 0 until virtualDisplayIdx)
        assertEquals("runner destroy must run last so it cannot block critical teardown", order.lastIndex, runnerDestroyIdx)
    }

    @Test
    fun destroyCleanupIsolatesStepExceptionsSoVirtualDisplayStillTearsDown() {
        val order = CopyOnWriteArrayList<String>()
        val errors = CopyOnWriteArrayList<String>()

        executeRemoteDestroyCleanup(
            unlinkClientDeath = { throw RuntimeException("unlink err") },
            stopWatchdog = { throw RuntimeException("watchdog err") },
            stopStaleFrameGuard = { order += "stale_frame" },
            stopRunner = { throw RuntimeException("runner stop err") },
            cancelTouches = { order += "cancel_touches" },
            clearTouchCallback = { order += "touch_callback" },
            clearTextSink = { order += "text_sink" },
            stopGameFps = { order += "game_fps" },
            destroyScreenSize = { order += "screen_size" },
            destroyPower = { order += "power" },
            restoreXmsf = { order += "xmsf" },
            stopPrimaryDisplay = { order += "primary_display" },
            stopVirtualDisplay = { order += "virtual_display" },
            shutdownPreview = { order += "preview" },
            destroyRunner = { order += "runner_destroy" },
            onStepError = { name, _ -> errors += name },
        )

        assertEquals(listOf("death link", "watchdog", "runner stop"), errors.toList())
        assertTrue(order.contains("screen_size"))
        assertTrue(order.contains("xmsf"))
        assertTrue(order.contains("virtual_display"))
        assertTrue(order.contains("runner_destroy"))
    }

    @Test
    fun heartbeatIntervalIsReducedToOneSecondAndAidlExposesRegisterClientDeathToken() {
        assertEquals(1_000L, RemoteServiceImpl.HEARTBEAT_INTERVAL_MS)
        val method = RemoteService::class.java.getMethod("registerClientDeathToken", IBinder::class.java)
        assertNotNull(method)
        assertEquals(Void.TYPE, method.returnType)
    }
}
