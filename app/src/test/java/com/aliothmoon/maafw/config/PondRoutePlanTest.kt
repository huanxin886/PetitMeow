package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskMaturity
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.PetitTaskDependencyRegistry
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

class PondRoutePlanTest {
    private val pond = "PetitInlandLakeFishing"
    private val root = File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")
    private val definition = (ProjectLoader(DirectoryProjectSource(root)).load() as ProjectLoadResult.Ready).definition

    private fun baseNodes(hd: Boolean): Map<String, JsonObject> {
        val bundles = listOf(File(root, "resource")) + if (hd) listOf(File(root, "resource_1080p")) else emptyList()
        return PiPipelineDeepMerger.loadBasePipelineNodes(bundles)
    }

    private fun plan(configuration: RunConfiguration, hd: Boolean): RunPlanResult {
        return RunPlanBuilder.build(
            definition,
            UserConfiguration(
                initialized = true,
                configurations = listOf(configuration),
                activeConfigurationId = configuration.id,
            ),
            basePipelineNodes = baseNodes(hd),
        )
    }

    private fun pondPlan(options: Map<String, OptionValue>, hd: Boolean): RunPlanResult {
        val task = ConfiguredTask(pond, true, options, instanceId = "pond")
        return plan(RunConfiguration(RunConfigurationId("pond"), "Pond", listOf(task)), hd)
    }

    private fun parameters(result: RunPlanResult): JsonObject {
        assertTrue("Invalid PI result: $result", result is RunPlanResult.Success)
        val task = (result as RunPlanResult.Success).plan.tasks.single()
        assertEquals(pond, task.entry)
        assertEquals(pond, task.taskName)
        val patch = task.pipelineOverrides.single()
        patch["PetitRiverFishing"]?.jsonObject?.let { riverPatch ->
            assertEquals(setOf("custom_action_param"), riverPatch.keys)
            val riverParam = riverPatch.getValue("custom_action_param").jsonObject
            val baseRiverParam = baseNodes(hd = false)
                .getValue("PetitRiverFishing")
                .getValue("custom_action_param").jsonObject
            val nonUnifiedRiverParam = riverParam.filterKeys { !it.startsWith("unified_footprints_") }
            assertEquals(
                "Pond options must not leak into PetitRiverFishing",
                baseRiverParam,
                nonUnifiedRiverParam,
            )
        }
        val param = patch.getValue(pond).jsonObject.getValue("custom_action_param").jsonObject
        assertFalse(param.containsKey("use_cached_map"))
        return param
    }

    @Test
    fun pondPresetIsIndependentAndRequiresAnActiveWorld() {
        val preset = checkNotNull(ConfigurationResolver.createFromTemplate(definition, "InlandLakeFishing"))
        assertTrue(PetitTaskDependencyRegistry.resolve(pond).requiresWorldReady)
        assertTrue(definition.task("PetitRiverFishing") != null)
        for (hd in listOf(false, true)) {
            val p = parameters(plan(preset, hd))
            assertEquals("white_line", p.getValue("nav_mode").jsonPrimitive.content)
            assertEquals("white_line", p.getValue("route_material").jsonPrimitive.content)
            assertEquals("07:00-16:00", p.getValue("sun_hours").jsonPrimitive.content)
            assertEquals("v040_adaptive", p.getValue("cast_strategy").jsonPrimitive.content)
            assertFalse("max_catches" in p)
            assertFalse("patrol_minutes" in p)
            assertEquals("false", p.getValue("custom_stop").jsonPrimitive.content)
            assertEquals("true", p.getValue("enable_sprint").jsonPrimitive.content)
            assertEquals("false", p.getValue("nn_white_line_fast_path").jsonPrimitive.content)
        }
    }

    @Test
    fun pondEnableSprintDefaultsOnAndWiresSwitchOnOff() {
        val defTask = checkNotNull(definition.task(pond))
        assertTrue("Task $pond must bind PondFish_EnableSprint", "PondFish_EnableSprint" in defTask.optionNames)

        val defaultParam = parameters(pondPlan(emptyMap(), hd = false))
        assertEquals("true", defaultParam.getValue("enable_sprint").jsonPrimitive.content)

        val sprintOn = parameters(pondPlan(mapOf("PondFish_EnableSprint" to OptionValue.SingleCase("on")), hd = true))
        assertEquals("true", sprintOn.getValue("enable_sprint").jsonPrimitive.content)

        val sprintOff = parameters(pondPlan(mapOf("PondFish_EnableSprint" to OptionValue.SingleCase("off")), hd = false))
        assertEquals("false", sprintOff.getValue("enable_sprint").jsonPrimitive.content)
    }

