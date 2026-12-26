package com.aliothmoon.maafw.maa

import com.sun.jna.Pointer
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

class PetitInProcAgentSessionTest {

    private class FakeInProcLib(
        private val shouldSucceed: Boolean = true,
        private val throwUnsatisfiedLinkOnUpdateEnv: Boolean = false,
    ) : PetitInProcAgentLibrary {
        var registerCalls = 0
        var unregisterCalls = 0
        var requestStopCalls = 0
        var resetStopCalls = 0
        var updateRunEnvCalls = 0
        var disarmCalls = 0
        var demandCbSetCalls = 0
        var lastDemandCb: PetitInProcAgentLibrary.PetitAgentAudioDemandCallback? = null
        var lastWorkingDir: String? = null
        var lastEnvJson: String? = null
        var lastUpdateRunEnvJson: String? = null

        override fun petit_agent_inproc_set_audio_active(active: Int) = Unit

        override fun petit_agent_inproc_feed_audio_pcm16(
            samples: ShortArray,
            sampleCount: Int,
            sampleRateHz: Int,
        ) = Unit

        override fun petit_agent_inproc_set_audio_demand_callback(
            cb: PetitInProcAgentLibrary.PetitAgentAudioDemandCallback?,
            userData: Pointer?,
        ) {
            demandCbSetCalls++
            lastDemandCb = cb
        }

        override fun petit_agent_inproc_disarm_knock_audio() {
            disarmCalls++
        }

        override fun petit_agent_inproc_is_knock_audio_armed(): Int = 0

        override fun petit_agent_inproc_register(
            maaResource: Pointer,
            workingDir: String,
            envJson: String?,
            logCb: PetitInProcAgentLibrary.PetitAgentLogCallback?,
            userData: Pointer?,
        ): Pointer? {
            registerCalls++
            lastWorkingDir = workingDir
            lastEnvJson = envJson
            return if (shouldSucceed) {
                logCb?.invoke("[petit-agent] 已进程内直连注册 35 个自定义 Action", 0, userData)
                Pointer(0x1234L)
            } else {
                null
            }
        }

        override fun petit_agent_inproc_unregister(handle: Pointer) {
            unregisterCalls++
        }

        override fun petit_agent_inproc_request_stop(handle: Pointer) {
            requestStopCalls++
        }

        override fun petit_agent_inproc_reset_stop(handle: Pointer) {
            resetStopCalls++
        }

        override fun petit_agent_inproc_update_run_env(handle: Pointer, envJson: String?) {
            updateRunEnvCalls++
            if (throwUnsatisfiedLinkOnUpdateEnv) {
                throw UnsatisfiedLinkError("missing symbol petit_agent_inproc_update_run_env")
            }
            lastUpdateRunEnvJson = envJson
        }

        override fun petit_agent_inproc_action_count(): Int = 35
    }

    @Test
    fun `isPetitAgentExecutable matches only built-in petit agent without cli args`() {
        assertTrue(PetitInProcAgentSession.isPetitAgentExecutable("libpetit_agent.so", emptyList()))
        assertTrue(PetitInProcAgentSession.isPetitAgentExecutable("/data/app/lib/arm64/libpetit_agent.so", emptyList()))
        assertTrue(PetitInProcAgentSession.isPetitAgentExecutable("petit_agent", emptyList()))

        assertFalse(PetitInProcAgentSession.isPetitAgentExecutable("libpetit_agent.so", listOf("--probe")))
        assertFalse(PetitInProcAgentSession.isPetitAgentExecutable("python3", emptyList()))
        assertFalse(PetitInProcAgentSession.isPetitAgentExecutable("", emptyList()))
    }

    @Test
    fun `register lifecycle forwards logs, stop signals, and is idempotent on close`() {
        val lib = FakeInProcLib(shouldSucceed = true)
        val captured = mutableListOf<Pair<String, Boolean>>()
        val session = PetitInProcAgentSession.register(
            lib = lib,
            resource = Pointer(0xABCDL),
            workingDir = "/data/user/0/app/files/pi",
            piEnv = mapOf(
                "PETIT_BACKEND_MODE" to "shizuku",
                "PETIT_DISPLAY_MODE" to "virtual",
            ),
            onOutputLine = { line, fromStderr -> captured += line to fromStderr },
        )
        assertNotNull(session)
        requireNotNull(session)

        assertTrue(session.isAlive())
        assertEquals(1, lib.registerCalls)
        assertEquals("/data/user/0/app/files/pi", lib.lastWorkingDir)
        assertTrue(lib.lastEnvJson.orEmpty().contains("\"PETIT_BACKEND_MODE\":\"shizuku\""))
        assertEquals(1, captured.size)
        assertFalse(captured[0].second)

        session.requestStop()
        session.resetStop()
        assertEquals(1, lib.requestStopCalls)
        assertEquals(1, lib.resetStopCalls)

        session.close()
        session.close()
        assertFalse(session.isAlive())
        assertEquals(1, lib.unregisterCalls)

        session.requestStop()
        session.resetStop()
        assertEquals(1, lib.requestStopCalls)
        assertEquals(1, lib.resetStopCalls)
    }

