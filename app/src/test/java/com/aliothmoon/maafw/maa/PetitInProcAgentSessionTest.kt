package com.aliothmoon.maafw.maa

import com.sun.jna.Pointer
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class PetitInProcAgentSessionTest {

    private class FakeInProcLib(
        private val shouldSucceed: Boolean = true,
    ) : PetitInProcAgentLibrary {
        var registerCalls = 0
        var unregisterCalls = 0
        var requestStopCalls = 0
        var resetStopCalls = 0
        var lastWorkingDir: String? = null
        var lastEnvJson: String? = null

        override fun petit_agent_inproc_set_audio_active(active: Int) = Unit

        override fun petit_agent_inproc_feed_audio_pcm16(
            samples: ShortArray,
            sampleCount: Int,
            sampleRateHz: Int,
        ) = Unit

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
}