    @Test
    fun pondNnWhiteLineFastPathDefaultsOffAndWiresSwitchOnOff() {
        val defTask = checkNotNull(definition.task(pond))
        assertTrue("Task $pond must bind PondFish_NavMode", "PondFish_NavMode" in defTask.optionNames)
        val navModeOpt = definition.options["PondFish_NavMode"] as? OptionDefinition.Select
        assertTrue(
            "PondFish_NavMode(white_line) must bind PondFish_NnWhiteLineFastPath",
            navModeOpt?.cases?.firstOrNull { it.name == "white_line" }?.childOptionNames?.contains("PondFish_NnWhiteLineFastPath") == true,
        )

        val defaultParam = parameters(pondPlan(emptyMap(), hd = false))
        assertEquals("false", defaultParam.getValue("nn_white_line_fast_path").jsonPrimitive.content)

        val fastPathOn = parameters(
            pondPlan(mapOf("PondFish_NnWhiteLineFastPath" to OptionValue.SingleCase("on")), hd = true),
        )
        assertEquals("true", fastPathOn.getValue("nn_white_line_fast_path").jsonPrimitive.content)

        val fastPathOff = parameters(
            pondPlan(mapOf("PondFish_NnWhiteLineFastPath" to OptionValue.SingleCase("off")), hd = false),
        )
        assertEquals("false", fastPathOff.getValue("nn_white_line_fast_path").jsonPrimitive.content)
    }

