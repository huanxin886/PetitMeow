package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.domain.standardSwitchCases
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.File
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FishingFootprintsOptionTreeTest {

    private val root = File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")
    private val definition = (ProjectLoader(DirectoryProjectSource(root)).load() as ProjectLoadResult.Ready).definition

    private val fishingTasks = listOf(
        "PetitFixedFishing" to "Fishing",
        "PetitCoastalFishing" to "CoastalFish",
        "PetitRiverFishing" to "RiverFish",
        "PetitInlandLakeFishing" to "PondFish",
    )

    private fun resolveTaskOptions(taskName: String, values: Map<String, OptionValue>): List<OptionEditorState> {
        val cfg = RunConfiguration(
            id = RunConfigurationId("fp-test"),
            name = "FP",
            tasks = listOf(ConfiguredTask(taskName, true, values, instanceId = "inst-$taskName")),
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
    fun `closing AutoClaimFootprints switch hides all sub-options across all 4 fishing tasks`() {
        for ((taskName, prefix) in fishingTasks) {
            val switchName = "${prefix}_AutoClaimFootprints"
            val options = resolveTaskOptions(taskName, emptyMap())
            val sw = options.firstOrNull { it.name == switchName }
            assertNotNull("Task $taskName must expose $switchName", sw)
            assertNotNull("Switch $switchName must render as standard switch", sw!!.standardSwitchCases())
            assertEquals("Default case must be off", "off", sw.activeCases.single().name)
            assertTrue(
                "Closed switch $switchName must hide all nested sub-options",
                sw.activeCases.flatMap { it.children }.isEmpty(),
            )
        }
    }

    @Test
    fun `enabling AutoClaimFootprints expands trigger, idle policy and scope trees and patches pipeline`() {
        val bundles = listOf(File(root, "resource"))
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(bundles)

        for ((taskName, prefix) in fishingTasks) {
            val switchName = "${prefix}_AutoClaimFootprints"
            val trigName = "${prefix}_FootprintsTriggerMode"
            val ivalName = "${prefix}_FootprintsIntervalMin"
            val timeName = "${prefix}_FootprintsScheduleTime"
            val idleName = "${prefix}_FootprintsIdlePolicy"
            val scopeName = "${prefix}_FootprintsScope"

            // 1. 开启开关默认展开 interval -> IntervalMin + IdlePolicy + Scope
            val onOptions = resolveTaskOptions(taskName, mapOf(switchName to OptionValue.SingleCase("on")))
            val swOn = onOptions.first { it.name == switchName }
            val level1 = swOn.activeCases.flatMap { it.children }
            assertEquals(listOf(trigName, idleName, scopeName), level1.map { it.name })
            val trigInterval = level1.first { it.name == trigName }
            assertEquals(listOf(ivalName), trigInterval.activeCases.flatMap { it.children }.map { it.name })

            // 2. 切为 scheduled -> 仅展开 ScheduleTime
            val schedOptions = resolveTaskOptions(
                taskName,
                mapOf(
                    switchName to OptionValue.SingleCase("on"),
                    trigName to OptionValue.SingleCase("scheduled"),
                ),
            )
            val trigSched = schedOptions.first { it.name == switchName }
                .activeCases.flatMap { it.children }.first { it.name == trigName }
            assertEquals(listOf(timeName), trigSched.activeCases.flatMap { it.children }.map { it.name })

            // 3. 切为 hybrid -> 同时展开 IntervalMin 与 ScheduleTime
            val hybridValues = mapOf(
                switchName to OptionValue.SingleCase("on"),
                trigName to OptionValue.SingleCase("hybrid"),
                ivalName to OptionValue.SingleCase("45"),
                timeName to OptionValue.Inputs(mapOf("schedule_time" to "05:45")),
                idleName to OptionValue.SingleCase("patrol_gap_only"),
                scopeName to OptionValue.SingleCase("all"),
            )
            val hybridOptions = resolveTaskOptions(taskName, hybridValues)
            val trigHybrid = hybridOptions.first { it.name == switchName }
                .activeCases.flatMap { it.children }.first { it.name == trigName }
            assertEquals(listOf(ivalName, timeName), trigHybrid.activeCases.flatMap { it.children }.map { it.name })

            // 4. 切为 realtime -> 无二级子项
            val rtOptions = resolveTaskOptions(
                taskName,
                mapOf(
                    switchName to OptionValue.SingleCase("on"),
                    trigName to OptionValue.SingleCase("realtime"),
                ),
            )
            val trigRt = rtOptions.first { it.name == switchName }
                .activeCases.flatMap { it.children }.first { it.name == trigName }
            assertTrue(trigRt.activeCases.flatMap { it.children }.isEmpty())

            // 5. RunPlanBuilder 端到端校验 hybrid 参数准确写入 custom_action_param
            val cfg = RunConfiguration(
                id = RunConfigurationId("fp-plan-$prefix"),
                name = "FP",
                tasks = listOf(ConfiguredTask(taskName, true, hybridValues, instanceId = "inst-$prefix")),
            )
            val planResult = RunPlanBuilder.build(
                definition = definition,
                config = UserConfiguration(
                    initialized = true,
                    configurations = listOf(cfg),
                    activeConfigurationId = cfg.id,
                ),
                basePipelineNodes = baseNodes,
            )
            assertTrue("Expected success plan for $taskName, got $planResult", planResult is RunPlanResult.Success)
            val param = (planResult as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single()
                .getValue(taskName).jsonObject
                .getValue("custom_action_param").jsonObject
            assertTrue(param.getValue("auto_claim_footprints").jsonPrimitive.boolean)
            assertEquals("hybrid", param.getValue("footprints_trigger_mode").jsonPrimitive.content)
            assertEquals(45, param.getValue("footprints_interval_min").jsonPrimitive.int)
            assertEquals("05:45", param.getValue("footprints_schedule_time").jsonPrimitive.content)
            assertEquals("patrol_gap_only", param.getValue("footprints_idle_policy").jsonPrimitive.content)
            assertEquals("all", param.getValue("footprints_scope").jsonPrimitive.content)

            // 6. 关闭时 auto_claim_footprints 为 false
            val offCfg = RunConfiguration(
                id = RunConfigurationId("fp-off-$prefix"),
                name = "FP",
                tasks = listOf(ConfiguredTask(taskName, true, emptyMap(), instanceId = "inst-off-$prefix")),
            )
            val offPlan = RunPlanBuilder.build(
                definition = definition,
                config = UserConfiguration(
                    initialized = true,
                    configurations = listOf(offCfg),
                    activeConfigurationId = offCfg.id,
                ),
                basePipelineNodes = baseNodes,
            ) as RunPlanResult.Success
            val offParam = offPlan.plan.tasks.single()
                .pipelineOverrides.single()
                .getValue(taskName).jsonObject
                .getValue("custom_action_param").jsonObject
            assertFalse(offParam.getValue("auto_claim_footprints").jsonPrimitive.boolean)
        }
    }
}
