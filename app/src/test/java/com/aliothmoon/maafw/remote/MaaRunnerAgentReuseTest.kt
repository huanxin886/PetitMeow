package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.runner.AgentPayload
import com.aliothmoon.maafw.runner.PetitAgentEnv
import io.mockk.mockk
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

class MaaRunnerAgentReuseTest {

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
}