    @Test
    fun `register returns null cleanly when native registration fails`() {
        val lib = FakeInProcLib(shouldSucceed = false)
        val session = PetitInProcAgentSession.register(
            lib = lib,
            resource = Pointer(0xABCDL),
            workingDir = "/tmp/pi",
            piEnv = emptyMap(),
            onOutputLine = { _, _ -> },
        )
        assertNull(session)
        assertEquals(1, lib.registerCalls)
    }

    @Test
    fun `register does not start audio capture unconditionally and toggles strictly on demand`() {
        val lib = FakeInProcLib(shouldSucceed = true)
        var factoryCalls = 0
        var startCalls = 0
        var stopCalls = 0
        var closeCalls = 0
        val fakeCtrl = object : AudioCaptureController {
            override fun start(): Boolean {
                startCalls++
                return true
            }

            override fun stop() {
                stopCalls++
            }

            override fun close() {
                closeCalls++
            }
        }

        val session = PetitInProcAgentSession.register(
            lib = lib,
            resource = Pointer(0xABCDL),
            workingDir = "/tmp/pi",
            piEnv = emptyMap(),
            onOutputLine = { _, _ -> },
            audioCaptureFactory = {
                factoryCalls++
                fakeCtrl
            },
            runAudioToggleAsync = { it() },
        )
        assertNotNull(session)
        requireNotNull(session)

        // register 期间严禁无条件创建或启动 AudioRecord
        assertEquals(0, factoryCalls)
        assertEquals(0, startCalls)
        assertFalse(session.isAudioCaptureActiveForTest())
        assertNotNull(lib.lastDemandCb)

        // 非钓鱼任务调用 setTaskAudioDemand(false) 维持零启动
        session.setTaskAudioDemand(false)
        assertEquals(0, startCalls)
        assertFalse(session.isAudioCaptureActiveForTest())

        // 钓鱼任务开启需求 -> 启动一次；期间 C++ 再次回调 demand=1 幂等不重复启动
        session.setTaskAudioDemand(true)
        assertEquals(1, factoryCalls)
        assertEquals(1, startCalls)
        assertTrue(session.isAudioCaptureActiveForTest())
        lib.lastDemandCb!!.invoke(1, null)
        assertEquals(1, startCalls)

        // 任务侧先释放但 C++ 仍在音频动作内 -> 维持运行；C++ 退出后立刻停止并 disarm
        session.setTaskAudioDemand(false)
        assertTrue(session.isAudioCaptureActiveForTest())
        assertEquals(0, stopCalls)
        lib.lastDemandCb!!.invoke(0, null)
        assertFalse(session.isAudioCaptureActiveForTest())
        assertEquals(1, stopCalls)
        assertEquals(1, lib.disarmCalls)

        // 无障碍纯 C++ 回调驱动（不经 MaaRunner setTaskAudioDemand）同样按需启停
        lib.lastDemandCb!!.invoke(1, null)
        assertEquals(2, startCalls)
        assertTrue(session.isAudioCaptureActiveForTest())
        lib.lastDemandCb!!.invoke(0, null)
        assertEquals(2, stopCalls)
        assertFalse(session.isAudioCaptureActiveForTest())

        // close 清空回调、关闭采集器并解除 C++ 上膛态
        session.close()
        assertEquals(null, lib.lastDemandCb)
        assertEquals(1, closeCalls)
        assertTrue(lib.disarmCalls >= 3)
    }

