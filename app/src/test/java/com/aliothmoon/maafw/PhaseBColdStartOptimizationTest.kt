package com.aliothmoon.maafw

import android.content.Context
import android.content.SharedPreferences
import com.aliothmoon.maafw.capability.CapabilityContext
import com.aliothmoon.maafw.capability.CapabilityRegistry
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.map.IslandMapRepository
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.mcp.McpForegroundBridge
import com.aliothmoon.maafw.mcp.McpServerManager
import com.aliothmoon.maafw.mcp.McpSettingsStore
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.ServiceConnectResult
import com.aliothmoon.maafw.privileged.VirtualDisplayIdTracker
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.security.CredentialCipherBackend
import com.aliothmoon.maafw.settings.AppSettings
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.stats.FishProfitEstimator
import io.mockk.mockk
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import kotlin.io.path.createTempDirectory
import kotlin.time.Duration.Companion.seconds
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.emptyFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Phase B Android 冷启动与运行时性能根治回归单测：
 * 1. [McpServerManager] 惰性 provider 在关闭态零触发 62 工具 [CapabilityRegistry] 构造；
 * 2. [AppSettingsManager] 字段差异增量更新与 `wakeCredential` 密文缓存（改无关设置零 Keystore 解密）；
 * 3. [VirtualDisplayIdTracker] 统一单一 AIDL 轮询源与观察方引用计数启停；
 * 4. [IslandMapViewModel] `autoLoadOnInit = false` 构造期零刷盘与 `ensureLoaded()` 幂等防双刷；
 * 5. [FishProfitEstimator.cachedOrEmpty] 纯内存读取零 I/O。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseBColdStartOptimizationTest {

    @Test
    fun `McpServerManager lazy providers stay uninitialized while MCP is disabled`() = runTest {
        val prefs = InMemoryPrefs()
        val store = McpSettingsStore(
            prefs = prefs,
            defaultEnabled = false,
            cipher = CredentialCipher.inMemoryForTest(),
        )
        val registryBuilds = AtomicInteger(0)
        val contextBuilds = AtomicInteger(0)
        val fgs = object : McpForegroundBridge {
            override fun startForeground(): Boolean = true
            override fun stopForeground() = Unit
        }

        val manager = McpServerManager(
            settingsStore = store,
            registryProvider = {
                registryBuilds.incrementAndGet()
                CapabilityRegistry(tools = emptyList(), resources = emptyList())
            },
            capabilityContextProvider = {
                contextBuilds.incrementAndGet()
                mockk<CapabilityContext>(relaxed = true)
            },
            appScope = backgroundScope,
            appVersion = "test",
            foregroundBridge = fgs,
            lanAddressProvider = { emptyList() },
            logInfo = {},
            logWarn = { _, _ -> },
        )

        manager.syncNow()
        assertFalse(manager.runtimeState.value.running)
        assertEquals("MCP 关闭态绝不能实例化 CapabilityRegistry", 0, registryBuilds.get())
        assertEquals("MCP 关闭态绝不能实例化 CapabilityContext", 0, contextBuilds.get())
        manager.shutdownRuntime()
    }

    @Test
    fun `AppSettingsManager skips Keystore wakeCredential decryption when unrelated settings change`() = runTest {
        val decryptCalls = AtomicInteger(0)
        val countingCipher = CredentialCipher(
            object : CredentialCipherBackend {
                override fun encrypt(plaintext: String): String = "cipher:$plaintext"
                override fun decrypt(ciphertext: String): String {
                    decryptCalls.incrementAndGet()
                    return ciphertext.removePrefix("cipher:")
                }
            },
        )
        val encPin1 = countingCipher.encrypt("1234")
        val encPin2 = countingCipher.encrypt("5678")
        val dummyContext = mockk<Context>(relaxed = true)

        val settingsFlow = MutableSharedFlow<AppSettings>(replay = 1)
        val manager = AppSettingsManager(
            context = dummyContext,
            credentialCipher = countingCipher,
            scope = backgroundScope,
            settingsFlowOverride = settingsFlow,
        )

        val initial = AppSettings(wakeCredential = encPin1, debugMode = "false", autoCheckUpdate = "true")
        manager.applySnapshotToFlows(initial, allowSelfHeal = false)
        assertEquals("1234", manager.wakeCredential.value)
        assertEquals(1, decryptCalls.get())

        // 连续改动 5 项无关设置：各字段必须准确更新，但 wakeCredential 密文未变，Keystore 解密次数严格保持 1
        manager.applySnapshotToFlows(initial.copy(debugMode = "true"), allowSelfHeal = false)
        manager.applySnapshotToFlows(initial.copy(debugMode = "true", autoCheckUpdate = "false"), allowSelfHeal = false)
        manager.applySnapshotToFlows(initial.copy(debugMode = "true", autoCheckUpdate = "false", wallpaperBlur = "40"), allowSelfHeal = false)
        manager.applySnapshotToFlows(initial.copy(debugMode = "true", autoCheckUpdate = "false", wallpaperBlur = "40", fishDetLutEnabled = "true"), allowSelfHeal = false)
        manager.applySnapshotToFlows(initial.copy(debugMode = "true", autoCheckUpdate = "false", wallpaperBlur = "40", fishDetLutEnabled = "true", autoFetchAnnouncements = "true"), allowSelfHeal = false)

        assertTrue(manager.debugMode.value)
        assertFalse(manager.autoCheckUpdate.value)
        assertEquals(40, manager.wallpaper.value.blur)
        assertTrue(manager.fishDetLutEnabled.value)
        assertTrue(manager.autoFetchAnnouncements.value)
        assertEquals("1234", manager.wakeCredential.value)
        assertEquals("修改无关设置不得重复调用 Keystore AES 解密", 1, decryptCalls.get())

        // 仅当 wakeCredential 密文真实变化时才再次触发解密
        manager.applySnapshotToFlows(
            initial.copy(wakeCredential = encPin2, debugMode = "true"),
            allowSelfHeal = false,
        )
        assertEquals("5678", manager.wakeCredential.value)
        assertEquals(2, decryptCalls.get())

        // 清空凭据归零且不触发多余解密
        manager.applySnapshotToFlows(
            initial.copy(wakeCredential = "", debugMode = "true"),
            allowSelfHeal = false,
        )
        assertEquals("", manager.wakeCredential.value)
        assertEquals(2, decryptCalls.get())
    }

    @Test
    fun `VirtualDisplayIdTracker coalesces multiple owners into one polling loop and clears on disconnect`() = runTest {
        val aidlCalls = AtomicInteger(0)
        val returnedDisplayId = AtomicInteger(42)
        val serviceStateFlow = MutableStateFlow<PrivilegedServiceState>(PrivilegedServiceState.Connected)
        val servicePort = object : PrivilegedServicePort {
            override val serviceState: StateFlow<PrivilegedServiceState> = serviceStateFlow
            override fun bind(force: Boolean) = Unit
            override fun unbind() = Unit
            override val currentBackend: RemoteBackend = RemoteBackend.SHIZUKU
            override fun serviceOrNull(): RemoteService? = null
            override suspend fun <R> useService(action: suspend (RemoteService) -> R): R =
                error("unused in tracker test")
            override suspend fun connect(): ServiceConnectResult = ServiceConnectResult.Connected
            override suspend fun <R> callOrRestart(
                service: RemoteService,
                call: String,
                timeoutMs: Long,
                block: (RemoteService) -> R,
            ): R = block(service)
        }
        val runnerStateFlow = MutableStateFlow(RunnerState())
        val runnerPort = object : RunnerPort {
            override val state: StateFlow<RunnerState> = runnerStateFlow
            override val events: Flow<RunnerEventEnvelope> = emptyFlow()
            override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult =
                RunnerCommandResult.Accepted
            override suspend fun stop(): RunnerCommandResult = RunnerCommandResult.Accepted
        }
        val backendFlow = MutableStateFlow(RemoteBackend.SHIZUKU)

        val tracker = VirtualDisplayIdTracker(
            servicePort = servicePort,
            startupBackend = backendFlow,
            runnerPort = runnerPort,
            scope = backgroundScope,
            pollIntervalMs = 1_000L,
            callTimeout = 2.seconds,
            isShuttingDown = { false },
            queryDisplayId = {
                aidlCalls.incrementAndGet()
                returnedDisplayId.get()
            },
        )
        tracker.start()
        runCurrent()

        // 无观察方时仅做一次连接后同步，不空转轮询
        assertEquals(42, tracker.activeDisplayId.value)
        val callsAfterInitialSync = aidlCalls.get()
        advanceTimeBy(5_000L)
        runCurrent()
        assertEquals("无轮询观察方时不得持续空转 AIDL", callsAfterInitialSync, aidlCalls.get())

        // 无观察方时任务阶段变化（如 Idle -> Running）应精准触发恰好 1 次单次同步以刷新最新虚拟屏 ID
        returnedDisplayId.set(77)
        runnerStateFlow.value = RunnerState(phase = RunnerPhase.Running)
        runCurrent()
        assertEquals("任务阶段变更应同步最新虚拟屏 ID", 77, tracker.activeDisplayId.value)
        assertEquals("单次同步不应触发多于 1 次 AIDL 调用", callsAfterInitialSync + 1, aidlCalls.get())
        advanceTimeBy(5_000L)
        runCurrent()
        assertEquals("阶段单次同步后仍不得空转轮询", callsAfterInitialSync + 1, aidlCalls.get())
        returnedDisplayId.set(42)

        // 两个观察方同时登记：全进程仍只跑 1 条 1000ms 轮询协程，不会翻倍
        tracker.setPollingRequired(VirtualDisplayIdTracker.OWNER_APP_ROOT, true)
        tracker.setPollingRequired(VirtualDisplayIdTracker.OWNER_FLOATING_MINIMAP, true)
        runCurrent()
        val beforeWindow = aidlCalls.get()
        advanceTimeBy(2_500L)
        runCurrent()
        val pollsIn2500Ms = aidlCalls.get() - beforeWindow
        assertTrue("2.5s 窗口内单条 1s 轮询应为 2~3 次，实际=$pollsIn2500Ms", pollsIn2500Ms in 2..3)

        // 注销一个观察方仍保持轮询，全部注销后停止
        tracker.setPollingRequired(VirtualDisplayIdTracker.OWNER_APP_ROOT, false)
        tracker.setPollingRequired(VirtualDisplayIdTracker.OWNER_FLOATING_MINIMAP, false)
        runCurrent()
        val afterRelease = aidlCalls.get()
        advanceTimeBy(5_000L)
        runCurrent()
        assertEquals("全部观察方释放后不得继续轮询", afterRelease, aidlCalls.get())

        // 切无障碍模式立即归零 DISPLAY_NONE
        backendFlow.value = RemoteBackend.ACCESSIBILITY
        runCurrent()
        assertEquals(DefaultDisplayConfig.DISPLAY_NONE, tracker.activeDisplayId.value)
        tracker.stopForTest()
    }

    @Test
    fun `IslandMapViewModel with autoLoadOnInit false avoids cold-start disk scan and ensureLoaded deduplicates`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        Dispatchers.setMain(dispatcher)
        val rootDir = createTempDirectory("island-lazy-test").toFile()
        try {
            val repo = IslandMapRepository(piRootProvider = { rootDir })
            val vm = IslandMapViewModel(
                repository = repo,
                ioDispatcher = dispatcher,
                autoLoadOnInit = false,
            )
            advanceUntilIdle()
            assertEquals("构造期关闭 autoLoadOnInit 时不应触发加载", 0L, vm.uiState.value.publishedGeneration)

            vm.ensureLoaded(projectReady = true)
            advanceUntilIdle()
            val genAfterFirst = vm.uiState.value.publishedGeneration
            assertTrue("首次 ensureLoaded 应完成一次加载", genAfterFirst > 0L)

            // 再次调用 ensureLoaded 不应重复刷盘递增 publishedGeneration
            vm.ensureLoaded(projectReady = true)
            advanceUntilIdle()
            assertEquals("重复 ensureLoaded 不得触发二次刷盘", genAfterFirst, vm.uiState.value.publishedGeneration)
        } finally {
            Dispatchers.resetMain()
            rootDir.deleteRecursively()
        }
    }

    @Test
    fun `IslandMapViewModel ensureLoaded with preferredIslandId survives immediate follow-up ensureLoaded`() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        Dispatchers.setMain(dispatcher)
        val rootDir = createTempDirectory("island-preferred-test").toFile()
        try {
            val repo = IslandMapRepository(piRootProvider = { rootDir })
            val dirA = checkNotNull(repo.islandDirOrNull("island_a")).apply { mkdirs() }
            val dirB = checkNotNull(repo.islandDirOrNull("island_b")).apply { mkdirs() }
            File(dirA, IslandMapRepository.FILE_PANO_META)
                .writeText("""{"island_id":"island_a","display_name":"Island A","updated_at":200}""")
            File(dirB, IslandMapRepository.FILE_PANO_META)
                .writeText("""{"island_id":"island_b","display_name":"Island B","updated_at":100}""")

            val vm = IslandMapViewModel(
                repository = repo,
                ioDispatcher = dispatcher,
                autoLoadOnInit = false,
            )
            // 模拟浮窗展开非首岛：首次带 preferredIslandId 进入后，重组消费 pendingId 紧接无参 ensureLoaded
            vm.ensureLoaded(projectReady = true, preferredIslandId = "island_b")
            vm.ensureLoaded(projectReady = true)
            advanceUntilIdle()

            assertEquals("必须保留目标岛而非回退首岛", "island_b", vm.uiState.value.selectedIslandId)
            assertEquals(2, vm.uiState.value.islands.size)
        } finally {
            Dispatchers.resetMain()
            rootDir.deleteRecursively()
        }
    }

    @Test
    fun `AppSettingsManager retries wakeCredential decryption after transient Keystore failure`() = runTest {
        val shouldFail = AtomicInteger(1)
        val decryptCalls = AtomicInteger(0)
        val fakeBackend = object : CredentialCipherBackend {
            override fun encrypt(plaintext: String): String = "cipher:$plaintext"
            override fun decrypt(ciphertext: String): String {
                decryptCalls.incrementAndGet()
                if (shouldFail.get() > 0) {
                    throw IllegalStateException("transient keystore failure")
                }
                return ciphertext.removePrefix("cipher:")
            }
        }
        val cipher = CredentialCipher(fakeBackend)
        val encPin = cipher.encrypt("9527")
        val mockContext = mockk<Context>(relaxed = true)
        val settingsFlow = MutableSharedFlow<AppSettings>(replay = 1)
        val manager = AppSettingsManager(
            context = mockContext,
            credentialCipher = cipher,
            scope = backgroundScope,
            settingsFlowOverride = settingsFlow,
        )
        val snapshot = AppSettings(wakeCredential = encPin)

        // 首次遇到瞬态 Keystore 异常：回退空串，但不得永久锁死 cachedWakeCiphertext
        manager.applySnapshotToFlows(snapshot, allowSelfHeal = false)
        assertEquals("", manager.wakeCredential.value)
        assertEquals(1, decryptCalls.get())

        // Keystore 恢复后，下一次快照应自动重试解密并恢复明文
        shouldFail.set(0)
        manager.applySnapshotToFlows(snapshot.copy(debugMode = "true"), allowSelfHeal = false)
        assertEquals("9527", manager.wakeCredential.value)
        assertEquals(2, decryptCalls.get())
    }

    @Test
    fun `FishProfitEstimator cachedOrEmpty returns EMPTY without disk I_O when cache is cold`() {
        FishProfitEstimator.clearAssetCacheForTest()
        assertEquals(0, FishProfitEstimator.cachedOrEmpty().catalogSize)
    }

    private class InMemoryPrefs : SharedPreferences {
        private val map = LinkedHashMap<String, Any?>()
        override fun getAll(): MutableMap<String, *> = LinkedHashMap(map)
        override fun getString(key: String?, defValue: String?): String? = map[key] as? String ?: defValue
        override fun getStringSet(key: String?, defValues: MutableSet<String>?): MutableSet<String>? = defValues
        override fun getInt(key: String?, defValue: Int): Int = map[key] as? Int ?: defValue
        override fun getLong(key: String?, defValue: Long): Long = map[key] as? Long ?: defValue
        override fun getFloat(key: String?, defValue: Float): Float = map[key] as? Float ?: defValue
        override fun getBoolean(key: String?, defValue: Boolean): Boolean = map[key] as? Boolean ?: defValue
        override fun contains(key: String?): Boolean = map.containsKey(key)
        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val pending = LinkedHashMap<String, Any?>()
            private var cleared = false
            override fun putString(key: String?, value: String?) = apply { if (key != null) pending[key] = value }
            override fun putStringSet(key: String?, values: MutableSet<String>?) = this
            override fun putInt(key: String?, value: Int) = apply { if (key != null) pending[key] = value }
            override fun putLong(key: String?, value: Long) = apply { if (key != null) pending[key] = value }
            override fun putFloat(key: String?, value: Float) = apply { if (key != null) pending[key] = value }
            override fun putBoolean(key: String?, value: Boolean) = apply { if (key != null) pending[key] = value }
            override fun remove(key: String?) = apply { if (key != null) pending[key] = null }
            override fun clear() = apply { cleared = true }
            override fun commit(): Boolean {
                if (cleared) map.clear()
                for ((k, v) in pending) {
                    if (v == null) map.remove(k) else map[k] = v
                }
                return true
            }
            override fun apply() { commit() }
        }
        override fun registerOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
    }
}
