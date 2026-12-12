package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TemplateTask
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import java.io.ByteArrayOutputStream
import java.nio.file.Files
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class PiConfigRetentionAndDeepMergeTest {

    @Test
    fun `MaaFwApp template creation and RunPlanBuilder preserve remembered options and base custom_action_param`() = runTest {
        val patrolPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"patrol_minutes":30}}}""",
        ) as JsonObject
        val baseNode = Json.parseToJsonElement(
            """
            {
              "custom_action_param": {
                "max_catches": 20,
                "patrol_minutes": 15,
                "auto_eat": true,
                "gentle_redline": true
              }
            }
            """.trimIndent(),
        ) as JsonObject

        val definition = ProjectDefinition(
            name = "PetitMeow",
            version = "0.3.4",
            controllers = listOf(ControllerDefinition(name = "petit_android")),
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("./resource"))),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    description = null,
                    groups = emptyList(),
                    optionNames = listOf("PatrolDuration"),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = listOf("petit_android"),
                    resources = emptyList(),
                    defaultCheck = true,
                ),
            ),
            groups = emptyList(),
            options = mapOf(
                "PatrolDuration" to OptionDefinition.Select(
                    name = "PatrolDuration",
                    label = "Patrol Duration",
                    description = null,
                    cases = listOf(
                        OptionCaseDefinition(
                            name = "15m",
                            label = "15 min",
                            description = null,
                            pipelineOverride = JsonObject(emptyMap()),
                            childOptionNames = emptyList(),
                        ),
                        OptionCaseDefinition(
                            name = "30m",
                            label = "30 min",
                            description = null,
                            pipelineOverride = patrolPatch,
                            childOptionNames = emptyList(),
                        ),
                    ),
                    defaultCase = "15m",
                ),
            ),
            templates = listOf(
                ConfigurationTemplate(
                    name = "fishing_suite",
                    label = "Fishing Suite",
                    description = null,
                    tasks = listOf(
                        TemplateTask(
                            taskName = "PetitCoastalFishing",
                            enabled = true,
                            optionValues = emptyMap(),
                        ),
                    ),
                ),
            ),
        )

        val remembered = mapOf(
            "PetitCoastalFishing" to mapOf("PatrolDuration" to OptionValue.SingleCase("30m")),
        )
        val createdFromPreset = ConfigurationResolver.createFromTemplate(
            definition = definition,
            templateName = "fishing_suite",
            rememberedTaskOptions = remembered,
        )
        assertNotNull(createdFromPreset)
        assertEquals(
            OptionValue.SingleCase("30m"),
            createdFromPreset!!.tasks.single().optionValues["PatrolDuration"],
        )

        val userConfig = UserConfiguration(
            initialized = true,
            configurations = listOf(createdFromPreset),
            activeConfigurationId = createdFromPreset.id,
            rememberedTaskOptions = remembered,
        )

        // Verify MirroringUserConfigurationSerializer writes recoverable `.bak` mirror.
        val dir = Files.createTempDirectory("maafw-mirror-test").toFile()
        try {
            val primaryFile = dir.resolve("user_configuration.pb")
            val serializer = MirroringUserConfigurationSerializer { primaryFile }
            serializer.writeTo(userConfig, ByteArrayOutputStream())
            val recovered = PiBackupMirror.recoverFromMirrorOrNull(
                primaryFile,
                UserConfigurationSerializer::decodeEnvelopeText,
            )
            assertNotNull(recovered)
            assertEquals(remembered, recovered!!.rememberedTaskOptions)
        } finally {
            dir.deleteRecursively()
        }

        // Verify RunPlanBuilder keeps all base `custom_action_param` fields alongside the 30m override.
        val planResult = RunPlanBuilder.build(
            definition = definition,
            config = userConfig,
            basePipelineNodes = mapOf("PetitCoastalFishing" to baseNode),
        )
        assertTrue(planResult is RunPlanResult.Success)
        val mergedParam = (planResult as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject

        assertEquals(30, mergedParam["patrol_minutes"]!!.jsonPrimitive.int)
        assertEquals(20, mergedParam["max_catches"]!!.jsonPrimitive.int)
        assertTrue(mergedParam["auto_eat"]!!.jsonPrimitive.boolean)
        assertTrue(mergedParam["gentle_redline"]!!.jsonPrimitive.boolean)
    }
}