    @Test
    fun `isAudioTask identifies only audio-consuming tasks and honors explicit disable overrides`() {
        // 非音频任务一律为 false，杜绝无谓 AudioRecord 唤醒
        assertFalse(PetitInProcAgentSession.isAudioTask("启动游戏", "PetitStartGame"))
        assertFalse(PetitInProcAgentSession.isAudioTask("砍树", "PetitWoodcutOrchard"))
        assertFalse(PetitInProcAgentSession.isAudioTask("浇花", "PetitFlowerFarm"))
        assertFalse(PetitInProcAgentSession.isAudioTask("卖鱼", "PetitGlenSellDailyFish"))
        assertFalse(PetitInProcAgentSession.isAudioTask("赶海", "PetitBeachcombing"))

        // 钓鱼、自动收杆、节拍挑战、探索辅助默认需要音频
        assertTrue(PetitInProcAgentSession.isAudioTask("定点钓鱼", "PetitFixedFishing"))
        assertTrue(PetitInProcAgentSession.isAudioTask("海岸钓鱼", "PetitCoastalFishing"))
        assertTrue(PetitInProcAgentSession.isAudioTask("六池钓鱼", "PetitSixPondFishing"))
        assertTrue(PetitInProcAgentSession.isAudioTask("自动收杆", "PetitAutoReel"))
        assertTrue(PetitInProcAgentSession.isAudioTask("节拍挑战", "PetitRhythmChallenge"))
        assertTrue(PetitInProcAgentSession.isAudioTask("探索辅助", "PetitExplorationAssist"))

        // 显式关闭音频开关时必须跳过录音
        fun parseObj(raw: String): JsonObject = Json.parseToJsonElement(raw) as JsonObject
        assertFalse(
            PetitInProcAgentSession.isAudioTask(
                "定点钓鱼",
                "PetitFixedFishing",
                listOf(parseObj("""{"PetitFixedFishing":{"custom_action_param":{"use_knock_audio":false}}}""")),
            ),
        )
        assertFalse(
            PetitInProcAgentSession.isAudioTask(
                "节拍挑战",
                "PetitRhythmChallenge",
                listOf(parseObj("""{"PetitRhythmChallenge":{"custom_action_param":{"enable_rhythm_audio":false}}}""")),
            ),
        )
        assertFalse(
            PetitInProcAgentSession.isAudioTask(
                "探索辅助",
                "PetitExplorationAssist",
                listOf(
                    parseObj("""{"PetitExplorationAssist":{"custom_action_param":{"enable_auto_reel":false,"enable_rhythm":false}}}"""),
                ),
            ),
        )
        assertTrue(
            PetitInProcAgentSession.isAudioTask(
                "探索辅助",
                "PetitExplorationAssist",
                listOf(
                    parseObj("""{"PetitExplorationAssist":{"custom_action_param":{"enable_auto_reel":false,"enable_rhythm":true,"enable_rhythm_audio":true}}}"""),
                ),
            ),
        )
    }

    @Test
    fun `updateRunEnv forwards per-run trace json and degrades cleanly on UnsatisfiedLinkError`() {
        val modernLib = FakeInProcLib(shouldSucceed = true)
        val modernSession = PetitInProcAgentSession.register(
            lib = modernLib,
            resource = Pointer(0xABCDL),
            workingDir = "/tmp/pi",
            piEnv = emptyMap(),
            onOutputLine = { _, _ -> },
            audioCaptureFactory = { null },
            runAudioToggleAsync = { it() },
        )!!
        modernSession.updateRunEnv(
            mapOf(
                "PETIT_RUN_ID" to "exec-2",
                "PETIT_TRACE_ID" to "aaaa",
                "PETIT_SPAN_ID" to "bbbb",
            ),
        )
        assertEquals(1, modernLib.updateRunEnvCalls)
        assertTrue(modernLib.lastUpdateRunEnvJson.orEmpty().contains("\"PETIT_RUN_ID\":\"exec-2\""))
        modernSession.close()

        val legacyLib = FakeInProcLib(shouldSucceed = true, throwUnsatisfiedLinkOnUpdateEnv = true)
        val legacySession = PetitInProcAgentSession.register(
            lib = legacyLib,
            resource = Pointer(0xABCDL),
            workingDir = "/tmp/pi",
            piEnv = emptyMap(),
            onOutputLine = { _, _ -> },
            audioCaptureFactory = { null },
            runAudioToggleAsync = { it() },
        )!!
        legacySession.updateRunEnv(mapOf("PETIT_RUN_ID" to "exec-legacy-1"))
        legacySession.updateRunEnv(mapOf("PETIT_RUN_ID" to "exec-legacy-2"))
        // 首次探测到旧 .so 缺失符号后静默降级，后续不再反复触发 JNI 查找失败
        assertEquals(1, legacyLib.updateRunEnvCalls)
        assertTrue(legacySession.isAlive())
        legacySession.close()
    }

