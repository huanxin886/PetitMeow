package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.pm.ApplicationInfo
import com.aliothmoon.maafw.accessibility.AccessibilityControllerBridge
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.project.PiInstaller
import com.sun.jna.Pointer
import io.mockk.every
import io.mockk.mockk
import java.nio.charset.StandardCharsets
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 包 4（P1-02 / P1-03）无障碍 JNI UTF-8 字节桥接与句柄生命周期屏障回归压测：
 * - P1-02 (V11): 锁定 `AccessibilityControllerBridge.inputText(ByteArray?)` 的 `([B)Z` JNI 签名并验证 4 字节 UTF-8 / emoji 无损解码；
 * - P1-03 (V14a): 验证 `finalizeWorkerRun` 置空句柄后必等所有在途 `saveCurrentFrame` / `stop` / `stopForFailure` / `watchdog`
 *   native 调用归零后才执行销毁，且销毁开始后绝不再有任何调用进入（零 Native UAF）。
 */
class LocalAccessibilityHandleBarrierAndJniTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun newPort(): LocalAccessibilityRunnerPort {
        val appInfo = ApplicationInfo().apply {
            sourceDir = "/apk"
            nativeLibraryDir = "/lib"
        }
        val context = mockk<Context>(relaxed = true) {
            every { applicationContext } returns this
            every { applicationInfo } returns appInfo
            every { cacheDir } returns temp.newFolder("cache")
        }
        val installer = mockk<PiInstaller>()
        every { installer.installedDir() } returns temp.newFolder("pi")
        return LocalAccessibilityRunnerPort(
            context = context,
            installer = installer,
            runMode = { RunMode.FOREGROUND },
            debugMode = { false },
            saveOnError = { true },
        ).apply {
            onCancelGestures = {}
            onStopCapture = {}
        }
    }

    private fun samplePlan(configId: String = "cfg-barrier") = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "0.4.3",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("default", listOf("./resource")),
        runConfigurationId = RunConfigurationId(configId),
        tasks = listOf(
            RuntimeTask(
                taskName = "PetitCoastalFishing",
                entry = "PetitCoastalFishing",
                pipelineOverrides = emptyList(),
                label = "Coastal",
                taskInstanceId = "inst-1",
                taskAttempt = 1,
            ),
        ),
        agents = emptyList(),
    )

    // ── P1-02 (V11): JNI inputText ([B)Z 签名锁定与 4 字节 UTF-8 / emoji 安全解码 ──

    @Test
    fun p1_02_accessibilityBridgeExposesByteArrayJniSignatureAndDecodes4ByteEmojiUtf8() {
        // Shift-Left 签名门禁：必须与 custom_controller.cpp GetMethodID(cls, "inputText", "([B)Z") 逐字节一致
        val jniMethod = AccessibilityControllerBridge::class.java.getDeclaredMethod("inputText", ByteArray::class.java)
        assertEquals(Boolean::class.javaPrimitiveType, jniMethod.returnType)

        val emojiText = "PetitMeow 钓鱼🎣🐱✨ 扩展汉字𠀀🚀"
        val utf8Bytes = emojiText.toByteArray(StandardCharsets.UTF_8)
        assertEquals(emojiText, AccessibilityControllerBridge.decodeUtf8InputBytes(utf8Bytes))
        assertEquals("", AccessibilityControllerBridge.decodeUtf8InputBytes(ByteArray(0)))
        assertNull(AccessibilityControllerBridge.decodeUtf8InputBytes(null))

        val context = mockk<Context>(relaxed = true) {
            every { applicationContext } returns this
        }
        val bridge = AccessibilityControllerBridge(context)
        // 无障碍服务未挂载时返回 false 且绝不崩溃
        assertFalse(bridge.inputText(utf8Bytes))
        assertFalse(bridge.inputText(null as ByteArray?))
    }

    // ── P1-03 (V14a): 确定性在途调用阻塞屏障验证 ──

    @Test
    fun p1_03_finalizeWorkerRunBlocksDestroyUntilInFlightSaveFrameAndStopComplete() = runBlocking {
        val port = newPort()
        val saveEntered = CountDownLatch(1)
        val stopEntered = CountDownLatch(1)
        val releaseInFlight = CountDownLatch(1)
        val destroyStarted = CountDownLatch(1)

        val activeNativeCalls = AtomicInteger(0)
        val maxExitSeq = AtomicLong(0L)
        val destroyAtSeq = AtomicLong(0L)
        val seq = AtomicLong(0L)
        val lateEntryAfterDestroy = AtomicInteger(0)
        val destroyed = AtomicBoolean(false)

        val fakeLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
            every { MaaTaskerPostStop(any()) } answers {
                if (destroyed.get()) lateEntryAfterDestroy.incrementAndGet()
                activeNativeCalls.incrementAndGet()
                stopEntered.countDown()
                try {
                    assertTrue(releaseInFlight.await(5, TimeUnit.SECONDS))
                } finally {
                    maxExitSeq.accumulateAndGet(seq.incrementAndGet(), ::maxOf)
                    activeNativeCalls.decrementAndGet()
                }
                1L
            }
        }
        port.libraryProvider = { fakeLib }
        port.saveCachedImageOp = { _, _, _ ->
            if (destroyed.get()) lateEntryAfterDestroy.incrementAndGet()
            activeNativeCalls.incrementAndGet()
            saveEntered.countDown()
            try {
                assertTrue(releaseInFlight.await(5, TimeUnit.SECONDS))
            } finally {
                maxExitSeq.accumulateAndGet(seq.incrementAndGet(), ::maxOf)
                activeNativeCalls.decrementAndGet()
            }
            true
        }

        val run = port.tryAcquireRun(samplePlan(), "exec-barrier-det")!!
        run.attachController(Pointer(0x4001L))
        run.attachTasker(Pointer(0x4002L))

        val saveJob = async(Dispatchers.IO) { port.saveCurrentFrame("/tmp/frame.png") }
        val stopJob = async(Dispatchers.IO) { port.stop() }

        assertTrue("saveCurrentFrame must enter native call", saveEntered.await(5, TimeUnit.SECONDS))
        assertTrue("stop must enter native MaaTaskerPostStop", stopEntered.await(5, TimeUnit.SECONDS))
        assertEquals(2, run.inFlightNativeCallsCount())

        val workerExec = Executors.newSingleThreadExecutor()
        try {
            val finalizeFuture = workerExec.submit {
                port.finalizeWorkerRun(run, ExecutionResult.Completed(emptyList())) {
                    assertEquals("Destroy must observe 0 in-flight native calls", 0, activeNativeCalls.get())
                    assertEquals(0, run.inFlightNativeCallsCount())
                    destroyAtSeq.set(seq.incrementAndGet())
                    destroyed.set(true)
                    destroyStarted.countDown()
                }
            }

            // 在途调用尚未退出时，finalizeWorkerRun 必须阻塞，绝不可提前销毁 native 句柄
            assertFalse("Destroy must NOT start while native calls are in flight", destroyStarted.await(150, TimeUnit.MILLISECONDS))

            // 封禁后新发起的 saveCurrentFrame 必须被屏障直接拦截，绝不触碰 native
            assertFalse(port.saveCurrentFrame("/tmp/frame_after_seal.png"))

            // 放行在途调用 -> finalizeWorkerRun 立即完成销毁
            releaseInFlight.countDown()
            assertTrue("Destroy must run immediately after in-flight calls drain", destroyStarted.await(5, TimeUnit.SECONDS))
            finalizeFuture.get(5, TimeUnit.SECONDS)
            assertTrue(saveJob.await())
            stopJob.await()

            assertTrue(destroyed.get())
            assertTrue("Destroy seq (${destroyAtSeq.get()}) must strictly follow all exits (${maxExitSeq.get()})", destroyAtSeq.get() > maxExitSeq.get())
            assertEquals("No native call may enter after destroy", 0, lateEntryAfterDestroy.get())
        } finally {
            workerExec.shutdownNow()
        }
    }

    // ── P1-03 (V14a): 500 轮高并发压测（stop + stopForFailure + saveCurrentFrame + watchdog + finalizeWorkerRun） ──

    @Test
    fun p1_03_concurrentStress_destroyAlwaysHappensStrictlyAfterAllInFlightNativeCalls() = runBlocking {
        val port = newPort()
        val rounds = 500
        val uafViolations = AtomicInteger(0)
        val nonZeroDestroyViolations = AtomicInteger(0)
        val totalNativeEntered = AtomicInteger(0)
        val pool = Executors.newFixedThreadPool(4)

        try {
            for (round in 1..rounds) {
                val activeNative = AtomicInteger(0)
                val destroyed = AtomicBoolean(false)

                val fakeLib = mockk<MaaFrameworkLibrary>(relaxed = true) {
                    every { MaaTaskerPostStop(any()) } answers {
                        if (destroyed.get()) uafViolations.incrementAndGet()
                        activeNative.incrementAndGet()
                        totalNativeEntered.incrementAndGet()
                        try {
                            Thread.yield()
                        } finally {
                            if (destroyed.get()) uafViolations.incrementAndGet()
                            activeNative.decrementAndGet()
                        }
                        1L
                    }
                    every { MaaTaskerRunning(any()) } answers {
                        if (destroyed.get()) uafViolations.incrementAndGet()
                        activeNative.incrementAndGet()
                        totalNativeEntered.incrementAndGet()
                        try {
                            Thread.yield()
                        } finally {
                            if (destroyed.get()) uafViolations.incrementAndGet()
                            activeNative.decrementAndGet()
                        }
                        1.toByte()
                    }
                }
                port.libraryProvider = { fakeLib }
                port.saveCachedImageOp = { _, _, _ ->
                    if (destroyed.get()) uafViolations.incrementAndGet()
                    activeNative.incrementAndGet()
                    totalNativeEntered.incrementAndGet()
                    try {
                        Thread.yield()
                    } finally {
                        if (destroyed.get()) uafViolations.incrementAndGet()
                        activeNative.decrementAndGet()
                    }
                    true
                }

                val run = port.tryAcquireRun(samplePlan("cfg-stress-$round"), "exec-stress-$round")
                assertNotNull(run)
                run!!
                run.attachController(Pointer(0x5000L + round))
                run.attachTasker(Pointer(0x6000L + round))

                val startGate = CountDownLatch(1)
                val tasks = listOf(
                    async(Dispatchers.IO) {
                        startGate.await()
                        port.saveCurrentFrame("/tmp/stress_$round.png")
                    },
                    async(Dispatchers.IO) {
                        startGate.await()
                        port.stop()
                    },
                    async(Dispatchers.IO) {
                        startGate.await()
                        port.stopForFailure("ERR_TEST", "stress", StopOrigin.BUSINESS_FAILURE)
                    },
                    async(Dispatchers.IO) {
                        startGate.await()
                        run.withTaskerHandle { tsk -> fakeLib.MaaTaskerRunning(tsk) }
                    },
                )

                val finalizeFuture = pool.submit {
                    startGate.await()
                    port.finalizeWorkerRun(run, ExecutionResult.Completed(emptyList())) {
                        if (activeNative.get() != 0 || run.inFlightNativeCallsCount() != 0) {
                            nonZeroDestroyViolations.incrementAndGet()
                        }
                        destroyed.set(true)
                    }
                }

                startGate.countDown()
                tasks.awaitAll()
                finalizeFuture.get(10, TimeUnit.SECONDS)
                assertTrue(destroyed.get())
                assertEquals(0, run.inFlightNativeCallsCount())
            }

            assertEquals("Zero Native UAF violations allowed across $rounds stress rounds", 0, uafViolations.get())
            assertEquals("Destroy must never observe non-zero in-flight calls", 0, nonZeroDestroyViolations.get())
            assertTrue("Stress test must exercise native calls (entered=${totalNativeEntered.get()})", totalNativeEntered.get() > 0)
        } finally {
            pool.shutdownNow()
        }
    }
}
