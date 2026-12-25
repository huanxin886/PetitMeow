package com.aliothmoon.maafw.privileged

import android.content.Context
import android.content.pm.PackageManager
import androidx.lifecycle.LifecycleOwner
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import rikka.shizuku.Shizuku
import java.io.File
import java.nio.file.Files
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

class AuthObservabilityAndDedupTest {

    private lateinit var tempDir: File
    private lateinit var bridge: FakeShizukuBridge
    private val clockMs = AtomicLong(1_000L)

    @Before
    fun setUp() {
        tempDir = Files.createTempDirectory("auth-obs-test").toFile()
        clockMs.set(1_000L)
        ServiceBootLogger.resetForTest(
            externalDebugDir = File(tempDir, "ext_debug"),
            internalFallbackDir = File(tempDir, "int_debug"),
            clockMs = { clockMs.get() },
        )
        bridge = FakeShizukuBridge()
        ShizukuManager.installTestBridge(
            bridge = bridge,
            timeoutMs = 150L,
            clockMs = { clockMs.get() },
        )
        RemoteAccessCoordinator.resetForTest(
            backendProvider = { RemoteBackend.SHIZUKU },
            shizuku = ShizukuManager,
            root = FakeRootBackend(),
            accessibilityConnected = { false },
            accessibilityGranted = { false },
        )
    }

    @After
    fun tearDown() {
        RemoteAccessCoordinator.resetToDefaultForTest()
        ShizukuManager.resetToDefaultBridge()
        ServiceBootLogger.resetForTest(externalDebugDir = null, internalFallbackDir = null)
        tempDir.deleteRecursively()
    }

    @Test
    fun noBinder_reportsAuthBinderPendingWithoutSendingRequest() = runBlocking {
        bridge.binderAlive = false
        bridge.granted = false

        val result = RemoteAccessCoordinator.requestDetailed(RemoteBackend.SHIZUKU)

        assertFalse(result.granted)
        assertEquals(AuthAttemptOutcome.BINDER_PENDING, result.outcome)
        assertEquals(AuthAndPiErrorCodes.AUTH_BINDER_PENDING, result.errorCode)
        assertEquals(0, bridge.requestCalls.get())

        val events = ServiceBootLogger.snapshotEvents()
        val endEvent = events.last { it.event == "auth_ended" }
        assertEquals(AuthAndPiErrorCodes.AUTH_BINDER_PENDING, endEvent.errorCode)
        assertNull(endEvent.executionId)
        assertNotNull(endEvent.appSessionId)
        assertEquals(result.attemptId, endEvent.attemptId)
        assertEquals("false", endEvent.evidence["pingOk"])
    }

    @Test
    fun userDenied_exitsWaitCleanlyAndRemovesListener() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        bridge.onRequestPermission = { code ->
            bridge.deliverPermissionResult(code, PackageManager.PERMISSION_DENIED)
        }

        val result = ShizukuManager.requestPermissionDetailed()

