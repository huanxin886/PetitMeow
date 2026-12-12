package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.ipc.SharedRingBufferChannel
import io.github.huanxin886.petitmeow.core.logging.FrameStageTimings
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.nio.ByteBuffer
import java.nio.file.Files
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class PiConfigHardeningTest {

    @Test
    fun `deep merger preserves untouched base pipeline custom_action_param fields on partial option patch`() {
        val dir = Files.createTempDirectory("pi-deep-merge").toFile()
        try {
            val pipelineDir = dir.resolve("resource/pipeline").apply { mkdirs() }
            pipelineDir.resolve("fishing.json").writeText(
                """
                {
                  "PetitCoastalFishing": {
                    "recognition": "DirectHit",
                    "action": "Custom",
                    "custom_action": "PetitCoastalFishing",
                    "custom_action_param": {
                      "max_catches": 20,
                      "patrol_minutes": 15,
                      "patrol_mode": "loop",
                      "auto_eat": true,
                      "gentle_redline": true
                    }
                  }
                }
                """.trimIndent(),
            )

            val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(dir.resolve("resource")))
            val partialOptionPatch = Json.parseToJsonElement(
                """
                {
                  "PetitCoastalFishing": {
                    "custom_action_param": {
                      "patrol_minutes": 45
                    }
                  }
                }
                """.trimIndent(),
            ) as JsonObject

            val merged = PiPipelineDeepMerger.mergeWithBaseParams(baseNodes, listOf(partialOptionPatch))
            assertEquals(1, merged.size)
            val param = merged.single()["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject

            // Overridden field updates while untouched base fields survive MaaFramework whole-object replacement.
            assertEquals(45, param["patrol_minutes"]!!.jsonPrimitive.int)
            assertEquals(20, param["max_catches"]!!.jsonPrimitive.int)
            assertEquals("loop", param["patrol_mode"]!!.jsonPrimitive.content)
            assertTrue(param["auto_eat"]!!.jsonPrimitive.boolean)
            assertTrue(param["gentle_redline"]!!.jsonPrimitive.boolean)

            val stamp = PiPipelineDeepMerger.stampTaskOverride(
                sessionId = "exec-1",
                taskName = "PetitCoastalFishing",
                entryNode = "PetitCoastalFishing",
                mergedOverrides = merged,
            )
            val badAck = PiConfigAck(
                sessionId = "exec-1",
                taskName = "PetitCoastalFishing",
                appliedConfigHash = "tampered_hash",
            )
            try {
                PiPipelineDeepMerger.verifyAckOrThrow(stamp, badAck)
                fail("Expected PiConfigAckMismatchException on hash drift")
            } catch (_: PiConfigAckMismatchException) {
                // Expected hard block.
            }
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `backup mirror recovers last verified json when primary datastore file is truncated`() {
        val dir = Files.createTempDirectory("pi-bak-mirror").toFile()
        try {
            val primary = dir.resolve("user_configuration.pb")
            PiBackupMirror.writeVerifiedMirror(primary, """{"schemaVersion":1,"ok":true}""")
            primary.writeText("{truncated-crash", Charsets.UTF_8)

            val recovered = PiBackupMirror.recoverFromMirrorOrNull(primary) { raw ->
                Json.parseToJsonElement(raw).jsonObject["ok"]?.jsonPrimitive?.boolean
            }
            assertNotNull(recovered)
            assertEquals(true, recovered)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `shared ring buffer streams circular packets with zero drops across wrap-around boundary`() {
        val shared = ByteBuffer.allocateDirect(2_048)
        val writer = SharedRingBufferChannel.createNew(shared.duplicate())
        val reader = SharedRingBufferChannel.attachExisting(shared.duplicate())

        val collected = mutableListOf<String>()
        for (i in 1..24) {
            val ok = writer.tryWriteEvent(
                LogEvent(
                    timestampEpochMs = 10_000L + i,
                    sessionId = "sess-ring",
                    taskId = "PetitFixedFishing",
                    module = "vision.ort",
                    level = LogLevel.DEBUG,
                    message = "pkt-$i",
                    timings = FrameStageTimings(captureMs = 1.1, cvGateMs = 0.3, inferMs = 8.9, actionMs = 0.4),
                ),
            )
            assertTrue(ok)
            if (i % 3 == 0) {
                collected += reader.drainAvailable().map { it.message }
            }
        }
        collected += reader.drainAvailable().map { it.message }
        assertEquals(0L, reader.droppedCount())
        assertEquals(24, collected.size)
        assertEquals("pkt-1", collected.first())
        assertEquals("pkt-24", collected.last())
    }
}