    @Test
    fun pondControlsReachOnlyTheNewActionIncludingSunHours() {
        assertFalse("PondFish_MaxCatches" in definition.options)
        assertFalse("PondFish_PatrolMinutes" in definition.options)
        for (strategy in listOf("v034_classic", "mobile_refined", "center_recheck", "flick_cast", "v037_fast_precise", "v040_adaptive")) {
            val p = parameters(pondPlan(mapOf(
                "PondFish_CastStrategy" to OptionValue.SingleCase(strategy),
                "PondFish_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to "06:30-18:15")),
                "PondFish_CustomStop" to OptionValue.SingleCase("on"),
                "PondFish_CustomStopLimits" to OptionValue.Inputs(mapOf("custom_target_catches" to "6")),
                "PondFish_AutoEat" to OptionValue.SingleCase("off"),
                "PondFish_UseOnnx" to OptionValue.SingleCase("off"),
                "PondFish_TargetQuality" to OptionValue.SingleCase("golden"),
            ), hd = true))
            assertEquals(strategy, p.getValue("cast_strategy").jsonPrimitive.content)
            assertEquals("06:30-18:15", p.getValue("sun_hours").jsonPrimitive.content)
            assertEquals("true", p.getValue("custom_stop").jsonPrimitive.content)
            assertEquals("6", p.getValue("custom_target_catches").jsonPrimitive.content)
            assertEquals("false", p.getValue("auto_eat").jsonPrimitive.content)
            assertEquals("false", p.getValue("use_onnx").jsonPrimitive.content)
            assertEquals("golden", p.getValue("target_quality").jsonPrimitive.content)
        }
        assertTrue(
            pondPlan(mapOf("PondFish_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to "25:00-16:00"))), hd = false)
                is RunPlanResult.Invalid,
        )
        val gpParam = parameters(
            pondPlan(mapOf("PondFish_TargetQuality" to OptionValue.SingleCase("gold_priority")), hd = false),
        )
        assertEquals("gold_priority", gpParam.getValue("target_quality").jsonPrimitive.content)
        assertEquals("v040_adaptive", gpParam.getValue("cast_strategy").jsonPrimitive.content)
    }

    @Test
    fun everyPavingMaterialAndCustomRedWrapWithSpacesSurvivePipelineBoundaryM03() {
        val key = "PondFish_RouteMaterial"
        for (material in listOf("urban_asphalt", "retro_street", "square_stone", "fan_stone", "multi_road")) {
            val p = parameters(pondPlan(mapOf(key to OptionValue.SingleCase(material)), hd = false))
            assertEquals(material, p.getValue("route_material").jsonPrimitive.content)
            assertFalse("custom_hsv" in p)
        }
        fun custom(v: String) = pondPlan(mapOf(
            key to OptionValue.SingleCase("custom"),
            "PondFish_CustomHSV" to OptionValue.Inputs(mapOf("custom_hsv" to v)),
        ), hd = true)

        // [M-03] 必增回归单测：支持空格与红区跨 0° 回绕（如 166-12, 40-140, 50-200）
        val wrapAndSpaces = " 166-12, 40-140, 50-200 ; 40 - 80 , 70 - 180 , 30 - 200 "
        val p = parameters(custom(wrapAndSpaces))
        assertEquals("custom", p.getValue("route_material").jsonPrimitive.content)
        assertEquals(wrapAndSpaces, p.getValue("custom_hsv").jsonPrimitive.content)

        // 越界、S/V 倒置、非法材质仍严格拦截
        assertTrue(custom("0-180,0-30,0-255") is RunPlanResult.Invalid)
        assertTrue(custom("0-10,0-30,0-256") is RunPlanResult.Invalid)
        assertTrue(custom("0-10,40-30,0-255") is RunPlanResult.Invalid)
        assertTrue(custom("0-10,0-30,200-100") is RunPlanResult.Invalid)
        val invalidRoute = mapOf(key to OptionValue.SingleCase("unknown"))
        assertTrue(pondPlan(invalidRoute, hd = false) is RunPlanResult.Invalid)
    }

    @Test
    fun radiantScreenshotOptionsWireAcrossAllFishingTasksAndRejectUnsafePaths() {
        val taskPrefixPairs = listOf(
            "PetitInlandLakeFishing" to "PondFish",
            "PetitCoastalFishing" to "CoastalFish",
            "PetitRiverFishing" to "RiverFish",
            "PetitFixedFishing" to "Fishing",
        )
        for ((taskName, prefix) in taskPrefixPairs) {
            val toggleKey = "${prefix}_RadiantScreenshot"
            val dirKey = "${prefix}_RadiantScreenshotDir"
            val maskKey = "${prefix}_RadiantScreenshotMaskUid"

            val defTask = checkNotNull(definition.task(taskName))
            assertTrue("Task $taskName must bind $toggleKey", toggleKey in defTask.optionNames)

            // 1. 默认关闭，且下发 auto_radiant_screenshot=false
            val defaultTask = ConfiguredTask(taskName, true, emptyMap(), instanceId = "default-$taskName")
            val defaultRes = plan(RunConfiguration(RunConfigurationId("d-$taskName"), "Default", listOf(defaultTask)), hd = false)
            assertTrue("Default plan should succeed for $taskName: $defaultRes", defaultRes is RunPlanResult.Success)
            val defaultParam = (defaultRes as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single().getValue(taskName).jsonObject.getValue("custom_action_param").jsonObject
            assertEquals("false", defaultParam.getValue("auto_radiant_screenshot").jsonPrimitive.content)

            // 2. 开启并配置安全相对目录与关闭 UID 遮挡
            val enabledTask = ConfiguredTask(
                taskName = taskName,
                enabled = true,
                optionValues = mapOf(
                    toggleKey to OptionValue.SingleCase("on"),
                    dirKey to OptionValue.Inputs(mapOf("radiant_screenshot_dir" to "overrides/custom_radiant")),
                    maskKey to OptionValue.SingleCase("off"),
                ),
                instanceId = "enabled-$taskName",
            )
            val enabledRes = plan(RunConfiguration(RunConfigurationId("e-$taskName"), "Enabled", listOf(enabledTask)), hd = true)
            assertTrue("Enabled plan should succeed for $taskName: $enabledRes", enabledRes is RunPlanResult.Success)
            val enabledParam = (enabledRes as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single().getValue(taskName).jsonObject.getValue("custom_action_param").jsonObject
            assertEquals("true", enabledParam.getValue("auto_radiant_screenshot").jsonPrimitive.content)
            assertEquals("overrides/custom_radiant", enabledParam.getValue("radiant_screenshot_dir").jsonPrimitive.content)
            assertEquals("false", enabledParam.getValue("radiant_screenshot_mask_uid").jsonPrimitive.content)

            // 3. 拦截路径遍历、受限系统目录与非法通配符
            for (badDir in listOf("../escape", "overrides/../../etc", "/system/bin", "bad*glob", "line1\nline2")) {
                val badTask = ConfiguredTask(
                    taskName = taskName,
                    enabled = true,
                    optionValues = mapOf(
                        toggleKey to OptionValue.SingleCase("on"),
                        dirKey to OptionValue.Inputs(mapOf("radiant_screenshot_dir" to badDir)),
                    ),
                    instanceId = "bad-$taskName",
                )
                val badRes = plan(RunConfiguration(RunConfigurationId("b-$taskName"), "Bad", listOf(badTask)), hd = false)
                assertTrue("Unsafe path '$badDir' must be rejected for $taskName", badRes is RunPlanResult.Invalid)
            }
        }
    }

    @Test
    fun pondVisitWhitelistAndSixPondTasksWireEndToEnd() {
        val pondTask = checkNotNull(definition.task(pond))
        assertTrue("Task $pond must bind PondFish_AutoAcceptVisit", "PondFish_AutoAcceptVisit" in pondTask.optionNames)

        val defaultPond = parameters(pondPlan(emptyMap(), hd = false))
        assertEquals("false", defaultPond.getValue("auto_accept_visit").jsonPrimitive.content)

        val visitOn = parameters(
            pondPlan(
                mapOf(
                    "PondFish_AutoAcceptVisit" to OptionValue.SingleCase("on"),
                    "PondFish_VisitWhitelist" to OptionValue.Inputs(mapOf("visit_whitelist" to "Alice；Bob")),
                ),
                hd = true,
            ),
        )
        assertEquals("true", visitOn.getValue("auto_accept_visit").jsonPrimitive.content)
        assertEquals("Alice；Bob", visitOn.getValue("visit_whitelist").jsonPrimitive.content)

        for (taskName in listOf("PetitSixPondFishing", "PetitSixPondCalibrate")) {
            val defTask = checkNotNull(definition.task(taskName))
            assertTrue("Expected $taskName to require world ready", PetitTaskDependencyRegistry.resolve(taskName).requiresWorldReady)
            assertEquals(TaskMaturity.EXPERIMENTAL, defTask.maturity)
        }

        val sixTask = ConfiguredTask(
            taskName = "PetitSixPondFishing",
            enabled = true,
            optionValues = mapOf(
                "SixPond_RouteOnly" to OptionValue.SingleCase("on"),
                "SixPond_StopLimits" to OptionValue.Inputs(mapOf("max_catches" to "24", "laps" to "3")),
                "SixPond_TargetQuality" to OptionValue.SingleCase("gold_priority"),
            ),
            instanceId = "six-pond-1",
        )
        val sixRes = plan(RunConfiguration(RunConfigurationId("six"), "SixPond", listOf(sixTask)), hd = false)
        assertTrue("SixPond plan should succeed: $sixRes", sixRes is RunPlanResult.Success)
        val sixParam = (sixRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single().getValue("PetitSixPondFishing").jsonObject
            .getValue("custom_action_param").jsonObject
        assertEquals("v040_adaptive", sixParam.getValue("cast_strategy").jsonPrimitive.content)
        assertEquals("true", sixParam.getValue("route_only").jsonPrimitive.content)
        assertEquals("24", sixParam.getValue("max_catches").jsonPrimitive.content)
        assertEquals("3", sixParam.getValue("laps").jsonPrimitive.content)
        assertEquals("gold_priority", sixParam.getValue("target_quality").jsonPrimitive.content)

        val calTask = ConfiguredTask(
            taskName = "PetitSixPondCalibrate",
            enabled = true,
            optionValues = mapOf("SixPondCal_Mode" to OptionValue.SingleCase("pool2")),
            instanceId = "six-cal-1",
        )
        val calRes = plan(RunConfiguration(RunConfigurationId("six-cal"), "SixCal", listOf(calTask)), hd = true)
        assertTrue("SixPondCalibrate plan should succeed: $calRes", calRes is RunPlanResult.Success)
        val calParam = (calRes as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single().getValue("PetitSixPondCalibrate").jsonObject
            .getValue("custom_action_param").jsonObject
        assertEquals("pool2", calParam.getValue("calibration").jsonPrimitive.content)
    }
}
