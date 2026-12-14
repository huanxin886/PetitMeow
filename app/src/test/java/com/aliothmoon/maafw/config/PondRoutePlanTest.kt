package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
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
        assertFalse(patch.containsKey("PetitRiverFishing"))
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
            assertEquals("white_line", p.getValue("route_material").jsonPrimitive.content)
            assertEquals("07:00-16:00", p.getValue("sun_hours").jsonPrimitive.content)
            assertEquals("v034_classic", p.getValue("cast_strategy").jsonPrimitive.content)
            assertEquals("20", p.getValue("max_catches").jsonPrimitive.content)
        }
    }

    @Test
    fun pondControlsReachOnlyTheNewActionIncludingSunHours() {
        for (strategy in listOf("v034_classic", "mobile_refined", "center_recheck", "flick_cast")) {
            val p = parameters(pondPlan(mapOf(
                "PondFish_CastStrategy" to OptionValue.SingleCase(strategy),
                "PondFish_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to "06:30-18:15")),
                "PondFish_MaxCatches" to OptionValue.Inputs(mapOf("max_catches" to "6")),
                "PondFish_AutoEat" to OptionValue.SingleCase("off"),
                "PondFish_UseOnnx" to OptionValue.SingleCase("off"),
                "PondFish_TargetQuality" to OptionValue.SingleCase("golden"),
            ), hd = true))
            assertEquals(strategy, p.getValue("cast_strategy").jsonPrimitive.content)
            assertEquals("06:30-18:15", p.getValue("sun_hours").jsonPrimitive.content)
            assertEquals("6", p.getValue("max_catches").jsonPrimitive.content)
            assertEquals("false", p.getValue("auto_eat").jsonPrimitive.content)
            assertEquals("false", p.getValue("use_onnx").jsonPrimitive.content)
            assertEquals("golden", p.getValue("target_quality").jsonPrimitive.content)
        }
        assertTrue(
            pondPlan(mapOf("PondFish_SunHours" to OptionValue.Inputs(mapOf("sun_hours" to "25:00-16:00"))), hd = false)
                is RunPlanResult.Invalid,
        )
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
}
