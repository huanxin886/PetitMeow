package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionEditorState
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
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class CoastalPickupOptionTreeTest {

    private val root = File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")
    private val definition = (ProjectLoader(DirectoryProjectSource(root)).load() as ProjectLoadResult.Ready).definition

    private fun resolvePickupOptions(values: Map<String, OptionValue>): List<OptionEditorState> {
        val cfg = RunConfiguration(
            id = RunConfigurationId("cp-opt-test"),
            name = "CP",
            tasks = listOf(ConfiguredTask("PetitCoastalPickup", true, values, instanceId = "inst-cp")),
        )
        val resolved = ConfigurationResolver.resolve(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(cfg),
                activeConfigurationId = cfg.id,
            ),
        )
        return resolved.activeConfiguration!!.tasks.single().options
    }

    @Test
    fun `four nav modes control AutoHybridRoute and FilterMode visibility accurately`() {
        // 1. 默认模式为 hybrid_pd_map，显式展开 CoastalPickup_AutoHybridRoute(默认 on) 与 CoastalPickup_FilterMode(含 none)
        val defaultOpts = resolvePickupOptions(emptyMap())
        assertFalse(
            "CoastalPickup_FilterMode must be mounted under NavMode cases rather than top-level task options",
            defaultOpts.any { it.name == "CoastalPickup_FilterMode" },
        )
        val navDefault = defaultOpts.first { it.name == "CoastalPickup_NavMode" }
        assertEquals("hybrid_pd_map", navDefault.activeCases.single().name)
        val hybridChildren = navDefault.activeCases.flatMap { it.children }
        assertEquals(
            listOf("CoastalPickup_AutoHybridRoute", "CoastalPickup_FilterMode"),
            hybridChildren.map { it.name },
        )
        val autoHybrid = hybridChildren.first { it.name == "CoastalPickup_AutoHybridRoute" }
        assertEquals("on", autoHybrid.activeCases.single().name)
        val filterOpt = hybridChildren.first { it.name == "CoastalPickup_FilterMode" }
        assertEquals("shell_coral", filterOpt.activeCases.single().name)
        assertTrue(
            "CoastalPickup_FilterMode must offer explicit 'none' option",
            filterOpt.cases.any { it.name == "none" },
        )

        // 2. 纯 P/PD (coastal_visual) 同时隐藏 AutoHybridRoute 与 FilterMode（强制禁捡贝壳/珊瑚枝）
        val visualOpts = resolvePickupOptions(
            mapOf("CoastalPickup_NavMode" to OptionValue.SingleCase("coastal_visual")),
        )
        val navVisual = visualOpts.first { it.name == "CoastalPickup_NavMode" }
        assertEquals("coastal_visual", navVisual.activeCases.single().name)
        assertTrue(
            "coastal_visual must hide both AutoHybridRoute and FilterMode",
            navVisual.activeCases.flatMap { it.children }.isEmpty(),
        )

        // 3. 缓存地图巡滩 (map_patrol) 同时显示 AutoHybridRoute 与 FilterMode
        val mapOpts = resolvePickupOptions(
            mapOf("CoastalPickup_NavMode" to OptionValue.SingleCase("map_patrol")),
        )
        val navMap = mapOpts.first { it.name == "CoastalPickup_NavMode" }
        assertEquals(
            listOf("CoastalPickup_AutoHybridRoute", "CoastalPickup_FilterMode"),
            navMap.activeCases.flatMap { it.children }.map { it.name },
        )

        // 4. 白线/地砖寻路 (white_line) 隐藏 AutoHybridRoute，显示 FilterMode + 材质 + 日照
        val whiteLineOpts = resolvePickupOptions(
            mapOf("CoastalPickup_NavMode" to OptionValue.SingleCase("white_line")),
        )
        val navWhite = whiteLineOpts.first { it.name == "CoastalPickup_NavMode" }
        assertEquals(
            listOf("CoastalPickup_FilterMode", "CoastalPickup_RouteMaterial", "CoastalPickup_SunHours"),
            navWhite.activeCases.flatMap { it.children }.map { it.name },
        )
    }

    @Test
    fun `switching to coastal_visual and back retains AutoHybridRoute and FilterMode selections and patches pipeline`() {
        val savedValues = mapOf(
            "CoastalPickup_NavMode" to OptionValue.SingleCase("coastal_visual"),
            "CoastalPickup_AutoHybridRoute" to OptionValue.SingleCase("off"),
            "CoastalPickup_FilterMode" to OptionValue.SingleCase("none"),
        )
        val cfg = RunConfiguration(
            id = RunConfigurationId("cp-retain"),
            name = "Retain",
            tasks = listOf(ConfiguredTask("PetitCoastalPickup", true, savedValues, instanceId = "inst-cp-retain")),
        )
        val userCfg = UserConfiguration(
            initialized = true,
            configurations = listOf(cfg),
            activeConfigurationId = cfg.id,
        )

        // pruneObsoleteEntries 必须保留未激活分支下的合法子选项，切回 hybrid_pd_map 后原选择完好无损
        val pruned = ConfigurationResolver.pruneObsoleteEntries(definition, userCfg)
        val retainedTask = pruned.configurations.single().tasks.single()
        assertEquals(OptionValue.SingleCase("off"), retainedTask.optionValues["CoastalPickup_AutoHybridRoute"])
        assertEquals(OptionValue.SingleCase("none"), retainedTask.optionValues["CoastalPickup_FilterMode"])

        val switchedBack = retainedTask.optionValues +
            ("CoastalPickup_NavMode" to OptionValue.SingleCase("hybrid_pd_map"))
        val resolvedBack = resolvePickupOptions(switchedBack)
        val children = resolvedBack.first { it.name == "CoastalPickup_NavMode" }.activeCases.flatMap { it.children }
        assertEquals("off", children.first { it.name == "CoastalPickup_AutoHybridRoute" }.activeCases.single().name)
        assertEquals("none", children.first { it.name == "CoastalPickup_FilterMode" }.activeCases.single().name)

        // RunPlanBuilder 端到端核验 custom_action_param 精确写入 nav_mode / auto_generate_hybrid_route / filter_mode
        val bundles = listOf(File(root, "resource"))
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(bundles)
        val planCfg = RunConfiguration(
            id = RunConfigurationId("cp-plan"),
            name = "Plan",
            tasks = listOf(ConfiguredTask("PetitCoastalPickup", true, switchedBack, instanceId = "inst-cp-plan")),
        )
        val plan = RunPlanBuilder.build(
            definition = definition,
            config = UserConfiguration(
                initialized = true,
                configurations = listOf(planCfg),
                activeConfigurationId = planCfg.id,
            ),
            basePipelineNodes = baseNodes,
        )
        assertTrue("RunPlanBuilder must succeed: $plan", plan is RunPlanResult.Success)
        val param = (plan as RunPlanResult.Success).plan.tasks.single()
            .pipelineOverrides.single()
            .getValue("PetitCoastalPickup").jsonObject
            .getValue("custom_action_param").jsonObject
        assertEquals("hybrid_pd_map", param.getValue("nav_mode").jsonPrimitive.content)
        assertEquals(false, param.getValue("auto_generate_hybrid_route").jsonPrimitive.boolean)
        assertEquals("none", param.getValue("filter_mode").jsonPrimitive.content)
    }
}
