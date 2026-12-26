package com.aliothmoon.maafw.service

import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.runs
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class BridgeForegroundServiceHelperTest {

    private val testDispatcher = UnconfinedTestDispatcher()

    private val sampleConfig = BridgeForegroundConfig(
        serviceTag = "TestBridgeFgs",
        taskRemovedReason = "test_task_removed",
        channelId = "test_channel",
        notificationId = 42,
        requestCodeOpen = 1001,
        requestCodeStop = 1002,
        stopAction = "com.aliothmoon.maafw.TEST_STOP",
    )

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
        mockkObject(SpecialUseFgsGate)
    }

    @After
    fun tearDown() {
        unmockkObject(SpecialUseFgsGate)
        Dispatchers.resetMain()
    }

    @Test
    fun delegateDegradesGracefullyWhenChannelAndNotificationBuildThrow() {
        val service = mockk<Service>(relaxed = true)
        val notificationManager = mockk<NotificationManager>(relaxed = true)
        every { service.getSystemService(Service.NOTIFICATION_SERVICE) } returns notificationManager
        every { notificationManager.createNotificationChannel(any()) } throws SecurityException("channel blocked")

        val callbacks = mutableListOf<Pair<Boolean, Boolean>>()
        val delegate = BridgeForegroundServiceDelegate(
            service = service,
            config = sampleConfig,
            stateFlow = MutableStateFlow(true),
            shouldStayAlive = { it },
            onStopAction = {},
            onForegroundStateChanged = { active, degraded -> callbacks += (active to degraded) },
            channelName = { "Bridge" },
            channelDescription = { "Bridge description" },
            notificationTitle = { throw IllegalStateException("broken notification title") },
            notificationBody = { "Running" },
            stopActionLabel = { "Stop" },
        )

        delegate.onCreate()
        assertEquals(listOf(false to true), callbacks)
        verify(exactly = 1) { service.stopSelf() }

        // 已进入降级拒绝态后，onStartCommand 短路返回 START_NOT_STICKY，不再重复崩溃
        assertEquals(Service.START_NOT_STICKY, delegate.onStartCommand(null))
        assertEquals(listOf(false to true), callbacks)
        delegate.onDestroy()
    }

    @Test
    fun delegateToleratesNullNotificationManagerAndDegradesWhenStartForegroundDenied() {
        val service = mockk<Service>(relaxed = true)
        every { service.getSystemService(Service.NOTIFICATION_SERVICE) } returns null
        every {
            SpecialUseFgsGate.startForeground(any(), any(), any(), any())
        } throws SecurityException("FGS start denied")

        val callbacks = mutableListOf<Pair<Boolean, Boolean>>()
        val delegate = BridgeForegroundServiceDelegate(
            service = service,
            config = sampleConfig,
            stateFlow = MutableStateFlow(true),
            shouldStayAlive = { it },
            onStopAction = {},
            onForegroundStateChanged = { active, degraded -> callbacks += (active to degraded) },
            channelName = { "Bridge" },
            channelDescription = { "Bridge description" },
            notificationTitle = { "Title" },
            notificationBody = { "Body" },
            stopActionLabel = { "Stop" },
        )

        delegate.onCreate()
        assertEquals(listOf(false to true), callbacks)
        verify(exactly = 1) { service.stopSelf() }
        delegate.onDestroy()
    }

    @Test
    fun helperStartCatchesStartForegroundServiceRejectionAndRespectsAppOpGate() {
        val context = mockk<Context>(relaxed = true)
        every { SpecialUseFgsGate.isDenied(context) } returns true
        assertFalse(BridgeForegroundServiceHelper.start(context, Service::class.java, "TestBridgeFgs"))

        every { SpecialUseFgsGate.isDenied(context) } returns false
        every { context.startForegroundService(any<Intent>()) } throws SecurityException("FGS not allowed")
        assertFalse(BridgeForegroundServiceHelper.start(context, Service::class.java, "TestBridgeFgs"))

        every { context.startForegroundService(any<Intent>()) } returns null
        assertTrue(BridgeForegroundServiceHelper.start(context, Service::class.java, "TestBridgeFgs"))

        every { context.stopService(any<Intent>()) } throws RuntimeException("stopService failed")
        BridgeForegroundServiceHelper.stop(context, Service::class.java, "TestBridgeFgs")
    }
}