    @Test
    fun `concurrent requestStop and close never invoke native API with an unregistered handle`() {
        val uafDetected = AtomicBoolean(false)
        val overlapDetected = AtomicBoolean(false)
        val activeReaders = AtomicInteger(0)
        val executor = Executors.newFixedThreadPool(8)
        try {
            repeat(120) { round ->
                val handleFreed = AtomicBoolean(false)
                val expectedHandle = Pointer(0x5000L + round)
                val strictLib = object : PetitInProcAgentLibrary {
                    override fun petit_agent_inproc_register(
                        maaResource: Pointer,
                        workingDir: String,
                        envJson: String?,
                        logCb: PetitInProcAgentLibrary.PetitAgentLogCallback?,
                        userData: Pointer?,
                    ): Pointer = expectedHandle

                    override fun petit_agent_inproc_unregister(handle: Pointer) {
                        if (activeReaders.get() != 0) overlapDetected.set(true)
                        if (handle != expectedHandle || !handleFreed.compareAndSet(false, true)) {
                            uafDetected.set(true)
                        }
                    }

                    override fun petit_agent_inproc_request_stop(handle: Pointer) {
                        activeReaders.incrementAndGet()
                        try {
                            if (handle != expectedHandle || handleFreed.get()) {
                                uafDetected.set(true)
                            }
                        } finally {
                            activeReaders.decrementAndGet()
                        }
                    }

                    override fun petit_agent_inproc_reset_stop(handle: Pointer) {
                        activeReaders.incrementAndGet()
                        try {
                            if (handle != expectedHandle || handleFreed.get()) {
                                uafDetected.set(true)
                            }
                        } finally {
                            activeReaders.decrementAndGet()
                        }
                    }

                    override fun petit_agent_inproc_update_run_env(handle: Pointer, envJson: String?) {
                        activeReaders.incrementAndGet()
                        try {
                            if (handle != expectedHandle || handleFreed.get()) {
                                uafDetected.set(true)
                            }
                        } finally {
                            activeReaders.decrementAndGet()
                        }
                    }

                    override fun petit_agent_inproc_action_count(): Int = 50
                    override fun petit_agent_inproc_set_audio_active(active: Int) = Unit
                    override fun petit_agent_inproc_feed_audio_pcm16(samples: ShortArray, sampleCount: Int, sampleRateHz: Int) = Unit
                    override fun petit_agent_inproc_set_audio_demand_callback(
                        cb: PetitInProcAgentLibrary.PetitAgentAudioDemandCallback?,
                        userData: Pointer?,
                    ) = Unit
                    override fun petit_agent_inproc_disarm_knock_audio() = Unit
                    override fun petit_agent_inproc_is_knock_audio_armed(): Int = 0
                }

                val session = PetitInProcAgentSession.register(
                    lib = strictLib,
                    resource = Pointer(0xABCDL),
                    workingDir = "/tmp/pi",
                    piEnv = emptyMap(),
                    onOutputLine = { _, _ -> },
                    audioCaptureFactory = { null },
                    runAudioToggleAsync = { it() },
                )!!

                val startGate = CountDownLatch(1)
                val doneGate = CountDownLatch(8)
                repeat(7) { workerIdx ->
                    executor.execute {
                        try {
                            startGate.await()
                            repeat(30) {
                                when ((workerIdx + it) % 3) {
                                    0 -> session.requestStop()
                                    1 -> session.resetStop()
                                    else -> session.updateRunEnv(mapOf("PETIT_RUN_ID" to "r-$round-$it"))
                                }
                            }
                        } finally {
                            doneGate.countDown()
                        }
                    }
                }
                executor.execute {
                    try {
                        startGate.await()
                        Thread.yield()
                        session.close()
                    } finally {
                        doneGate.countDown()
                    }
                }
                startGate.countDown()
                assertTrue("stress round $round timed out", doneGate.await(5, TimeUnit.SECONDS))
                assertTrue("handle must be unregistered", handleFreed.get())
                assertFalse("session must be dead after close", session.isAlive())
            }
        } finally {
            executor.shutdownNow()
        }
        assertFalse("detected native call on already unregistered handle (UAF)", uafDetected.get())
        assertFalse("detected unregister running concurrently with reader call", overlapDetected.get())
    }
}
