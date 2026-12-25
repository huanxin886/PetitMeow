package com.aliothmoon.maafw.privileged

import android.content.Context
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.LifecycleRegistry
import androidx.lifecycle.ProcessLifecycleOwner
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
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

/** 巡检 Job 冷启动的进程先不连特权进程，回前台或定时到点才连；其余启动照旧 */
@OptIn(ExperimentalCoroutinesApi::class)
class AutoConnectGateTest {

    private val processOwner = object : LifecycleOwner {
        override val lifecycle = LifecycleRegistry.createUnsafe(this)
    }
    private val gate = AutoConnectGate()
    private val granted = RemoteAccessState(shizukuAvailable = true, shizukuGranted = true)
    private val access = FakeRemoteAccessPort(granted)
    private var binds = 0
    private val disconnected = FakePrivilegedServicePort(null).apply { emit(PrivilegedServiceState.Disconnected) }
    private val servicePort = object : PrivilegedServicePort by disconnected {
        override fun bind(force: Boolean) {
            binds++
        }
    }
    private val settings = mockk<AppSettingsManager>(relaxed = true) {
        every { skipShizukuCheck } returns MutableStateFlow(false)
        every { shizukuLaunchPackage } returns MutableStateFlow("")
        every { startupBackend } returns MutableStateFlow(RemoteBackend.SHIZUKU)
        every { preserveRootPrivilege } returns MutableStateFlow(false)
        every { virtualDisplayFocusBoost } returns MutableStateFlow(false)
    }
    private val context = mockk<Context>(relaxed = true) { every { applicationContext } returns this@mockk }

    @Before
    fun setUp() {
        Dispatchers.setMain(UnconfinedTestDispatcher())
        mockkObject(ProcessLifecycleOwner.Companion, SystemPermissionRequester)
        every { ProcessLifecycleOwner.get() } returns processOwner
        every { SystemPermissionRequester.isGranted(any(), any()) } returns false
    }

    @After
    fun tearDown() {
        unmockkObject(ProcessLifecycleOwner.Companion, SystemPermissionRequester)
        Dispatchers.resetMain()
    }

    private fun startPermissionManager() = PermissionManager(context, settings, servicePort, access, gate)

    @Test
    fun `ordinary start connects as soon as access is granted`() {
        gate.onAppReady()
        assertTrue(gate.isOpen.value)
        startPermissionManager()
        assertEquals(1, binds)
    }

    @Test
    fun `patrol start connects only once the app comes to the foreground`() {
        gate.markPatrolStart()
        gate.onAppReady()
        assertFalse(gate.isOpen.value)
        startPermissionManager()
        assertEquals(0, binds)

        processOwner.lifecycle.handleLifecycleEvent(Lifecycle.Event.ON_START)
        assertTrue(gate.isOpen.value)
        assertEquals(1, binds)
    }

    @Test
    fun `patrol start connects when a due schedule opens the gate`() {
        gate.markPatrolStart()
        gate.onAppReady()
        startPermissionManager()
        assertEquals(0, binds)

        gate.open()
        assertEquals(1, binds)
    }
}
