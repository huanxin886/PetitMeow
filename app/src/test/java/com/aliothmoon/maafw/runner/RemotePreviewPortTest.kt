package com.aliothmoon.maafw.runner

import android.os.RemoteException
import android.view.Surface
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.WatchdogState
import io.mockk.mockk
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class RemotePreviewPortTest {

    private class SurfaceRecordingService : FakePrivilegedService() {
        val surfaces = mutableListOf<Surface?>()
        var lastTouchCallback: com.aliothmoon.maafw.ITouchEventCallback? = null

        override fun setMonitorSurface(surface: Surface?) {
            surfaces += surface
        }

        override fun setTouchCallback(callback: com.aliothmoon.maafw.ITouchEventCallback?) {
            lastTouchCallback = callback
        }
    }

    private fun TestScope.port(servicePort: FakePrivilegedServicePort) =
        RemotePreviewPort(
            scope = backgroundScope,
            servicePort = servicePort,
            touchPreviewEnabled = MutableStateFlow(false),
            ioDispatcher = StandardTestDispatcher(testScheduler),
        ).also { runCurrent() }

    /** 模拟特权进程换了一个：断开，再带着新的服务面连上 */
    private fun TestScope.reconnect(servicePort: FakePrivilegedServicePort, next: FakePrivilegedService) {
        servicePort.service = null
        servicePort.emit(PrivilegedServiceState.Disconnected)
        runCurrent()
        servicePort.service = next
        servicePort.emit(PrivilegedServiceState.Connected)
        runCurrent()
    }

    @Test
    fun `a surface that arrives before the service is sent once it connects`() = runTest {
        val service = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(service = null).apply {
            emit(PrivilegedServiceState.Disconnected)
        }
        val port = port(servicePort)
        val surface = mockk<Surface>()

        port.attachSurface(surface)
        assertEquals(emptyList<Surface?>(), service.surfaces)

        reconnect(servicePort, service)

        assertEquals(listOf<Surface?>(surface), service.surfaces)
        assertEquals(0, port.surfaceEpoch.value)
    }

    @Test
    fun `a surface already handed to one service is not sent to the next`() = runTest {
        val first = SurfaceRecordingService()
        val second = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(first)
        val port = port(servicePort)
        val surface = mockk<Surface>()
        port.attachSurface(surface)

        reconnect(servicePort, second)

        assertEquals(emptyList<Surface?>(), second.surfaces)
        assertEquals(1, port.surfaceEpoch.value)
    }

    @Test
    fun `the replacement surface goes to the new service`() = runTest {
        val first = SurfaceRecordingService()
        val second = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(first)
        val port = port(servicePort)
        port.attachSurface(mockk())
        reconnect(servicePort, second)

        // UI 按 surfaceEpoch 重建 SurfaceView：旧的先销毁，新的再上报
        val replacement = mockk<Surface>()
        port.detachSurface()
        port.attachSurface(replacement)

        assertEquals(listOf<Surface?>(null, replacement), second.surfaces)
        assertEquals(1, port.surfaceEpoch.value)
    }

    @Test
    fun `reconnecting without a surface asks for nothing`() = runTest {
        val servicePort = FakePrivilegedServicePort(SurfaceRecordingService())
        val port = port(servicePort)

        reconnect(servicePort, SurfaceRecordingService())

        assertEquals(0, port.surfaceEpoch.value)
    }

    @Test
    fun `rapid create and destroy reach the service in call order`() = runTest {
        val service = SurfaceRecordingService()
        val port = port(FakePrivilegedServicePort(service))
        val surfaces = List(50) { mockk<Surface>() }

        surfaces.forEach { surface ->
            port.attachSurface(surface)
            port.detachSurface()
        }

        // 头一个 null 是连上时按当前状态补发的那次：还没有 Surface
        assertEquals(listOf<Surface?>(null) + surfaces.flatMap { listOf(it, null) }, service.surfaces)
        assertEquals(0, port.surfaceEpoch.value)
    }

    @Test
    fun `a surface destroyed while disconnected is not sent on reconnect`() = runTest {
        val service = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(service = null).apply {
            emit(PrivilegedServiceState.Disconnected)
        }
        val port = port(servicePort)

        port.attachSurface(mockk())
        port.detachSurface()
        reconnect(servicePort, service)

        // 只补发当前状态：已经销毁了，就是 null
        assertEquals(listOf<Surface?>(null), service.surfaces)
    }

    @Test
    fun `a service swap during rapid switching sends later surfaces only to the new service`() = runTest {
        val old = SurfaceRecordingService()
        val new = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(old)
        val port = port(servicePort)
        val first = mockk<Surface>()
        val second = mockk<Surface>()
        val replacement = mockk<Surface>()

        port.attachSurface(first)
        port.detachSurface()
        port.attachSurface(second)
        reconnect(servicePort, new)
        port.detachSurface()
        port.attachSurface(replacement)

        assertEquals(listOf(null, first, null, second), old.surfaces)
        assertEquals(listOf(null, replacement), new.surfaces)
        assertEquals(1, port.surfaceEpoch.value)
    }

    @Test
    fun `preview active callback follows attach detach and privileged service disconnects`() = runTest {
        val events = mutableListOf<Boolean>()
        val first = SurfaceRecordingService()
        val second = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(service = null).apply {
            emit(PrivilegedServiceState.Disconnected)
        }
        val port = RemotePreviewPort(
            scope = backgroundScope,
            servicePort = servicePort,
            touchPreviewEnabled = MutableStateFlow(false),
            onPreviewActiveChanged = { events += it },
        ).also { runCurrent() }

        val surface = mockk<Surface>()
        // 未连上特权服务时不激活轮询
        port.attachSurface(surface)
        assertEquals(emptyList<Boolean>(), events)

        // 特权服务连上并成功下发 Surface 后激活
        reconnect(servicePort, first)
        assertEquals(listOf(true), events)

        // 服务断开时立即关闭轮询，不空转耗电；换新服务需等新 Surface 替换后再激活
        servicePort.service = null
        servicePort.emit(PrivilegedServiceState.Disconnected)
        runCurrent()
        assertEquals(listOf(true, false), events)

        servicePort.service = second
        servicePort.emit(PrivilegedServiceState.Connected)
        runCurrent()
        assertEquals(listOf(true, false), events)

        port.detachSurface()
        port.attachSurface(mockk())
        assertEquals(listOf(true, false, true), events)

        port.detachSurface()
        assertEquals(listOf(true, false, true, false), events)
    }

    @Test
    fun `isTargetAliveOnVirtualDisplay guards against absent display and detects live app`() = runTest {
        // 无虚拟屏时即使 isAppOnVirtualDisplay 默认返 true 也绝不能误判存活
        val noVdService = object : FakePrivilegedService() {
            override fun getVirtualDisplayId(): Int = -1
            override fun isAppOnVirtualDisplay(packageName: String?): Boolean = true
        }
        val noVdPort = port(FakePrivilegedServicePort(noVdService))
        assertFalse(noVdPort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))

        // 活跃虚拟屏上存在可见窗口（含跨服或看门狗就绪）均识别为存活，防止误杀
        val activeVdService = object : FakePrivilegedService() {
            var wd = WatchdogState.IDLE.aidlValue
            var onVd = false
            override fun getVirtualDisplayId(): Int = 7
            override fun watchdogState(): Int = wd
            override fun isAppOnVirtualDisplay(packageName: String?): Boolean = onVd
        }
        val activePort = port(FakePrivilegedServicePort(activeVdService))
        assertFalse(activePort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))

        activeVdService.wd = WatchdogState.READY.aidlValue
        assertTrue(activePort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))

        activeVdService.wd = WatchdogState.IDLE.aidlValue
        activeVdService.onVd = true
        assertTrue(activePort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))

        activeVdService.onVd = false
        activeVdService.visiblePackages = listOf("com.miHoYo.Planet.bilibili")
        assertTrue(activePort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))
    }

    @Test
    fun `setVirtualDisplayModePrimary and migrateAppToPrimaryDisplay forward and degrade safely on legacy errors`() = runTest {
        val modes = mutableListOf<Int>()
        val service = object : FakePrivilegedService() {
            override fun setVirtualDisplayMode(mode: Int): Boolean {
                modes += mode
                return true
            }
        }
        val port = port(FakePrivilegedServicePort(service))

        assertTrue(port.setVirtualDisplayModePrimary())
        assertEquals(listOf(DisplayMode.PRIMARY), modes)

        assertTrue(port.migrateAppToPrimaryDisplay("  com.miHoYo.Planet  "))
        assertTrue(port.migrateAppToPrimaryDisplay("   "))
        assertEquals(listOf("com.miHoYo.Planet", null), service.migrateAppToPrimaryDisplayCalls)

        val legacyErrors: List<Throwable> = listOf(
            AbstractMethodError("missing AIDL 112"),
            NoSuchMethodError("missing AIDL 112"),
            SecurityException("denied"),
            RemoteException("binder error"),
        )
        for (err in legacyErrors) {
            val failingService = object : FakePrivilegedService() {
                override fun getVirtualDisplayId(): Int = throw err
                override fun watchdogState(): Int = throw err
                override fun setVirtualDisplayMode(mode: Int): Boolean = throw err
                override fun migrateAppToPrimaryDisplay(packageName: String?): Boolean = throw err
            }
            val failingPort = port(FakePrivilegedServicePort(failingService))
            assertFalse(failingPort.isTargetAliveOnVirtualDisplay("com.miHoYo.Planet"))
            assertFalse(failingPort.setVirtualDisplayModePrimary())
            assertFalse(failingPort.migrateAppToPrimaryDisplay("com.miHoYo.Planet"))
        }
    }

    @Test
    fun `preview min interval updates deduplicate and sync across reconnect`() = runTest {
        val first = SurfaceRecordingService()
        val second = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(first)
        val port = port(servicePort)

        assertEquals(listOf(PreviewPort.DEFAULT_MIN_INTERVAL_MS), first.previewMinIntervals)

        port.setMinIntervalMs(PreviewPort.PIP_MIN_INTERVAL_MS)
        port.setMinIntervalMs(PreviewPort.PIP_MIN_INTERVAL_MS)
        assertEquals(
            listOf(PreviewPort.DEFAULT_MIN_INTERVAL_MS, PreviewPort.PIP_MIN_INTERVAL_MS),
            first.previewMinIntervals,
        )

        reconnect(servicePort, second)
        assertEquals(listOf(PreviewPort.PIP_MIN_INTERVAL_MS), second.previewMinIntervals)

        port.setMinIntervalMs(PreviewPort.DEFAULT_MIN_INTERVAL_MS)
        assertEquals(
            listOf(PreviewPort.PIP_MIN_INTERVAL_MS, PreviewPort.DEFAULT_MIN_INTERVAL_MS),
            second.previewMinIntervals,
        )
    }

    @Test
    fun `preview min interval clamps below default and held state resyncs on connect`() = runTest {
        val service = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(service = null).apply {
            emit(PrivilegedServiceState.Disconnected)
        }
        val port = port(servicePort)
        val surface = mockk<Surface>()

        port.attachSurface(surface)
        port.setMinIntervalMs(PreviewPort.PIP_MIN_INTERVAL_MS)
        port.setHeld(true)
        reconnect(servicePort, service)

        assertEquals(listOf(PreviewPort.PIP_MIN_INTERVAL_MS), service.previewMinIntervals)
        assertEquals(listOf(true), service.previewHeldCalls)
        assertEquals(listOf<Surface?>(surface), service.surfaces)

        port.setMinIntervalMs(0)
        assertEquals(
            listOf(PreviewPort.PIP_MIN_INTERVAL_MS, PreviewPort.DEFAULT_MIN_INTERVAL_MS),
            service.previewMinIntervals,
        )
    }

    @Test
    fun `disabling live preview detaches active surface, drops touch callback, and blocks attach until re-enabled`() = runTest {
        val service = SurfaceRecordingService()
        val servicePort = FakePrivilegedServicePort(service = service)
        val livePreviewDisabled = MutableStateFlow(false)
        val activeEvents = mutableListOf<Boolean>()
        val port = RemotePreviewPort(
            scope = backgroundScope,
            servicePort = servicePort,
            touchPreviewEnabled = MutableStateFlow(true),
            onPreviewActiveChanged = { activeEvents += it },
            ioDispatcher = StandardTestDispatcher(testScheduler),
            livePreviewDisabled = livePreviewDisabled,
        ).also { runCurrent() }
        val surface = mockk<Surface>()

        port.attachSurface(surface)
        runCurrent()
        assertEquals(surface, service.surfaces.last())
        assertTrue(service.lastTouchCallback != null)
        assertTrue(activeEvents.last())

        // 开启实验性关闭实时预览：立即脱钩 Surface、注销触点回调并通知非活跃
        livePreviewDisabled.value = true
        runCurrent()
        assertEquals(null, service.surfaces.last())
        assertEquals(null, service.lastTouchCallback)
        assertFalse(activeEvents.last())

        // 关闭期间即便收到残留 attachSurface 也不得重新挂载
        val countBeforeBlocked = service.surfaces.size
        port.attachSurface(surface)
        runCurrent()
        assertEquals(countBeforeBlocked, service.surfaces.size)
        assertEquals(null, service.lastTouchCallback)

        // 重连新服务在关闭态下也必须保持 null Surface 与 null 回调
        val reconnected = SurfaceRecordingService()
        reconnect(servicePort, reconnected)
        assertEquals(listOf<Surface?>(null), reconnected.surfaces)
        assertEquals(null, reconnected.lastTouchCallback)

        // 重新开启实时预览后恢复挂载与触点回调
        livePreviewDisabled.value = false
        runCurrent()
        port.attachSurface(surface)
        runCurrent()
        assertEquals(surface, reconnected.surfaces.last())
        assertTrue(reconnected.lastTouchCallback != null)
        assertTrue(activeEvents.last())
    }
}
