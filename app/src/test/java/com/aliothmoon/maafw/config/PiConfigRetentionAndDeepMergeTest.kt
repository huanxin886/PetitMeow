package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfigurationTemplate
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TemplateTask
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.EngageResult
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunContext
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogComposer
import com.aliothmoon.maafw.runner.RunLogContext
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RuntimeTask
import com.aliothmoon.maafw.runner.SqliteRunTelemetryHook
import com.aliothmoon.maafw.runner.splitUserFacing
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore.Companion.MODULE_CONFIG_ACK
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore.Companion.MODULE_CONFIG_DISPATCH
import io.github.huanxin886.petitmeow.core.logging.SqliteLogBackend
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.ByteArrayOutputStream
import java.nio.file.Files
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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

    @Test
    fun `injected _petit_stamp preserves user overrides and verifies C++ @@PETIT CONFIG_ACK@@ end to end`() = runBlocking {
        val baseNodes = mapOf(
            "PetitCoastalFishing" to (Json.parseToJsonElement(
                """
                {
                  "action": "Custom",
                  "custom_action": "PetitCoastalFishing",
                  "custom_action_param": {
                    "max_catches": 20,
                    "patrol_minutes": 15,
                    "auto_eat": true
                  }
                }
                """.trimIndent(),
            ) as JsonObject),
        )
        val userOverlay = listOf(
            Json.parseToJsonElement(
                """{"PetitCoastalFishing":{"custom_action_param":{"max_catches":45}}}""",
            ) as JsonObject,
        )
        val mergedOverrides = PiPipelineDeepMerger.mergeWithBaseParams(baseNodes, userOverlay)

        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "0.3.4",
            controller = ControllerDefinition(name = "petit_android"),
            resource = ResourceDefinition(name = "default", paths = listOf("./resource")),
            runConfigurationId = RunConfigurationId("cfg-1"),
            tasks = listOf(
                RuntimeTask(
                    taskName = "PetitCoastalFishing",
                    entry = "PetitCoastalFishing",
                    pipelineOverrides = mergedOverrides,
                ),
            ),
        )
        val sessionId = "exec-e2e-20261211"
        val stamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = sessionId,
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = mergedOverrides,
        )
        val injected = PiPipelineDeepMerger.injectStampIntoOverrides(
            baseNodes = baseNodes,
            entryNode = "PetitCoastalFishing",
            mergedOverrides = mergedOverrides,
            stamp = stamp,
        )
        val finalParam = injected.single()["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject
        // User override (45) and base field (auto_eat=true) must both survive _petit_stamp injection!
        assertEquals(45, finalParam["max_catches"]!!.jsonPrimitive.int)
        assertEquals(15, finalParam["patrol_minutes"]!!.jsonPrimitive.int)
        assertTrue(finalParam["auto_eat"]!!.jsonPrimitive.boolean)
        val stampJson = finalParam["_petit_stamp"]!!.jsonObject
        assertEquals(stamp.configHash, stampJson["configHash"]!!.jsonPrimitive.content)

        val memRows = java.util.Collections.synchronizedList(mutableListOf<LogEvent>())
        val fakeBackend = object : SqliteLogBackend {
            override fun initializeSchema() = Unit
            override fun insertBatch(events: List<LogEvent>) {
                synchronized(memRows) { memRows += events }
            }
            override fun query(filter: LogQueryFilter): List<LogEvent> = synchronized(memRows) { memRows.toList() }
            override fun pruneOldestBeyond(maxRows: Int): Int = 0
            override fun countAll(): Int = synchronized(memRows) { memRows.size }
            override fun close() = Unit
        }
        val logStore = SingleWriterLogStore(backend = fakeBackend)
        val hook = SqliteRunTelemetryHook(
            logStore = logStore,
            scope = CoroutineScope(Dispatchers.Unconfined),
            clock = { 1_700_000_000_000L },
        )
        val runCtx = RunContext(
            trigger = RunTrigger.Manual,
            runMode = RunMode.BACKGROUND,
            plan = plan,
            journal = DiscardingRunJournal,
            executionId = sessionId,
        )
        val engaged = hook.engage(runCtx) as EngageResult.Engaged

        // Simulate batched stdout from C++ agent containing @@PETIT:CONFIG_ACK@@ + @@PETIT:INFO@@.
        val batchedStdout = RunnerEvent.AgentOutput(
            line = """@@PETIT:CONFIG_ACK@@ {"sessionId":"$sessionId","taskName":"PetitCoastalFishing","appliedConfigHash":"${stamp.configHash}","ortAllowSpinningDisabled":true,"appliedSummary":"PetitCoastalFishing:max_catches=45"}""" +
                "\n@@PETIT:INFO@@ 海岸短周期步进启动",
            fromStderr = false,
        )
        val splitEvents = batchedStdout.splitUserFacing()
        assertEquals(2, splitEvents.size)

        val composer = RunLogComposer(onMetric = null)
        // Machine CONFIG_ACK line is silently intercepted (returns null) and routed to SQLite verification.
        assertNull(composer.compose(splitEvents[0], id = 1L, atMillis = 100L, context = RunLogContext()))
        val userEntry = composer.compose(splitEvents[1], id = 2L, atMillis = 101L, context = RunLogContext())
        assertNotNull(userEntry)

        for (attempt in 0 until 40) {
            val hasAck = synchronized(memRows) { memRows.any { it.module == MODULE_CONFIG_ACK } }
            if (hasAck) break
            delay(15)
        }
        engaged.release.invoke(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))

        val snapshot = logStore.query(LogQueryFilter())
        assertTrue(snapshot.any { it.module == MODULE_CONFIG_DISPATCH && it.configHash == stamp.configHash })
        assertTrue(
            snapshot.any {
                it.module == MODULE_CONFIG_ACK &&
                    it.level == LogLevel.INFO &&
                    it.configHash == stamp.configHash
            },
        )
    }
}