        assertFalse(result.granted)
        assertEquals(AuthAttemptOutcome.DENIED, result.outcome)
        assertEquals(AuthAndPiErrorCodes.AUTH_DENIED, result.errorCode)
        assertEquals(0, bridge.activePermissionListeners.size)
        assertTrue(ServiceBootLogger.snapshotEvents().any { it.errorCode == AuthAndPiErrorCodes.AUTH_DENIED })
    }

    @Test
    fun callbackTimeout_whenStillNotGranted_exitsWaitAndReportsTimeout() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        // 不触发回调，模拟 OnePlus 丢回调或系统不响应
        bridge.onRequestPermission = { _ -> }

        val result = ShizukuManager.requestPermissionDetailed()

        assertFalse(result.granted)
        assertFalse(result.recovered)
        assertEquals(AuthAttemptOutcome.CALLBACK_TIMEOUT, result.outcome)
        assertEquals(AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT, result.errorCode)
        assertEquals(0, bridge.activePermissionListeners.size)
    }

    @Test
    fun binderDiesDuringPendingRequest_timeoutRecheckReportsBinderPendingAndRecordsBinderDead() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        bridge.onRequestPermission = { _ ->
            // 模拟弹窗等待期间 Shizuku 服务进程死亡，不再回传授权回调
            bridge.binderAlive = false
            bridge.deliverBinderDead()
        }

        val result = ShizukuManager.requestPermissionDetailed()

        assertFalse(result.granted)
        assertEquals(AuthAttemptOutcome.BINDER_PENDING, result.outcome)
        assertEquals(AuthAndPiErrorCodes.AUTH_BINDER_PENDING, result.errorCode)
        assertEquals(0, bridge.activePermissionListeners.size)
        val events = ServiceBootLogger.snapshotEvents()
        assertTrue(events.any { it.event == "binder_dead" })
        val endEvent = events.last { it.event == "auth_ended" }
        assertEquals(AuthAndPiErrorCodes.AUTH_BINDER_PENDING, endEvent.errorCode)
        assertNotNull(endEvent.causeEventId)
    }

    @Test
    fun callbackLost_butGrantedOnTimeoutRecheck_recoversAndKeepsRecoveryEvent() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        // 用户实际上授权成功，但回调丢失
        bridge.onRequestPermission = { _ ->
            bridge.granted = true
        }

        val result = ShizukuManager.requestPermissionDetailed()

        assertTrue(result.granted)
        assertTrue(result.recovered)
        assertEquals(AuthAttemptOutcome.RECOVERED_ON_TIMEOUT, result.outcome)
        assertEquals(AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT, result.errorCode)
        assertEquals(0, bridge.activePermissionListeners.size)
        val recovery = ServiceBootLogger.snapshotEvents().firstOrNull { it.event == "auth_recovered" }
        assertNotNull(recovery)
        assertEquals("RECOVERED", recovery?.outcome)
        assertEquals("timeout_recheck", recovery?.evidence?.get("recoveryTrigger"))
    }

    @Test
    fun requestThrowsException_cleansListenerAndDoesNotHangIsGranting() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        bridge.onRequestPermission = { _ ->
            throw SecurityException("simulated binder error")
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val servicePort = CountingPrivilegedServicePort()
        val pm = createPermissionManager(scope, servicePort)
        try {
            val granted = pm.requestRemoteAccess()
            assertFalse(granted)
            assertFalse(pm.isGranting.value)
            assertEquals(0, bridge.activePermissionListeners.size)
            assertEquals(0, servicePort.bindCount.get())
            assertEquals(AuthAndPiErrorCodes.AUTH_REQUEST_ERROR, ServiceBootLogger.lastAuthAttempt.value?.errorCode)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun concurrentRepeatedClicks_mergeIntoSingleRequestWithSharedAttemptId() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        val gate = CompletableDeferred<Int>()
        bridge.onRequestPermission = { code ->
            gate.complete(code)
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val servicePort = CountingPrivilegedServicePort()
        val pm = createPermissionManager(scope, servicePort)
        try {
            val jobs = (1..5).map {
                async(Dispatchers.Default) { pm.requestRemoteAccess() }
            }
            val requestCode = gate.await()
            // 给并发调用汇入单飞窗口一点时间
            delay(30)
            assertTrue(pm.isGranting.value)
            assertEquals(1, bridge.requestCalls.get())

            bridge.granted = true
            bridge.deliverPermissionResult(requestCode, PackageManager.PERMISSION_GRANTED)

            val outcomes = jobs.awaitAll()
            assertTrue(outcomes.all { it })
            assertFalse(pm.isGranting.value)
            assertEquals(1, bridge.requestCalls.get())
            assertTrue(ServiceBootLogger.snapshotEvents().any { it.event == "auth_deduped" })
            assertEquals(1, servicePort.bindCount.get())
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun callbackLost_thenForegroundResumeRecheck_bindsExactlyOnceAndRecordsRecoveryEvent() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        // 首次点击授权时丢回调且当时还未授好
        bridge.onRequestPermission = { _ -> }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val servicePort = CountingPrivilegedServicePort()
        val pm = createPermissionManager(scope, servicePort)
        try {
            val firstGranted = pm.requestRemoteAccess()
            assertFalse(firstGranted)
            assertFalse(pm.isGranting.value)
            assertEquals(0, servicePort.bindCount.get())
            val firstAttemptId = ServiceBootLogger.lastAuthAttempt.value?.attemptId
            assertNotNull(firstAttemptId)

            // 用户在 Shizuku 界面批准后切回前台，触发 onResume
            bridge.granted = true
            val fakeOwner = mockk<LifecycleOwner>(relaxed = true)
            pm.onResume(fakeOwner)
            // 连续重复触发一次 onResume，依然只能绑定一次
            clockMs.addAndGet(500L)
            pm.onResume(fakeOwner)

            assertEquals(1, servicePort.bindCount.get())
            val events = ServiceBootLogger.snapshotEvents()
            assertTrue(events.any { it.event == "auth_foreground_recheck" })
            val recovered = events.lastOrNull { it.event == "auth_recovered" }
            assertNotNull(recovered)
            assertEquals("RECOVERED", recovered?.outcome)
            assertEquals("foreground_recheck", recovered?.evidence?.get("recoveryTrigger"))
            assertEquals(firstAttemptId, recovered?.evidence?.get("previousAttemptId"))
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun foregroundRecheckBindsFirst_thenLateAuthCallbackArrives_stillBindsOnlyOnce() = runBlocking {
        bridge.binderAlive = true
        bridge.granted = false
        val codeGate = CompletableDeferred<Int>()
        // 使用较长超时，确保前台复查发生在授权回调仍未到达的竞态窗口内
        ShizukuManager.installTestBridge(
            bridge = bridge,
            timeoutMs = 2_000L,
            clockMs = { clockMs.get() },
        )
        bridge.onRequestPermission = { code ->
            codeGate.complete(code)
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val servicePort = CountingPrivilegedServicePort()
        val pm = createPermissionManager(scope, servicePort)
        try {
            val pendingAuth = async(Dispatchers.Default) { pm.requestRemoteAccess() }
            val requestCode = codeGate.await()

            // 回调迟迟未到，但系统实际已授权且用户切回前台，触发 onResume 先完成第 1 次 bind
            bridge.granted = true
            val fakeOwner = mockk<LifecycleOwner>(relaxed = true)
            pm.onResume(fakeOwner)
            assertEquals(1, servicePort.bindCount.get())

            // 随后迟到的 Shizuku 授权回调到达，触发状态通知与协程返回，绝不能触发第 2 次 bind
            bridge.deliverPermissionResult(requestCode, PackageManager.PERMISSION_GRANTED)
            assertTrue(pendingAuth.await())
            assertFalse(pm.isGranting.value)
            assertEquals(1, servicePort.bindCount.get())
            assertEquals(0, bridge.activePermissionListeners.size)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun bootLogger_degradesToInternalDirAndBoundedMemoryWithoutThrowing_andRedactsSecrets() {
        // 1. 外部目录不可写（同名普通文件占用）-> 自动降级到内部目录
        val blockedExternal = File(tempDir, "blocked_ext").apply { writeText("not a dir") }
        val internalDir = File(tempDir, "internal_fallback")
        ServiceBootLogger.resetForTest(
            externalDebugDir = blockedExternal,
            internalFallbackDir = internalDir,
            clockMs = { clockMs.get() },
        )

        ServiceBootLogger.event("SHIZUKU_PROCESS_CONNECTED", "token=raw-spawn-token-99887766")
        ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_ended",
            outcome = "FAILED",
            errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
            evidence = mapOf(
                "pingOk" to "false",
                "token" to "secret-shizuku-token-123456",
                "note" to "uid=100234567 bearer abcdefghijklmno",
            ),
            critical = true,
        )

        val status = ServiceBootLogger.diagnosticStatus()
        assertTrue(status.storageDegraded)
        assertEquals(ServiceBootLogger.StorageTier.INTERNAL_FALLBACK, status.storageTier)
        val files = ServiceBootLogger.diagnosticFiles()
        assertTrue(files.any { it.parentFile?.absolutePath == internalDir.absolutePath })
        val content = files.joinToString("\n") { it.readText() }
        assertFalse(content.contains("raw-spawn-token-99887766"))
        assertFalse(content.contains("secret-shizuku-token"))
        assertFalse(content.contains("100234567"))

        // 2. 外部与内部目录全不可写 -> 降级到有界内存环，关键错误事件优先保底不丢
        val blockedInternal = File(tempDir, "blocked_int").apply { writeText("not a dir") }
        ServiceBootLogger.resetForTest(
            externalDebugDir = blockedExternal,
            internalFallbackDir = blockedInternal,
            clockMs = { clockMs.get() },
            maxMemoryEvents = 16,
        )
        ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_ended",
            outcome = "FAILED",
            errorCode = AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT,
            critical = true,
        )
        repeat(30) { idx ->
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "permission_checked",
                outcome = "STARTED",
                evidence = mapOf("tick" to idx.toString()),
                critical = false,
            )
        }
        val memStatus = ServiceBootLogger.diagnosticStatus()
        assertTrue(memStatus.storageDegraded)
        assertEquals(ServiceBootLogger.StorageTier.MEMORY_ONLY, memStatus.storageTier)
        assertTrue(memStatus.droppedCount > 0)
        assertTrue(
            ServiceBootLogger.snapshotEvents().any {
                it.errorCode == AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT
            },
        )
    }

    private fun createPermissionManager(
        scope: CoroutineScope,
        servicePort: PrivilegedServicePort,
    ): PermissionManager {
        val context = mockk<Context>(relaxed = true)
        every { context.applicationContext } returns context
        val settings = mockk<AppSettingsManager>(relaxed = true)
        every { settings.startupBackend } returns MutableStateFlow(RemoteBackend.SHIZUKU)
        every { settings.skipShizukuCheck } returns MutableStateFlow(false)
        every { settings.shizukuLaunchPackage } returns MutableStateFlow("moe.shizuku.privileged.api")
        return PermissionManager(
            context = context,
            appSettings = settings,
            servicePort = servicePort,
            accessPort = RemoteAccessCoordinator,
            coroutineScope = scope,
            observeProcessLifecycle = false,
            clockMs = { clockMs.get() },
            readSystemPermissionsFn = { SystemPermissionState() },
            abiBlockedFn = { false },
        )
    }

    private class CountingPrivilegedServicePort : PrivilegedServicePort {
        private val _serviceState = MutableStateFlow(PrivilegedServiceState.Disconnected)
        override val serviceState: StateFlow<PrivilegedServiceState> = _serviceState.asStateFlow()
        override val currentBackend: RemoteBackend? = RemoteBackend.SHIZUKU
        val bindCount = AtomicInteger(0)

        override fun bind(force: Boolean) {
            bindCount.incrementAndGet()
            // 故意保持 Disconnected 一小会儿（模拟异步绑定尚未切换 Connecting），专门压测 PermissionManager 不重复触发 bind()
        }

        override fun unbind() {
            _serviceState.value = PrivilegedServiceState.Disconnected
        }

        override fun serviceOrNull(): RemoteService? = null
        override suspend fun <R> useService(action: suspend (RemoteService) -> R): R = error("unused")
        override suspend fun connect(): ServiceConnectResult = ServiceConnectResult.Connected
        override suspend fun <R> callOrRestart(
            service: RemoteService,
            call: String,
            timeoutMs: Long,
            block: (RemoteService) -> R,
        ): R = error("unused")
    }

    private class FakeRootBackend : RemoteAccessPermissionBackend {
        override val backend: RemoteBackend = RemoteBackend.ROOT
        override fun isAvailable(): Boolean = false
        override fun isGranted(): Boolean = false
        override suspend fun requestPermission(): Boolean = false
        override fun addStateListener(listener: RemoteAccessStateListener) = Unit
        override fun removeStateListener(listener: RemoteAccessStateListener) = Unit
    }

    private class FakeShizukuBridge : ShizukuManager.ShizukuBridge {
        @Volatile var binderAlive: Boolean = false
        @Volatile var granted: Boolean = false
        @Volatile var preV11: Boolean = false
        @Volatile var uidValue: Int = 2000
        val requestCalls = AtomicInteger(0)
        val activePermissionListeners = CopyOnWriteArrayList<Shizuku.OnRequestPermissionResultListener>()
        val binderReceivedListeners = CopyOnWriteArrayList<Shizuku.OnBinderReceivedListener>()
        val binderDeadListeners = CopyOnWriteArrayList<Shizuku.OnBinderDeadListener>()
        var onRequestPermission: (Int) -> Unit = {}

        override fun initSui(packageName: String) = Unit
        override fun pingBinder(): Boolean = binderAlive
        override fun getUid(): Int = uidValue
        override fun checkSelfPermission(): Int =
            if (granted) PackageManager.PERMISSION_GRANTED else PackageManager.PERMISSION_DENIED
        override fun isPreV11(): Boolean = preV11
        override fun requestPermission(requestCode: Int) {
            requestCalls.incrementAndGet()
            onRequestPermission(requestCode)
        }
        override fun addRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener) {
            activePermissionListeners += listener
        }
        override fun removeRequestPermissionResultListener(listener: Shizuku.OnRequestPermissionResultListener) {
            activePermissionListeners -= listener
        }
        override fun addBinderReceivedListenerSticky(listener: Shizuku.OnBinderReceivedListener) {
            binderReceivedListeners += listener
            if (binderAlive) listener.onBinderReceived()
        }
        override fun addBinderDeadListener(listener: Shizuku.OnBinderDeadListener) {
            binderDeadListeners += listener
        }

        fun deliverPermissionResult(requestCode: Int, result: Int) {
            activePermissionListeners.toList().forEach { it.onRequestPermissionResult(requestCode, result) }
        }

        fun deliverBinderDead() {
            binderDeadListeners.toList().forEach { it.onBinderDead() }
        }
    }
}
