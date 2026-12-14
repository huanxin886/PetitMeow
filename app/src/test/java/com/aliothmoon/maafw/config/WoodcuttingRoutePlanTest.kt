package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.config.backup.ConfigImport
import com.aliothmoon.maafw.config.backup.ConfigImportParse
import com.aliothmoon.maafw.config.backup.ConfigImportParser
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.File
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class WoodcuttingRoutePlanTest {
    private val root = File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")
    private val ready = ProjectLoader(DirectoryProjectSource(root)).load() as ProjectLoadResult.Ready
    private val definition = ready.definition
    private val wood = "PetitAutoWoodcutting"
    private val id = RunConfigurationId("woodcutting-route")
    private val oldMapOption = mapOf(
        "Wood_IslandId" to OptionValue.Inputs(mapOf("island_id" to "legacy")),
        "Wood_AutoInitIfMissing" to OptionValue.SingleCase("on"),
        "Wood_ResetDailyProgress" to OptionValue.SingleCase("on"),
        "Wood_TargetsPerReprobe" to OptionValue.Inputs(mapOf("targets_per_reprobe" to "7")),
    )
    private val ignoredMapFields = setOf(
        "island_id", "auto_init_if_missing", "reset_daily_progress", "targets_per_reprobe",
        "sigma_reprobe_thresh", "auto_update_on_low_ncc", "assume_min_zoom", "manual_zoom_grace_s",
    )

    private fun plan(configuration: RunConfiguration, hd: Boolean): RunPlanResult {
        val bundles = listOf(File(root, "resource")) + if (hd) listOf(File(root, "resource_1080p")) else emptyList()
        return RunPlanBuilder.build(
            definition,
            UserConfiguration(
                initialized = true,
                configurations = listOf(configuration),
                activeConfigurationId = configuration.id,
            ),
            basePipelineNodes = PiPipelineDeepMerger.loadBasePipelineNodes(bundles),
        )
    }

    private fun singleTask(options: Map<String, OptionValue> = emptyMap()) =
        RunConfiguration(id, "Woodcutting", listOf(ConfiguredTask(wood, true, options, instanceId = "wood")))

    private fun woodParam(result: RunPlanResult): JsonObject {
        assertTrue("Expected executable woodcutting plan, got $result", result is RunPlanResult.Success)
        val task = (result as RunPlanResult.Success).plan.tasks.single()
        assertEquals(wood, task.taskName)
        assertEquals(wood, task.entry)
        val patch = task.pipelineOverrides.single()
        val param = patch.getValue(wood).jsonObject.getValue("custom_action_param").jsonObject
        assertTrue("Legacy map fields leaked into agent: $param", param.keys.intersect(ignoredMapFields).isEmpty())
        return param
    }

    @Test
    fun woodcuttingPresetAndNewTaskRunOnWhiteLineWithoutMapOnBothResourceTiers() {
        val preset = checkNotNull(ConfigurationResolver.createFromTemplate(definition, "AutoWoodcutting"))
        assertFalse(preset.tasks.any { it.taskName == "PetitIslandMapInit" })
        for (hd in listOf(false, true)) {
            val param = woodParam(plan(preset, hd))
            assertEquals("shake_then_chop", param.getValue("species_mode").jsonPrimitive.content)
            assertEquals("07:00-16:00", param.getValue("sun_hours").jsonPrimitive.content)
            val fresh = woodParam(plan(singleTask(), hd))
            assertEquals("all", fresh.getValue("species_mode").jsonPrimitive.content)
            assertEquals("cv", fresh.getValue("line_detector").jsonPrimitive.content)
            assertEquals("07:00-16:00", fresh.getValue("sun_hours").jsonPrimitive.content)
        }
        val legacyPreset = preset.copy(tasks = listOf(ConfiguredTask("PetitIslandMapInit", false)) + preset.tasks)
        assertEquals("shake_then_chop", woodParam(plan(legacyPreset, hd = false)).getValue("species_mode").jsonPrimitive.content)
        assertTrue(definition.task("PetitIslandMapInit") != null)
        assertTrue(definition.task("PetitIslandMapUpdate") != null)
    }

    @Test
    fun treeChoppingLineDetectorDefaultsCvAllowsAiAndRejectsUnknown() {
        val defTask = checkNotNull(definition.task(wood))
        assertTrue("Task $wood must bind TreeChopping_LineDetector", "TreeChopping_LineDetector" in defTask.optionNames)

        val cvParam = woodParam(plan(singleTask(mapOf("TreeChopping_LineDetector" to OptionValue.SingleCase("cv"))), hd = false))
        assertEquals("cv", cvParam.getValue("line_detector").jsonPrimitive.content)

        val aiParam = woodParam(plan(singleTask(mapOf("TreeChopping_LineDetector" to OptionValue.SingleCase("ai"))), hd = true))
        assertEquals("ai", aiParam.getValue("line_detector").jsonPrimitive.content)

        val badCase = plan(singleTask(mapOf("TreeChopping_LineDetector" to OptionValue.SingleCase("invalid"))), hd = false)
        assertTrue(badCase is RunPlanResult.Invalid)
        val badType = plan(singleTask(mapOf("TreeChopping_LineDetector" to OptionValue.Inputs(emptyMap()))), hd = false)
        assertTrue(badType is RunPlanResult.Invalid)
    }

    @Test
    fun legacyModesReachNativeGuardUnchangedAndOldMapFieldsAreNotForwarded() {
        for (mode in listOf("all", "shake_then_chop", "shake_only", "fruit_only", "plain_only")) {
            val options = oldMapOption + ("Wood_SpeciesMode" to OptionValue.SingleCase(mode))
            val param = woodParam(plan(singleTask(options), hd = false))
            assertEquals(mode, param.getValue("species_mode").jsonPrimitive.content)
        }
    }

    @Test
    fun unknownLegacyModeDoesNotBecomeChopAll() {
        val result = plan(singleTask(mapOf("Wood_SpeciesMode" to OptionValue.SingleCase("unknown-old-mode"))), hd = false)
        assertTrue(result is RunPlanResult.Invalid)
        val resultWrongType = plan(singleTask(mapOf("Wood_SpeciesMode" to OptionValue.Inputs(emptyMap()))), hd = false)
        assertTrue(resultWrongType is RunPlanResult.Invalid)
    }

    @Test
    fun daylightHoursAreValidatedAndSurviveDeepMergeWithTheOtherControls() {
        val options = mapOf(
            "Wood_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to "06:30-18:40")),
            "Wood_MaxTrees" to OptionValue.Inputs(mapOf("max_trees" to "9")),
            "Wood_MaxTotalMinutes" to OptionValue.Inputs(mapOf("max_total_minutes" to "21")),
            "Wood_AutoEat" to OptionValue.SingleCase("off"),
        )
        val param = woodParam(plan(singleTask(options), hd = true))
        assertEquals("06:30-18:40", param.getValue("sun_hours").jsonPrimitive.content)
        assertEquals("9", param.getValue("max_trees").jsonPrimitive.content)
        assertEquals("21", param.getValue("max_total_minutes").jsonPrimitive.content)
        assertEquals("false", param.getValue("auto_eat").jsonPrimitive.content)
        for (bad in listOf("24:00-16:00", "07:61-16:00", "7:00-16:00", "07:00 - 16:00")) {
            val badOption = mapOf("Wood_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to bad)))
            assertTrue("accepted malformed hours $bad", plan(singleTask(badOption), hd = false) is RunPlanResult.Invalid)
        }
    }

    @Test
    fun mxuRouteChoicesFailClosedThroughSavedConfigurationAndScheduledTarget() {
        fun parse(task: String, key: String, value: String?): ConfigImport.FromMxu {
            val options = if (value == null) "{}" else """{"$key":$value}"""
            val parsed = ConfigImportParser.parse(
                """
                {"instances":[{"name":"Safe route","tasks":[{"taskName":"$task","enabled":true,
                "optionValues":$options}],
                "schedulePolicies":[{"id":"demo","name":"Run","weekdays":[1],"hours":[8]}]}],"settings":{}}
                """.trimIndent(),
                "route-import.json",
                definition,
                UserConfiguration(initialized = true),
            )
            return (parsed as ConfigImportParse.Parsed).import as ConfigImport.FromMxu
        }
        for ((task, key, valid) in listOf(
            Triple(wood, "Wood_SpeciesMode", "shake_only"),
            Triple("PetitInlandLakeFishing", "PondFish_RouteMaterial", "white_line"),
        )) {
            for (bad in listOf(
                """{"type":"select","caseName":"old_invalid"}""",
                """{"type":"checkbox","caseNames":["$valid"]}""",
                """{"type":"switch","value":true}""",
                "null",
            )) {
                val imported = parse(task, key, bad).result
                val saved = imported.applyTo(UserConfiguration(), definition).configurations.single()
                assertEquals(saved.id.value, imported.schedules.single().runConfigurationId)
                assertTrue(imported.skipped.options > 0)
                assertTrue(saved.tasks.single().enabled)
                assertTrue("explicit bad choice must not run: $bad", plan(saved, false) is RunPlanResult.Invalid)
                val corrected = saved.copy(tasks = saved.tasks.map {
                    it.copy(optionValues = it.optionValues + (key to OptionValue.SingleCase(valid)))
                })
                assertTrue(plan(corrected, false) is RunPlanResult.Success)
            }
            val selected = parse(task, key, """{"type":"select","caseName":"$valid"}""").result
            assertEquals(OptionValue.SingleCase(valid), selected.configurations.single().tasks.single().optionValues[key])
            assertTrue(plan(selected.configurations.single(), false) is RunPlanResult.Success)
            val absent = parse(task, key, null).result
            assertTrue(key !in absent.configurations.single().tasks.single().optionValues)
            assertTrue(plan(absent.configurations.single(), false) is RunPlanResult.Success)
        }
    }
}
