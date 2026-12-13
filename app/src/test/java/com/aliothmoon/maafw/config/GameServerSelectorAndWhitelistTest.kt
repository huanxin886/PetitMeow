package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.capability.resolveDefaultGamePackage
import com.aliothmoon.maafw.di.resolveDisplayTargetPackage
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.File
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** 多服（官服 / B服 / 国际服 / 自定义包名）PI V2 注入、白名单安全校验与默认包名解析单测。 */
class GameServerSelectorAndWhitelistTest {

    private fun repoPiRoot(): File =
        File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")

    @Test
    fun realInterfaceGlobalServerAndPerTaskOverrideInjectStartStopAndBppPackages() {
        val piRoot = repoPiRoot()
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val ready = loaded as ProjectLoadResult.Ready
        val def = ready.definition

        assertEquals(listOf(GameServerPackageResolver.OPTION_GLOBAL_SERVER), def.globalOptionNames)
        assertEquals(157, def.options.size)
        assertTrue("Expected zero Error diagnostics on real interface.json, got ${ready.diagnostics}", ready.diagnostics.none { it.severity.name == "Error" })

        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))

        // 1. 全局选择 B服：PetitStartApp / PetitStopApp / PetitIslandMapInit / PetitIslandMapUpdate / PetitAutoWoodcutting 全部自动切到 B服包名
        val cfgId = RunConfigurationId("cfg-bilibili-global")
        val tasks = listOf(
            ConfiguredTask(taskName = "PetitStartApp", enabled = true, instanceId = "t-start"),
            ConfiguredTask(taskName = "PetitIslandMapInit", enabled = true, instanceId = "t-init"),
            ConfiguredTask(taskName = "PetitIslandMapUpdate", enabled = true, instanceId = "t-upd"),
            ConfiguredTask(taskName = "PetitAutoWoodcutting", enabled = true, instanceId = "t-wood"),
            ConfiguredTask(taskName = "PetitStopApp", enabled = true, instanceId = "t-stop"),
        )
        val bilibiliUserCfg = UserConfiguration(
            initialized = true,
            globalOptionValues = mapOf(
                GameServerPackageResolver.OPTION_GLOBAL_SERVER to OptionValue.SingleCase("bilibili"),
            ),
            configurations = listOf(RunConfiguration(id = cfgId, name = "B服测试", tasks = tasks)),
            activeConfigurationId = cfgId,
        )
        val builtBili = RunPlanBuilder.build(def, bilibiliUserCfg, basePipelineNodes = baseNodes)
        assertTrue("Expected RunPlanResult.Success, got $builtBili", builtBili is RunPlanResult.Success)
        val biliPlan = (builtBili as RunPlanResult.Success).plan

        val startPatch = biliPlan.tasks[0].pipelineOverrides.single()
        assertEquals("com.miHoYo.Planet.bilibili", startPatch["PetitStartApp"]!!.jsonObject["package"]!!.jsonPrimitive.content)
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            startPatch["PetitStartGame"]!!.jsonObject["custom_action_param"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )
        val mapInitPatch = biliPlan.tasks[1].pipelineOverrides.single()
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            mapInitPatch["PetitIslandMapInit"]!!.jsonObject["custom_action_param"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )
        val mapUpdPatch = biliPlan.tasks[2].pipelineOverrides.single()
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            mapUpdPatch["PetitIslandMapUpdate"]!!.jsonObject["custom_action_param"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )
        val woodPatch = biliPlan.tasks[3].pipelineOverrides.single()
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            woodPatch["PetitAutoWoodcutting"]!!.jsonObject["custom_action_param"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )
        val stopPatch = biliPlan.tasks[4].pipelineOverrides.single()
        assertEquals("com.miHoYo.Planet.bilibili", stopPatch["PetitStopApp"]!!.jsonObject["package"]!!.jsonPrimitive.content)

        // 2. 全局选择国际服 + 单任务 PetitStartApp 覆写为自定义包名（级联原 StartApp_Package）
        val customUserCfg = UserConfiguration(
            initialized = true,
            globalOptionValues = mapOf(
                GameServerPackageResolver.OPTION_GLOBAL_SERVER to OptionValue.SingleCase("global"),
            ),
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "国际服+单任务自定义",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "PetitStartApp",
                            enabled = true,
                            optionValues = mapOf(
                                GameServerPackageResolver.OPTION_START_APP_SERVER to OptionValue.SingleCase("custom"),
                                GameServerPackageResolver.OPTION_START_APP_PACKAGE to OptionValue.Inputs(
                                    mapOf("package" to "com.custom.planet/com.custom.MainActivity"),
                                ),
                            ),
                            instanceId = "t-start-custom",
                        ),
                        ConfiguredTask(
                            taskName = "PetitStopApp",
                            enabled = true,
                            instanceId = "t-stop-global",
                        ),
                    ),
                ),
            ),
            activeConfigurationId = cfgId,
        )
        val builtCustom = RunPlanBuilder.build(def, customUserCfg, basePipelineNodes = baseNodes)
        assertTrue("Expected RunPlanResult.Success, got $builtCustom", builtCustom is RunPlanResult.Success)
        val customPlan = (builtCustom as RunPlanResult.Success).plan
        assertEquals(
            "com.custom.planet/com.custom.MainActivity",
            customPlan.tasks[0].pipelineOverrides.single()["PetitStartApp"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )
        assertEquals(
            "com.HoYoverse.Planet",
            customPlan.tasks[1].pipelineOverrides.single()["PetitStopApp"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )

        // 3. 全局自定义包名（Game_ClientServer=custom 级联 Game_CustomPackage）
        val globalCustomCfg = UserConfiguration(
            initialized = true,
            globalOptionValues = mapOf(
                GameServerPackageResolver.OPTION_GLOBAL_SERVER to OptionValue.SingleCase("custom"),
                GameServerPackageResolver.OPTION_GLOBAL_CUSTOM_PACKAGE to OptionValue.Inputs(
                    mapOf("package" to "com.partner.planet"),
                ),
            ),
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "全局自定义",
                    tasks = listOf(ConfiguredTask(taskName = "PetitStopApp", enabled = true, instanceId = "t-stop-custom")),
                ),
            ),
            activeConfigurationId = cfgId,
        )
        val builtGlobalCustom = RunPlanBuilder.build(def, globalCustomCfg, basePipelineNodes = baseNodes)
        assertTrue(builtGlobalCustom is RunPlanResult.Success)
        assertEquals(
            "com.partner.planet",
            (builtGlobalCustom as RunPlanResult.Success).plan.tasks.single()
                .pipelineOverrides.single()["PetitStopApp"]!!.jsonObject["package"]!!.jsonPrimitive.content,
        )

        // 4. 全部 7 套现有预设兼容构建且保留向后兼容 key
        assertEquals(7, def.templates.size)
        for (preset in def.templates) {
            val created = ConfigurationResolver.createFromTemplate(def, preset.name)
            assertTrue("Preset ${preset.name} should instantiate cleanly", created != null)
        }
    }

    @Test
    fun remoteServiceControlPackagePolicySupportsMultiServerCustomAndBlocksSystemApps() {
        // 官服 / B服 / 国际服（含历史小写兼容） / 合法自定义包名（含 Activity 后缀）全部放行
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.miHoYo.Planet"))
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.miHoYo.Planet.bilibili"))
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.HoYoverse.Planet"))
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.hoyoverse.Planet"))
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.miHoYo.Planet.bilibili/com.miHoYo.Planet.MainActivity"))
        assertTrue(RemoteServiceImpl.isAllowedControlPackageName("com.example.custom_planet"))
        assertTrue(
            RemoteServiceImpl.isAllowedControlPackageName(
                packageName = "com.vendor.planet.cloud",
                watchdogTargetPackage = "com.vendor.planet.cloud",
            ),
        )

        // 系统高危黑名单、宿主自身包名、空白与注入格式必须硬拦截
        val blocked = listOf(
            null,
            "",
            "   ",
            "android",
            "android.ext.services",
            "com.android.systemui",
            "com.android.settings",
            "com.android.phone",
            "com.android.shell",
            "com.android.internal.app",
            "moe.shizuku.privileged.api",
            BuildConfig.APPLICATION_ID,
            "singleword",
            "com.miHoYo.Planet;rm -rf /",
            "com.miHoYo.Planet/a/b",
            "com.miHoYo.Planet/",
            "com.miHoYo.Planet\nid",
        )
        for (bad in blocked) {
            assertFalse("Expected package '$bad' to be rejected", RemoteServiceImpl.isAllowedControlPackageName(bad))
        }
    }

    @Test
    fun activeTargetPackageResolverPrioritizesWatchdogThenTaskThenGlobalThenDefault() {
        val cfgId = RunConfigurationId("cfg-resolve")
        val globalBiliCfg = UserConfiguration(
            initialized = true,
            globalOptionValues = mapOf(
                GameServerPackageResolver.OPTION_GLOBAL_SERVER to OptionValue.SingleCase("bilibili"),
            ),
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "B服",
                    tasks = listOf(ConfiguredTask(taskName = "PetitStartApp", enabled = true)),
                ),
            ),
            activeConfigurationId = cfgId,
        )
        assertEquals("com.miHoYo.Planet.bilibili", resolveDefaultGamePackage(null, globalBiliCfg))
        assertEquals("com.HoYoverse.Planet", resolveDisplayTargetPackage("com.HoYoverse.Planet/Main", globalBiliCfg))

        val taskGlobalOverride = globalBiliCfg.copy(
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "单任务国际服",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "PetitStartApp",
                            enabled = true,
                            optionValues = mapOf(
                                GameServerPackageResolver.OPTION_START_APP_SERVER to OptionValue.SingleCase("global"),
                            ),
                        ),
                    ),
                ),
            ),
        )
        assertEquals("com.HoYoverse.Planet", resolveDefaultGamePackage(null, taskGlobalOverride))
        assertEquals("com.miHoYo.Planet", resolveDefaultGamePackage(null, null))
    }
}
