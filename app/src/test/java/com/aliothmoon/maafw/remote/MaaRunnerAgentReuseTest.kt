package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.PetitInProcAgentLibrary
import com.aliothmoon.maafw.maa.ResolvedInProcLibrary
import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunPlanPayload
import com.sun.jna.Pointer
import io.mockk.mockk
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

class MaaRunnerAgentReuseTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val defaultAgents = listOf(
        AgentPayload(childExec = "libpetit_agent.so", childArgs = listOf("--mode", "default")),
    )
    private val defaultResultDir = File("/data/local/tmp/petit-run-results")
    private val virtualPiEnv = mapOf(
        PetitAgentEnv.KEY_BACKEND_MODE to "shizuku",
        PetitAgentEnv.KEY_DISPLAY_MODE to "virtual",
        PetitAgentEnv.KEY_SAFE_INSETS to "0,0,0,0",
        PetitAgentEnv.KEY_OVERRIDES_DIR to "/data/local/tmp/pi/overrides",
    )

    @Test
    fun `identical agents resultDir and piEnv allow reusing alive agents`() {
        val aliveChecked = AtomicBoolean(false)

        val reusable = canReuseLoadedAgents(
            loadedAgents = defaultAgents,
            requestedAgents = defaultAgents,
            loadedResultDir = defaultResultDir,
            requestedResultDir = File(defaultResultDir.path),
            loadedPiEnv = virtualPiEnv,
            requestedPiEnv = virtualPiEnv.toMap(),
            activeCount = defaultAgents.size,
            allAlive = {
                aliveChecked.set(true)
                true
            },
        )

        assertTrue(reusable)
        assertTrue(aliveChecked.get())
    }

    @Test
    fun `hot switching display mode in piEnv forces agent restart`() {
        val aliveChecked = AtomicBoolean(false)
        val foregroundPiEnv = virtualPiEnv + mapOf(
            PetitAgentEnv.KEY_DISPLAY_MODE to "foreground",
            PetitAgentEnv.KEY_SAFE_INSETS to "110,0,0,0",
            PetitAgentEnv.KEY_SAFE_INSETS_REF_SHORT_SIDE to "1264",
        )

        val reusable = canReuseLoadedAgents(
            loadedAgents = defaultAgents,
            requestedAgents = defaultAgents,
            loadedResultDir = defaultResultDir,
            requestedResultDir = defaultResultDir,
            loadedPiEnv = virtualPiEnv,
            requestedPiEnv = foregroundPiEnv,
            activeCount = defaultAgents.size,
            allAlive = {
                aliveChecked.set(true)
                true
            },
        )

        assertFalse("switching virtual <-> foreground must not reuse stale piEnv agent", reusable)
        assertFalse("mismatching piEnv should short-circuit before probing liveness", aliveChecked.get())
    }

    @Test
    fun `changing safe insets alone in piEnv forces agent restart`() {
        val updatedInsetsEnv = virtualPiEnv + (PetitAgentEnv.KEY_SAFE_INSETS to "64,0,0,0")

        val reusable = canReuseLoadedAgents(
            loadedAgents = defaultAgents,
            requestedAgents = defaultAgents,
            loadedResultDir = defaultResultDir,
            requestedResultDir = defaultResultDir,
            loadedPiEnv = virtualPiEnv,
            requestedPiEnv = updatedInsetsEnv,
            activeCount = defaultAgents.size,
            allAlive = { true },
        )

        assertFalse(reusable)
    }

    @Test
    fun `cleared loadedPiEnv after disconnect never reuses even for empty piEnv`() {
        val reusable = canReuseLoadedAgents(
            loadedAgents = defaultAgents,
            requestedAgents = defaultAgents,
            loadedResultDir = defaultResultDir,
            requestedResultDir = defaultResultDir,
            loadedPiEnv = null,
            requestedPiEnv = emptyMap(),
            activeCount = defaultAgents.size,
            allAlive = { true },
        )

        assertFalse(reusable)
    }

    @Test
    fun `dead agent or changed resultDir prevents reuse`() {
        assertFalse(
            canReuseLoadedAgents(
                loadedAgents = defaultAgents,
                requestedAgents = defaultAgents,
                loadedResultDir = defaultResultDir,
                requestedResultDir = File("/data/local/tmp/other-results"),
                loadedPiEnv = virtualPiEnv,
                requestedPiEnv = virtualPiEnv,
                activeCount = defaultAgents.size,
                allAlive = { true },
            ),
        )
        assertFalse(
            canReuseLoadedAgents(
                loadedAgents = defaultAgents,
                requestedAgents = defaultAgents,
                loadedResultDir = defaultResultDir,
                requestedResultDir = defaultResultDir,
                loadedPiEnv = virtualPiEnv,
                requestedPiEnv = virtualPiEnv,
                activeCount = defaultAgents.size,
                allAlive = { false },
            ),
        )
    }

    @Test
    fun `releaseAgents clears loadedPiEnv snapshot on MaaRunner`() {
        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val piEnvField = MaaRunner::class.java.getDeclaredField("loadedPiEnv").apply { isAccessible = true }
        val releaseMethod = MaaRunner::class.java.getDeclaredMethod("releaseAgents").apply { isAccessible = true }

        piEnvField.set(runner, virtualPiEnv)
        releaseMethod.invoke(runner)

        assertNull("releaseAgents must clear loadedPiEnv to null", piEnvField.get(runner))
    }

    @Test
    fun `changing ort threads or model precision in piEnv forces agent restart`() {
        val withThreads1 = virtualPiEnv + mapOf(
            PetitAgentEnv.KEY_ORT_THREADS to "1",
            PetitAgentEnv.KEY_MODEL_PRECISION_FISH_DET to "fp32",
        )
        val withThreads2 = withThreads1 + (PetitAgentEnv.KEY_ORT_THREADS to "2")
        val withInt8 = withThreads1 + (PetitAgentEnv.KEY_MODEL_PRECISION_FISH_DET to "int8")

        assertFalse(
            canReuseLoadedAgents(
                loadedAgents = defaultAgents,
                requestedAgents = defaultAgents,
                loadedResultDir = defaultResultDir,
                requestedResultDir = defaultResultDir,
                loadedPiEnv = withThreads1,
                requestedPiEnv = withThreads2,
                activeCount = defaultAgents.size,
                allAlive = { true },
            ),
        )
        assertFalse(
            canReuseLoadedAgents(
                loadedAgents = defaultAgents,
                requestedAgents = defaultAgents,
                loadedResultDir = defaultResultDir,
                requestedResultDir = defaultResultDir,
                loadedPiEnv = withThreads1,
                requestedPiEnv = withInt8,
                activeCount = defaultAgents.size,
                allAlive = { true },
            ),
        )
    }

    @Test
    fun `changing per-run PETIT_RUN_ID TRACE_ID SPAN_ID still hits hot reuse`() {
        val round1Env = virtualPiEnv + mapOf(
            PetitAgentEnv.KEY_RUN_ID to "exec-round-1",
            PetitAgentEnv.KEY_TRACE_ID to "0123456789abcdef0123456789abcdef",
            PetitAgentEnv.KEY_SPAN_ID to "0123456789abcdef",
        )
        val round2Env = virtualPiEnv + mapOf(
            PetitAgentEnv.KEY_RUN_ID to "exec-round-2",
            PetitAgentEnv.KEY_TRACE_ID to "fedcba9876543210fedcba9876543210",
            PetitAgentEnv.KEY_SPAN_ID to "fedcba9876543210",
        )

        assertTrue(
            "不同轮次仅变化 RUN_ID/TRACE_ID/SPAN_ID 必须命中热复用",
            canReuseLoadedAgents(
                loadedAgents = defaultAgents,
                requestedAgents = defaultAgents,
                loadedResultDir = defaultResultDir,
                requestedResultDir = defaultResultDir,
                loadedPiEnv = round1Env,
                requestedPiEnv = round2Env,
                activeCount = defaultAgents.size,
                allAlive = { true },
            ),
        )
    }

    @Test
    fun `consecutive start stop start with different run trace span ids reuses inproc agent with zero unregister`() {
        var registerCalls = 0
        var unregisterCalls = 0
        var requestStopCalls = 0
        var resetStopCalls = 0
        val updatedRunEnvs = mutableListOf<String>()

        val fakeInProc = object : PetitInProcAgentLibrary {
            override fun petit_agent_inproc_register(
                maaResource: Pointer,
                workingDir: String,
                envJson: String?,
                logCb: PetitInProcAgentLibrary.PetitAgentLogCallback?,
                userData: Pointer?,
            ): Pointer {
                registerCalls++
                return Pointer(0x8800L + registerCalls)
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
                updatedRunEnvs += envJson.orEmpty()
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

        val runner = MaaRunner(agentHost = mockk(relaxed = true))
        val resultDir = temp.newFolder("reuse-results")
        val piRoot = temp.newFolder("reuse-pi")
        val maaLib = mockk<MaaFrameworkLibrary>(relaxed = true)
        runner.configureForAgentReuseTest(Pointer(0x7001L), resultDir, piRoot.absolutePath)
        runner.inProcLibraryProvider = {
            ResolvedInProcLibrary(
                lib = fakeInProc,
                sourceTag = "builtin",
                executableLabel = "inproc:test",
            )
        }

        val inProcAgents = listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = emptyList()))
        fun makePayload(execId: String, traceId: String, spanId: String, displayModeEnv: String = "virtual") = RunPlanPayload(
            resourcePaths = listOf("./resource"),
            screenWidth = 1280,
            screenHeight = 720,
            displayMode = DisplayMode.BACKGROUND,
            executionId = execId,
            tasks = emptyList(),
            agents = inProcAgents,
            piEnv = virtualPiEnv + mapOf(
                PetitAgentEnv.KEY_DISPLAY_MODE to displayModeEnv,
                PetitAgentEnv.KEY_RUN_ID to execId,
                PetitAgentEnv.KEY_TRACE_ID to traceId,
                PetitAgentEnv.KEY_SPAN_ID to spanId,
            ),
        )

        // Round 1: 冷启动注册进程内 Agent
        assertNull(
            runner.prepareAgents(
                maaLib,
                makePayload("exec-1", "11111111111111111111111111111111", "1111111111111111"),
            ),
        )
        assertEquals(1, registerCalls)
        assertEquals(0, unregisterCalls)
        assertEquals(0, resetStopCalls)

        // 模拟运行中触发用户停止
        val runningField = MaaRunner::class.java.getDeclaredField("running").apply { isAccessible = true }
        runningField.setBoolean(runner, true)
        assertTrue(runner.stopWithLibrary(maaLib))
        assertEquals(1, requestStopCalls)
        runningField.setBoolean(runner, false)

        // Round 2: 更换 RUN_ID / TRACE_ID / SPAN_ID 再次启动，必须命中热复用、unregister=0、resetStop=1 并刷新追踪环境
        assertNull(
            runner.prepareAgents(
                maaLib,
                makePayload("exec-2", "22222222222222222222222222222222", "2222222222222222"),
            ),
        )
        assertEquals(1, registerCalls)
        assertEquals(0, unregisterCalls)
        assertEquals(1, resetStopCalls)
        assertEquals(1, updatedRunEnvs.size)
        assertTrue(updatedRunEnvs[0].contains("\"PETIT_RUN_ID\":\"exec-2\""))
        assertTrue(updatedRunEnvs[0].contains("\"PETIT_TRACE_ID\":\"22222222222222222222222222222222\""))
        assertTrue(updatedRunEnvs[0].contains("\"PETIT_SPAN_ID\":\"2222222222222222\""))

        // Round 3: 配置型键（PETIT_DISPLAY_MODE）变化，必须触发注销重建
        assertNull(
            runner.prepareAgents(
                maaLib,
                makePayload("exec-3", "33333333333333333333333333333333", "3333333333333333", displayModeEnv = "foreground"),
            ),
        )
        assertEquals(1, unregisterCalls)
        assertEquals(2, registerCalls)
    }
}
