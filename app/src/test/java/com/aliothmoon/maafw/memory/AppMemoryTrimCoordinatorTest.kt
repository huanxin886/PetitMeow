package com.aliothmoon.maafw.memory

import android.content.ComponentCallbacks2
import android.graphics.Bitmap
import android.os.DeadObjectException
import android.os.IBinder
import android.os.RemoteException
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.capability.CapabilityOcrMaaLibrary
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import com.aliothmoon.maafw.telemetry.SentryTelemetryRuntime
import com.aliothmoon.maafw.ui.settings.ContributorEntry
import com.aliothmoon.maafw.ui.settings.ContributorsRepository
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import io.sentry.SentryLevel
import kotlinx.coroutines.runBlocking
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

@Suppress("DEPRECATION")
class AppMemoryTrimCoordinatorTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `classifyMemoryTrimLevel maps all 7 Android trim levels accurately without UI_HIDDEN pitfall`() {
        // 重点防坑：TRIM_MEMORY_RUNNING_CRITICAL(15) < TRIM_MEMORY_UI_HIDDEN(20)，切后台绝不能误判为 CRITICAL
        assertEquals(MemoryTrimTier.LIGHT, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN))
        assertEquals(MemoryTrimTier.LIGHT, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE))

        assertEquals(MemoryTrimTier.MODERATE, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW))
        assertEquals(MemoryTrimTier.MODERATE, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND))
        assertEquals(MemoryTrimTier.MODERATE, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_MODERATE))

        assertEquals(MemoryTrimTier.CRITICAL, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL))
        assertEquals(MemoryTrimTier.CRITICAL, classifyMemoryTrimLevel(ComponentCallbacks2.TRIM_MEMORY_COMPLETE))

        // 边界值校验
        assertEquals(MemoryTrimTier.NONE, classifyMemoryTrimLevel(-1))
        assertEquals(MemoryTrimTier.NONE, classifyMemoryTrimLevel(0))
        assertEquals(MemoryTrimTier.NONE, classifyMemoryTrimLevel(4))
        assertEquals(MemoryTrimTier.LIGHT, classifyMemoryTrimLevel(25))
        assertEquals(MemoryTrimTier.LIGHT, classifyMemoryTrimLevel(39))
        assertEquals(MemoryTrimTier.MODERATE, classifyMemoryTrimLevel(50))
        assertEquals(MemoryTrimTier.MODERATE, classifyMemoryTrimLevel(79))
        assertEquals(MemoryTrimTier.CRITICAL, classifyMemoryTrimLevel(100))
    }

    @Test
    fun `NONE tier below threshold triggers no cleanup and no remote dispatch`() {
        val calls = mutableListOf<String>()
        val coordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = { calls += "app_icon" },
            clearPiIconCache = { calls += "pi_icon" },
            clearAvatarCache = { calls += "avatar" },
            invalidateOfflineOcr = { calls += "ocr" },
            dispatchRemoteTrimMemory = { calls += "remote:$it" },
            onStepFailure = { step, _ -> calls += "err:$step" },
            onTrimHandled = { _, _ -> calls += "handled" },
        )

        assertEquals(MemoryTrimTier.NONE, coordinator.onTrimMemory(0))
        assertEquals(MemoryTrimTier.NONE, coordinator.onTrimMemory(4))
        assertTrue(calls.isEmpty())
    }

    @Test
    fun `LIGHT tier clears icon and avatar caches and dispatches remote without invalidating offline OCR`() {
        val ocrEngine = mockk<OfflineOcrEngine>(relaxed = true)
        val remoteLevels = mutableListOf<Int>()
        val appIconCalls = AtomicInteger(0)
        val piIconCalls = AtomicInteger(0)
        val avatarCalls = AtomicInteger(0)

        val coordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = { appIconCalls.incrementAndGet() },
            clearPiIconCache = { piIconCalls.incrementAndGet() },
            clearAvatarCache = { avatarCalls.incrementAndGet() },
            invalidateOfflineOcr = { ocrEngine.invalidate() },
            dispatchRemoteTrimMemory = { remoteLevels += it },
            onStepFailure = { step, err -> throw AssertionError("unexpected failure at $step", err) },
            onTrimHandled = { _, _ -> },
        )

        assertEquals(MemoryTrimTier.LIGHT, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN))
        assertEquals(MemoryTrimTier.LIGHT, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE))

        assertEquals(2, appIconCalls.get())
        assertEquals(2, piIconCalls.get())
        assertEquals(2, avatarCalls.get())
        assertEquals(
            listOf(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN, ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE),
            remoteLevels,
        )
        verify(exactly = 0) { ocrEngine.invalidate() }
    }

    @Test
    fun `MODERATE and CRITICAL tiers invoke OfflineOcrEngine invalidate and forward raw level`() {
        val ocrEngine = mockk<OfflineOcrEngine>(relaxed = true)
        val remoteLevels = mutableListOf<Int>()
        val appIconCalls = AtomicInteger(0)
        val piIconCalls = AtomicInteger(0)
        val avatarCalls = AtomicInteger(0)

        val coordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = { appIconCalls.incrementAndGet() },
            clearPiIconCache = { piIconCalls.incrementAndGet() },
            clearAvatarCache = { avatarCalls.incrementAndGet() },
            invalidateOfflineOcr = { ocrEngine.invalidate() },
            dispatchRemoteTrimMemory = { remoteLevels += it },
            onStepFailure = { step, err -> throw AssertionError("unexpected failure at $step", err) },
            onTrimHandled = { _, _ -> },
        )

        assertEquals(MemoryTrimTier.MODERATE, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW))
        assertEquals(MemoryTrimTier.MODERATE, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND))
        assertEquals(MemoryTrimTier.MODERATE, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_MODERATE))
        assertEquals(MemoryTrimTier.CRITICAL, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL))
        assertEquals(MemoryTrimTier.CRITICAL, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE))
        assertEquals(MemoryTrimTier.CRITICAL, coordinator.onLowMemory())

        assertEquals(6, appIconCalls.get())
        assertEquals(6, piIconCalls.get())
        assertEquals(6, avatarCalls.get())
        verify(exactly = 6) { ocrEngine.invalidate() }
        assertEquals(
            listOf(
                ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW,
                ComponentCallbacks2.TRIM_MEMORY_BACKGROUND,
                ComponentCallbacks2.TRIM_MEMORY_MODERATE,
                ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL,
                ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
                ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
            ),
            remoteLevels,
        )
    }

    @Test
    fun `exception in one cleanup step never aborts remaining steps or escapes onTrimMemory`() {
        val executed = mutableListOf<String>()
        val failedSteps = mutableListOf<String>()

        val coordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = {
                executed += "app_icon"
                throw IllegalStateException("app icon boom")
            },
            clearPiIconCache = {
                executed += "pi_icon"
            },
            clearAvatarCache = {
                executed += "avatar"
                throw RuntimeException("avatar boom")
            },
            invalidateOfflineOcr = {
                executed += "ocr"
            },
            dispatchRemoteTrimMemory = { level ->
                executed += "remote:$level"
                throw DeadObjectException("remote gone")
            },
            onStepFailure = { step, _ -> failedSteps += step },
            onTrimHandled = { _, _ -> },
        )

        val tier = coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_MODERATE)

        assertEquals(MemoryTrimTier.MODERATE, tier)
        assertEquals(
            listOf("app_icon", "pi_icon", "avatar", "remote:${ComponentCallbacks2.TRIM_MEMORY_MODERATE}", "ocr"),
            executed,
        )
        assertEquals(listOf("app_icon_cache", "avatar_cache", "remote_trim_memory"), failedSteps)
    }

    @Test
    fun `RemoteServiceManager dispatchTrimMemory respects binder liveness and swallows IPC errors`() {
        val aliveBinder = mockk<IBinder>(relaxed = true) {
            every { isBinderAlive } returns true
        }
        val aliveService = mockk<RemoteService>(relaxed = true) {
            every { asBinder() } returns aliveBinder
        }
        assertTrue(
            RemoteServiceManager.dispatchTrimMemoryToService(
                service = aliveService,
                level = ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN,
            ),
        )
        verify(exactly = 1) { aliveService.trimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN) }

        val deadBinder = mockk<IBinder>(relaxed = true) {
            every { isBinderAlive } returns false
        }
        val deadService = mockk<RemoteService>(relaxed = true) {
            every { asBinder() } returns deadBinder
        }
        assertFalse(
            RemoteServiceManager.dispatchTrimMemoryToService(
                service = deadService,
                level = ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
            ),
        )
        verify(exactly = 0) { deadService.trimMemory(any()) }

        assertFalse(RemoteServiceManager.dispatchTrimMemoryToService(service = null, level = 80))

        val throwingService = mockk<RemoteService>(relaxed = true) {
            every { asBinder() } returns aliveBinder
            every { trimMemory(any()) } throws RemoteException("binder transaction failed")
        }
        assertFalse(
            RemoteServiceManager.dispatchTrimMemoryToService(
                service = throwingService,
                level = ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL,
            ),
        )

        // 未连接状态下调用 dispatchTrimMemory 严禁抛出异常或拉起绑定
        RemoteServiceManager.dispatchTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN)
        assertEquals(PrivilegedServiceState.Disconnected, RemoteServiceManager.serviceState.value)
    }

    @Test
    fun `OfflineOcrEngine invalidate waits serially behind in-flight recognize without tearing down active handles`() {
        val piRoot = tempFolder.newFolder("pi-ocr")
        File(piRoot, "resource").mkdirs()
        val cacheDir = tempFolder.newFolder("ocr-cache")
        val imageFile = File(tempFolder.newFolder("ocr-img"), "frame.png").apply {
            writeBytes(OfflineOcrEngine.buildSolidPng(16, 16))
        }

        val resPtr = mockk<Pointer>(relaxed = true)
        val ctrlPtr = mockk<Pointer>(relaxed = true)
        val taskerPtr = mockk<Pointer>(relaxed = true)
        val imgPtr = mockk<Pointer>(relaxed = true)
        val enteredReco = CountDownLatch(1)
        val allowRecoFinish = CountDownLatch(1)
        val destroyedDuringReco = AtomicBoolean(false)
        val recoFinished = AtomicBoolean(false)
        val events = CopyOnWriteArrayList<String>()

        val lib = mockk<CapabilityOcrMaaLibrary>(relaxed = true) {
            every { MaaResourceCreate() } returns resPtr
            every { MaaResourcePostBundle(resPtr, any()) } returns 1L
            every { MaaResourceWait(resPtr, 1L) } returns com.aliothmoon.maafw.maa.MaaStatus.SUCCEEDED
            every { MaaDbgControllerCreate(any()) } returns ctrlPtr
            every { MaaControllerPostConnection(ctrlPtr) } returns 2L
            every { MaaControllerWait(ctrlPtr, 2L) } returns com.aliothmoon.maafw.maa.MaaStatus.SUCCEEDED
            every { MaaTaskerCreate() } returns taskerPtr
            every { MaaTaskerBindResource(taskerPtr, resPtr) } returns 1.toByte()
            every { MaaTaskerBindController(taskerPtr, ctrlPtr) } returns 1.toByte()
            every { MaaTaskerInited(taskerPtr) } returns 1.toByte()
            every { MaaImageBufferCreate() } returns imgPtr
            every { MaaStringBufferCreate() } returns null
            every { MaaRectCreate() } returns null
            every { MaaTaskerPostRecognition(taskerPtr, "OCR", any(), imgPtr) } answers {
                enteredReco.countDown()
                allowRecoFinish.await(3, TimeUnit.SECONDS)
                events += "reco_done"
                recoFinished.set(true)
                // 返回 INVALID_ID(0L) 以在纯 JVM 下绕开 Android JNA ByReference 原生内存分配，同时走完锁内 finally 清理
                0L
            }
            every { MaaTaskerDestroy(taskerPtr) } answers {
                if (!recoFinished.get()) destroyedDuringReco.set(true)
                events += "destroy_tasker"
            }
            every { MaaControllerDestroy(ctrlPtr) } answers { events += "destroy_ctrl" }
            every { MaaResourceDestroy(resPtr) } answers { events += "destroy_res" }
        }

        val engine = OfflineOcrEngine(
            piRootProvider = { piRoot },
            cacheDirProvider = { cacheDir },
            libraryLoader = { lib },
            encodedImageSetter = { _, _, _ -> true },
        )

        var recoErrorMessage: String? = null
        val recoThread = Thread {
            val res = runBlocking { engine.recognize(imageFile.absolutePath) }
            recoErrorMessage = res.exceptionOrNull()?.message
        }.apply { start() }

        assertTrue("OCR should enter recognition lock", enteredReco.await(3, TimeUnit.SECONDS))

        val invalidateCompleted = CountDownLatch(1)
        val invalidateThread = Thread {
            engine.invalidate()
            invalidateCompleted.countDown()
        }.apply { start() }

        // invalidate 必须被锁阻塞等待进行中的 recognize，绝不中途销毁句柄
        assertFalse(invalidateCompleted.await(80, TimeUnit.MILLISECONDS))
        assertFalse(destroyedDuringReco.get())

        allowRecoFinish.countDown()
        recoThread.join(3_000)
        assertTrue(invalidateCompleted.await(3, TimeUnit.SECONDS))
        invalidateThread.join(3_000)

        assertEquals("MaaTaskerPostRecognition rejected request", recoErrorMessage)
        assertFalse(destroyedDuringReco.get())
        assertEquals(listOf("reco_done", "destroy_tasker", "destroy_ctrl", "destroy_res"), events.toList())
    }

    @Test
    fun `ContributorsRepository clearMemoryCache evicts cached avatar bitmap`() = runBlocking {
        val cacheDir = tempFolder.newFolder("contributors-cache")
        val avatarBitmap = mockk<Bitmap>(relaxed = true)
        val entry = ContributorEntry(
            login = "alice",
            avatarUrl = "https://avatars.githubusercontent.com/u/1",
            htmlUrl = "https://github.com/alice",
        )
        val repo = ContributorsRepository(
            cacheRootDir = cacheDir,
            okHttpClient = OkHttpClient(),
            bundledAssetOpener = { null },
            avatarDecoder = { avatarBitmap },
        )
        // 预先在磁盘放好头像字节，避免触发网络请求，仅验证内存 LRU 清理
        val avatarsDir = File(cacheDir, ContributorsRepository.AVATARS_SUBDIR).apply { mkdirs() }
        val keyHash = io.github.huanxin886.petitmeow.core.crypto.sha256Hex("alice")
        File(avatarsDir, "$keyHash.img").writeBytes(byteArrayOf(1, 2, 3, 4))

        assertNotNull(repo.loadAvatar(entry))
        assertNotNull(repo.getCachedAvatar("alice"))

        repo.clearMemoryCache()
        assertNull(repo.getCachedAvatar("alice"))
    }

    @Test
    fun `onTrimMemory never instantiates lazy ContributorsRepository or OfflineOcrEngine when uncreated`() {
        ContributorsRepository.clearActiveInstanceForTest()
        OfflineOcrEngine.clearActiveInstanceForTest()

        val defaultCoordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = {},
            clearPiIconCache = {},
            dispatchRemoteTrimMemory = {},
            onStepFailure = { step, err -> throw AssertionError("unexpected failure at $step", err) },
            onTrimHandled = { _, _ -> },
        )

        assertFalse(ContributorsRepository.clearActiveMemoryCacheIfCreated())
        assertNull(OfflineOcrEngine.activeInstanceIfCreated())

        // 依次触发 UI_HIDDEN / BACKGROUND / COMPLETE：均不得反向创建任何惰性实例
        assertEquals(MemoryTrimTier.LIGHT, defaultCoordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN))
        assertEquals(MemoryTrimTier.MODERATE, defaultCoordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND))
        assertEquals(MemoryTrimTier.CRITICAL, defaultCoordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE))

        assertFalse("ContributorsRepository must remain uncreated", ContributorsRepository.clearActiveMemoryCacheIfCreated())
        assertNull("OfflineOcrEngine must remain uncreated", OfflineOcrEngine.activeInstanceIfCreated())
    }

    @Test
    fun `onMemoryPressure triggers only on MODERATE and CRITICAL, skips LIGHT, and isolates failures`() {
        val pressureEvents = mutableListOf<Pair<Int, MemoryTrimTier>>()
        val failedSteps = mutableListOf<String>()

        val coordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = {},
            clearPiIconCache = {},
            clearAvatarCache = {},
            invalidateOfflineOcr = {},
            dispatchRemoteTrimMemory = {},
            onStepFailure = { step, _ -> failedSteps += step },
            onTrimHandled = { _, _ -> },
            onMemoryPressure = { level, tier -> pressureEvents += level to tier },
        )

        assertEquals(MemoryTrimTier.NONE, coordinator.onTrimMemory(0))
        assertEquals(MemoryTrimTier.LIGHT, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN))
        assertEquals(MemoryTrimTier.LIGHT, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE))
        assertTrue("LIGHT/NONE tiers must not trigger onMemoryPressure", pressureEvents.isEmpty())

        assertEquals(MemoryTrimTier.MODERATE, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW))
        assertEquals(MemoryTrimTier.MODERATE, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND))
        assertEquals(MemoryTrimTier.CRITICAL, coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL))
        assertEquals(MemoryTrimTier.CRITICAL, coordinator.onLowMemory())

        assertEquals(
            listOf(
                ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW to MemoryTrimTier.MODERATE,
                ComponentCallbacks2.TRIM_MEMORY_BACKGROUND to MemoryTrimTier.MODERATE,
                ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL to MemoryTrimTier.CRITICAL,
                ComponentCallbacks2.TRIM_MEMORY_COMPLETE to MemoryTrimTier.CRITICAL,
            ),
            pressureEvents,
        )
        assertTrue(failedSteps.isEmpty())

        // 遥测记录抛错必须被 memory_pressure_telemetry 步骤隔离，绝不逃逸至系统回调
        val failingCoordinator = AppMemoryTrimCoordinator(
            clearAppIconCache = {},
            clearPiIconCache = {},
            clearAvatarCache = {},
            invalidateOfflineOcr = {},
            dispatchRemoteTrimMemory = {},
            onStepFailure = { step, _ -> failedSteps += step },
            onTrimHandled = { _, _ -> },
            onMemoryPressure = { _, _ -> throw IllegalStateException("telemetry crumb boom") },
        )
        assertEquals(MemoryTrimTier.CRITICAL, failingCoordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE))
        assertEquals(listOf("memory_pressure_telemetry"), failedSteps)
    }

    @Test
    fun `SentryTelemetryRuntime memory trim helper is no-op when inactive and produces scrubbed memory trim breadcrumb`() {
        // 默认遥测未激活时 O(1) 返回 false，绝不触碰 Sentry SDK
        assertFalse(
            SentryTelemetryRuntime.recordMemoryTrimIfActive(
                ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
                MemoryTrimTier.CRITICAL.name,
            ),
        )

        val moderateCrumb = SentryTelemetryRuntime.buildMemoryTrimBreadcrumb(
            level = ComponentCallbacks2.TRIM_MEMORY_MODERATE,
            tierName = MemoryTrimTier.MODERATE.name,
        )
        assertEquals("memory.trim", moderateCrumb.category)
        assertEquals(SentryLevel.INFO, moderateCrumb.level)
        assertEquals(ComponentCallbacks2.TRIM_MEMORY_MODERATE, moderateCrumb.data["trim_level"])
        assertEquals("MODERATE", moderateCrumb.data["trim_tier"])

        val criticalCrumb = SentryTelemetryRuntime.buildMemoryTrimBreadcrumb(
            level = ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
            tierName = "CRITICAL",
        )
        assertEquals("memory.trim", criticalCrumb.category)
        assertEquals(SentryLevel.WARNING, criticalCrumb.level)
        assertEquals(ComponentCallbacks2.TRIM_MEMORY_COMPLETE, criticalCrumb.data["trim_level"])
        assertEquals("CRITICAL", criticalCrumb.data["trim_tier"])

        val scrubbedCrumb = SentryTelemetryRuntime.buildMemoryTrimBreadcrumb(
            level = ComponentCallbacks2.TRIM_MEMORY_COMPLETE,
            tierName = "CRITICAL_UID_102863335_MySecret99",
            dynamicSecrets = listOf("MySecret99"),
        )
        assertFalse(scrubbedCrumb.message.orEmpty().contains("MySecret99"))
        assertFalse(scrubbedCrumb.data["trim_tier"].toString().contains("MySecret99"))
    }
}
