package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.remote.canReuseLoadedAgents
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class PetitAgentEnvAndMaaRunnerReuseTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun `PetitAgentEnv build injects PETIT_ORT_THREADS and PETIT_MODEL_PRECISION keys`() {
        val piRoot = temp.newFolder("pi_env_ai")
        val env = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceThreads = 2,
            modelPrecisions = mapOf(
                AiModelIds.COASTAL_SEG to "FP32",
                AiModelIds.FISH_DET to "int8",
                AiModelIds.RETICLE_CLS to "fp16",
                AiModelIds.INLAND_SEG to "INT8",
                AiModelIds.BEACH_SEG to "fp32",
                AiModelIds.BEACHCOMBING_DET to "int8",
                AiModelIds.BEACHCOMBING_DET_CROP to "int8",
            ),
        )

        assertEquals("2", env[PetitAgentEnv.KEY_ORT_THREADS])
        assertEquals("fp32", env[PetitAgentEnv.KEY_MODEL_PRECISION_COASTAL_SEG])
        assertEquals("int8", env[PetitAgentEnv.KEY_MODEL_PRECISION_FISH_DET])
        assertEquals("fp16", env[PetitAgentEnv.KEY_MODEL_PRECISION_RETICLE_CLS])
        assertEquals("int8", env[PetitAgentEnv.KEY_MODEL_PRECISION_INLAND_SEG])
        assertEquals("fp32", env[PetitAgentEnv.KEY_MODEL_PRECISION_BEACH_SEG])
        assertEquals("int8", env[PetitAgentEnv.KEY_MODEL_PRECISION_BEACHCOMBING_DET])
        assertEquals("int8", env[PetitAgentEnv.KEY_MODEL_PRECISION_BEACHCOMBING_DET_CROP])
    }

    @Test
    fun `changing inference threads or model precision invalidates MaaRunner agent reuse`() {
        val piRoot = temp.newFolder("pi_reuse")
        val agents = listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = listOf("--mode", "default")))
        val resultDir = File("/data/local/tmp/petit-run-results")

        val baseEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceThreads = 1,
            modelPrecisions = mapOf(
                AiModelIds.COASTAL_SEG to "fp32",
                AiModelIds.FISH_DET to "fp32",
            ),
        )
        val changedThreadsEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceThreads = 2,
            modelPrecisions = mapOf(
                AiModelIds.COASTAL_SEG to "fp32",
                AiModelIds.FISH_DET to "fp32",
            ),
        )
        val changedPrecisionEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceThreads = 1,
            modelPrecisions = mapOf(
                AiModelIds.COASTAL_SEG to "fp32",
                AiModelIds.FISH_DET to "int8",
            ),
        )

        assertTrue(
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = baseEnv,
                requestedPiEnv = baseEnv.toMap(),
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
        assertFalse(
            "Changing PETIT_ORT_THREADS must force agent restart",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = baseEnv,
                requestedPiEnv = changedThreadsEnv,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
        assertFalse(
            "Changing PETIT_MODEL_PRECISION_FISH_DET must force agent restart",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = baseEnv,
                requestedPiEnv = changedPrecisionEnv,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
    }

    @Test
    fun `changing displayShortSide in piEnv invalidates MaaRunner agent reuse`() {
        val piRoot = temp.newFolder("pi_reuse_short_side")
        val agents = listOf(AgentPayload(childExec = "libpetit_agent.so", childArgs = listOf("--mode", "default")))
        val resultDir = File("/data/local/tmp/petit-run-results")

        val env720 = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            displayDpi = 240,
            displayShortSide = 720,
        )
        val env1080SameDpi = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            displayDpi = 240,
            displayShortSide = 1080,
        )
        val env1080Dpi280 = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            displayDpi = 280,
            displayShortSide = 1080,
        )

        assertEquals("720", env720[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])
        assertEquals("1080", env1080Dpi280[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])
        assertEquals("280", env1080Dpi280[PetitAgentEnv.KEY_DISPLAY_DPI])

        assertFalse(
            "Changing PETIT_DISPLAY_SHORT_SIDE alone must force agent restart",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = env720,
                requestedPiEnv = env1080SameDpi,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
        assertFalse(
            "Switching 720P@240dpi -> 1080P@280dpi must force agent restart",
            canReuseLoadedAgents(
                loadedAgents = agents,
                requestedAgents = agents,
                loadedResultDir = resultDir,
                requestedResultDir = resultDir,
                loadedPiEnv = env720,
                requestedPiEnv = env1080Dpi280,
                activeCount = agents.size,
                allAlive = { true },
            ),
        )
    }
}
