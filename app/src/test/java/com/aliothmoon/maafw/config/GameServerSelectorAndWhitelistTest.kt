package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.capability.resolveDefaultGamePackage
import com.aliothmoon.maafw.di.resolveDisplayTargetPackage
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.InputFieldState
import com.aliothmoon.maafw.domain.OptionCaseState
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionKind
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.runner.RunErrorCode
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.github.huanxin886.petitmeow.core.pi.PiNormalizedConfigResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.File
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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

        assertEquals(
            listOf(
                GameServerPackageResolver.OPTION_GLOBAL_SERVER,
                "AllowGameCacheRead",
                "Global_FootprintsUnifiedPolicy",
            ),
            def.globalOptionNames,
        )
        val taskManifest = Json.parseToJsonElement(File(piRoot, "manifest.json").readText())
            .jsonObject.getValue("tasks").jsonObject
        assertEquals(taskManifest.getValue("options").jsonPrimitive.int, def.options.size)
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

        // 4. 全部 9 套预设（含 AutoCook）兼容构建且保留向后兼容 key
        assertEquals(9, def.templates.size)
        assertTrue("Preset AutoCook should be registered", def.templates.any { it.name == "AutoCook" })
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

    @Test
    fun launchTargetResolverSupportsOptionalActivityMappingAndGracefulPackageFallback() {
        // 默认未配置实机验证过的 Activity 时，平滑回落纯包名
        assertEquals(
            "com.miHoYo.Planet",
            GameServerPackageResolver.resolveLaunchTarget("com.miHoYo.Planet"),
        )
        assertEquals(
            "com.miHoYo.Planet.bilibili",
            GameServerPackageResolver.resolveLaunchTarget(" com.miHoYo.Planet.bilibili "),
        )
        // 已有合法 pkg/Activity 规格必须原样保留
        assertEquals(
            "com.miHoYo.Planet/com.miHoYo.Planet.MainActivity",
            GameServerPackageResolver.resolveLaunchTarget("com.miHoYo.Planet/com.miHoYo.Planet.MainActivity"),
        )
        // 传入渠道映射表时拼装 pkg/Activity，未命中包回落纯包名
        val customMap = mapOf(
            "com.miHoYo.Planet" to "com.miHoYo.Planet.VerifiedActivity",
            "com.bad.entry" to "invalid/activity",
        )
        assertEquals(
            "com.miHoYo.Planet/com.miHoYo.Planet.VerifiedActivity",
            GameServerPackageResolver.resolveLaunchTarget("com.miHoYo.Planet", customMap),
        )
        assertEquals(
            "com.miHoYo.Planet/com.miHoYo.Planet.VerifiedActivity",
            GameServerPackageResolver.resolveLaunchTarget("com.miHoYo.Planet/", customMap),
        )
        assertEquals(
            "com.HoYoverse.Planet",
            GameServerPackageResolver.resolveLaunchTarget("com.HoYoverse.Planet", customMap),
        )
        assertEquals(
            "com.bad.entry",
            GameServerPackageResolver.resolveLaunchTarget("com.bad.entry", customMap),
        )
        assertEquals("", GameServerPackageResolver.resolveLaunchTarget("   ", customMap))
    }

    @Test
    fun realInterfaceCastStrategyOptionsDefaultToV034ClassicAndPreserveCoastalPatrolAcceptance() {
        val piRoot = repoPiRoot()
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))

        val baseExpectedCases = listOf("v034_classic", "mobile_refined", "center_recheck", "flick_cast", "v037_fast_precise", "v040_adaptive")
        val baseExpectedLabels = listOf("0.3.4 经典算法", "移动精准微调", "落点复核微调", "直推快瞄", "0.3.7 极速精准", "4.0 全时段自适应（默认）")
        val coastalExpectedCases = listOf("v034_classic", "mobile_refined", "center_recheck", "flick_cast", "adaptive_flick", "independent_reticle", "v037_fast_precise", "v040_adaptive")
        val coastalExpectedLabels = listOf("0.3.4 经典算法", "移动精准微调", "落点复核微调", "直推快瞄", "甩狙 2.0", "独立标定瞄准", "0.3.7 极速精准", "4.0 全时段自适应（默认）")
        val taskOptionPairs = listOf(
            "PetitFixedFishing" to "Fishing_CastStrategy",
            "PetitCoastalFishing" to "CoastalFish_CastStrategy",
            "PetitRiverFishing" to "RiverFish_CastStrategy",
            "PetitBazaarBridgeFishing" to "BazaarFish_CastStrategy",
        )

        for ((taskName, optionName) in taskOptionPairs) {
            val task = def.task(taskName)
            assertTrue("Task $taskName should bind $optionName", task != null && optionName in task.optionNames)
            val opt = def.options[optionName] as? OptionDefinition.Select
            assertTrue("Option $optionName should be Select", opt != null)
            opt!!
            assertEquals("v040_adaptive", opt.defaultCase)
            val expectedCases = if (optionName == "CoastalFish_CastStrategy") coastalExpectedCases else baseExpectedCases
            val expectedLabels = if (optionName == "CoastalFish_CastStrategy") coastalExpectedLabels else baseExpectedLabels
            assertEquals(expectedCases, opt.cases.map { it.name })
            assertEquals(expectedLabels, opt.cases.map { it.label })

            val baseParam = baseNodes[taskName]!!.jsonObject["custom_action_param"]!!.jsonObject
            assertEquals("v040_adaptive", baseParam["cast_strategy"]!!.jsonPrimitive.content)
        }
        assertFalse(
            "PetitAutoReel must not carry cast_strategy",
            "cast_strategy" in baseNodes["PetitAutoReel"]!!.jsonObject["custom_action_param"]!!.jsonObject,
        )

        val cfgId = RunConfigurationId("cfg-cast-strategy")
        val userCfg = UserConfiguration(
            initialized = true,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "抛竿策略验证",
                    tasks = listOf(
                        ConfiguredTask(taskName = "PetitFixedFishing", enabled = true, instanceId = "t-fixed"),
                        ConfiguredTask(
                            taskName = "PetitCoastalFishing",
                            enabled = true,
                            optionValues = mapOf("CoastalFish_CastStrategy" to OptionValue.SingleCase("flick_cast")),
                            instanceId = "t-coastal",
                        ),
                        ConfiguredTask(taskName = "PetitRiverFishing", enabled = true, instanceId = "t-river"),
                        ConfiguredTask(taskName = "PetitBazaarBridgeFishing", enabled = true, instanceId = "t-bazaar"),
                    ),
                ),
            ),
            activeConfigurationId = cfgId,
        )
        val built = RunPlanBuilder.build(def, userCfg, basePipelineNodes = baseNodes)
        assertTrue("Expected RunPlanResult.Success, got $built", built is RunPlanResult.Success)
        val plan = (built as RunPlanResult.Success).plan

        val expectedByTask = mapOf(
            "PetitFixedFishing" to "v040_adaptive",
            "PetitCoastalFishing" to "flick_cast",
            "PetitRiverFishing" to "v040_adaptive",
            "PetitBazaarBridgeFishing" to "v040_adaptive",
        )
        for (item in plan.tasks) {
            val effective = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
                baseNodes = baseNodes,
                entryNode = item.entry,
                mergedOverrides = item.pipelineOverrides,
            )!!
            assertEquals(expectedByTask[item.entry], effective["cast_strategy"]!!.jsonPrimitive.content)
            val normalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(item.entry, effective)
            assertTrue("Expected Valid S1 config for ${item.entry}, got $normalized", normalized is PiNormalizedConfigResult.Valid)
        }

        // 所有声明的抛竿策略（含 v037_fast_precise / adaptive_flick / independent_reticle）均须通过 PetitCoastalFishing 端到端 S1 预检，严禁枚举漂移
        for (strategy in coastalExpectedCases) {
            val singleCfgId = RunConfigurationId("cfg-coastal-cast-$strategy")
            val singleCfg = UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = singleCfgId,
                        name = "海岸抛竿策略-$strategy",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = "PetitCoastalFishing",
                                enabled = true,
                                optionValues = mapOf("CoastalFish_CastStrategy" to OptionValue.SingleCase(strategy)),
                                instanceId = "t-coastal-$strategy",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = singleCfgId,
            )
            val singleBuilt = RunPlanBuilder.build(def, singleCfg, basePipelineNodes = baseNodes)
            assertTrue("Expected RunPlanResult.Success for $strategy, got $singleBuilt", singleBuilt is RunPlanResult.Success)
            val singleItem = (singleBuilt as RunPlanResult.Success).plan.tasks.single()
            val singleEffective = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
                baseNodes = baseNodes,
                entryNode = singleItem.entry,
                mergedOverrides = singleItem.pipelineOverrides,
            )!!
            assertEquals(strategy, singleEffective["cast_strategy"]!!.jsonPrimitive.content)
            val singleNormalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(singleItem.entry, singleEffective)
            assertTrue(
                "Expected Valid S1 config for PetitCoastalFishing cast_strategy=$strategy, got $singleNormalized",
                singleNormalized is PiNormalizedConfigResult.Valid,
            )
        }

        val fixedPresetTask = def.templates.single { it.name == "FixedFishing" }.tasks.single { it.taskName == "PetitFixedFishing" }
        assertEquals(OptionValue.SingleCase("v040_adaptive"), fixedPresetTask.optionValues["Fishing_CastStrategy"])
        val coastalPresetTask = def.templates.single { it.name == "CoastalFishing" }.tasks.single { it.taskName == "PetitCoastalFishing" }
        assertEquals(OptionValue.SingleCase("v040_adaptive"), coastalPresetTask.optionValues["CoastalFish_CastStrategy"])
        assertEquals(OptionValue.SingleCase("on"), coastalPresetTask.optionValues["CoastalFish_MapNavToStart"])
        assertEquals(OptionValue.SingleCase("on"), coastalPresetTask.optionValues["CoastalFish_AutoNavToCoast"])
        assertFalse("CoastalFish_UseMap" in coastalPresetTask.optionValues)
        assertFalse("CoastalFish_UseCachedMap" in coastalPresetTask.optionValues)
        val patrolAcceptanceTask = def.templates.single { it.name == "CoastalPatrolAcceptance" }.tasks.single { it.taskName == "PetitCoastalFishing" }
        assertEquals(OptionValue.SingleCase("on"), patrolAcceptanceTask.optionValues["CoastalFish_PatrolOnly"])
        assertFalse(
            "CoastalPatrolAcceptance must remain untouched without CoastalFish_CastStrategy",
            "CoastalFish_CastStrategy" in patrolAcceptanceTask.optionValues,
        )
    }

    @Test
    fun coastalFishingPresetResolvesDefault20CatchesAnd15Minutes() {
        val piRoot = repoPiRoot()
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))

        // 旧的目标钓获数量、最长巡逻时间、使用地图导航与使用离线缓存岛屿地图导航选项已清理删除。
        assertFalse("CoastalFish_MaxCatches" in def.options)
        assertFalse("CoastalFish_PatrolMinutes" in def.options)
        assertFalse("CoastalFish_UseMap" in def.options)
        assertFalse("CoastalFish_UseCachedMap" in def.options)
        assertTrue("CoastalFish_MapNavToStart" in def.options)
        assertTrue("CoastalFish_InitStartPoint" in def.options)
        assertTrue("CoastalFish_AutoNavToCoast" in def.options)

        val preset = def.templates.single { it.name == "CoastalFishing" }
        val description = preset.description.orEmpty()
        assertTrue(
            "CoastalFishing preset description should describe start-point map nav & custom stop",
            description.contains("开始点") && description.contains("自定义停止条件"),
        )
        val presetTask = preset.tasks.single { it.taskName == "PetitCoastalFishing" }
        assertFalse("CoastalFish_MaxCatches" in presetTask.optionValues)
        assertFalse("CoastalFish_PatrolMinutes" in presetTask.optionValues)
        assertEquals(OptionValue.SingleCase("on"), presetTask.optionValues["CoastalFish_MapNavToStart"])
        assertEquals(OptionValue.SingleCase("on"), presetTask.optionValues["CoastalFish_AutoNavToCoast"])
        assertEquals(OptionValue.SingleCase("off"), presetTask.optionValues["CoastalFish_InitStartPoint"])

        val created = ConfigurationResolver.createFromTemplate(def, "CoastalFishing")
        assertTrue("CoastalFishing preset should instantiate cleanly", created != null)
        val userCfg = UserConfiguration(
            initialized = true,
            configurations = listOf(created!!),
            activeConfigurationId = created.id,
        )
        val built = RunPlanBuilder.build(def, userCfg, basePipelineNodes = baseNodes)
        assertTrue("Expected RunPlanResult.Success, got $built", built is RunPlanResult.Success)
        val coastalItem = (built as RunPlanResult.Success).plan.tasks.single { it.entry == "PetitCoastalFishing" }
        val effective = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
            baseNodes = baseNodes,
            entryNode = coastalItem.entry,
            mergedOverrides = coastalItem.pipelineOverrides,
        )!!
        assertFalse("max_catches" in effective)
        assertFalse("patrol_minutes" in effective)
        assertEquals("true", effective["map_nav_to_start"]!!.jsonPrimitive.content)
        assertEquals("true", effective["auto_nav_to_coast"]!!.jsonPrimitive.content)
        assertEquals("false", effective["init_start_point"]!!.jsonPrimitive.content)
        assertEquals("5", effective["no_catch_stop_minutes"]!!.jsonPrimitive.content)
        assertEquals("v040_adaptive", effective["cast_strategy"]!!.jsonPrimitive.content)
        assertFalse("use_map" in effective)
        assertFalse("use_cached_map" in effective)
        val normalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(coastalItem.entry, effective)
        assertTrue("Expected Valid S1 config for PetitCoastalFishing, got $normalized", normalized is PiNormalizedConfigResult.Valid)
        val valid = normalized as PiNormalizedConfigResult.Valid
        assertEquals("0", valid.normalizedExpected["effective_max_catches"]!!.jsonPrimitive.content)
        assertEquals("86400", valid.normalizedExpected["effective_patrol_seconds"]!!.jsonPrimitive.content)
    }

    @Test
    fun targetQualityOptionsExposeGoldPriorityWhileKeepingAllDefaultAndV034ClassicCastStrategy() {
        val piRoot = repoPiRoot()
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))

        val pairs = listOf(
            "PetitFixedFishing" to "Fishing_TargetQuality",
            "PetitCoastalFishing" to "CoastalFish_TargetQuality",
            "PetitInlandLakeFishing" to "PondFish_TargetQuality",
        )
        for ((taskName, optName) in pairs) {
            val opt = def.options[optName] as? OptionDefinition.Select
            assertTrue("Option $optName should be Select", opt != null)
            opt!!
            assertEquals("all", opt.defaultCase)
            assertTrue("Option $optName must expose gold_priority", opt.cases.any { it.name == "gold_priority" })

            val cfgId = RunConfigurationId("cfg-gp-$taskName")
            val userCfg = UserConfiguration(
                initialized = true,
                configurations = listOf(
                    RunConfiguration(
                        id = cfgId,
                        name = "金鱼优先测试",
                        tasks = listOf(
                            ConfiguredTask(
                                taskName = taskName,
                                enabled = true,
                                optionValues = mapOf(optName to OptionValue.SingleCase("gold_priority")),
                                instanceId = "inst-$taskName",
                            ),
                        ),
                    ),
                ),
                activeConfigurationId = cfgId,
            )
            val built = RunPlanBuilder.build(def, userCfg, basePipelineNodes = baseNodes)
            assertTrue("Expected RunPlanResult.Success for $taskName, got $built", built is RunPlanResult.Success)
            val item = (built as RunPlanResult.Success).plan.tasks.single()
            val effective = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
                baseNodes = baseNodes,
                entryNode = item.entry,
                mergedOverrides = item.pipelineOverrides,
            )!!
            assertEquals("gold_priority", effective["target_quality"]!!.jsonPrimitive.content)
            assertEquals("v040_adaptive", effective["cast_strategy"]!!.jsonPrimitive.content)
            val normalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(item.entry, effective)
            assertTrue("Expected Valid S1 config for $taskName gold_priority, got $normalized", normalized is PiNormalizedConfigResult.Valid)
        }
    }

    @Test
    fun coastalNoCatchStopMinOptionDefaultsToFiveAndPreservesS1GoldenContract() {
        val piRoot = repoPiRoot()
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition
        val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(File(piRoot, "resource")))

        // 仅 PetitCoastalFishing 暴露 CoastalFish_NoCatchStopMin
        val coastalTask = def.task("PetitCoastalFishing")!!
        assertTrue("CoastalFish_NoCatchStopMin" in coastalTask.optionNames)
        for (other in listOf("PetitFixedFishing", "PetitRiverFishing", "PetitBazaarBridgeFishing", "PetitInlandLakeFishing")) {
            val t = def.task(other)
            assertTrue("$other must not bind CoastalFish_NoCatchStopMin", t != null && "CoastalFish_NoCatchStopMin" !in t.optionNames)
        }

        val opt = def.options["CoastalFish_NoCatchStopMin"] as? OptionDefinition.Select
        assertTrue("CoastalFish_NoCatchStopMin should be Select", opt != null)
        opt!!
        assertEquals("5", opt.defaultCase)
        assertEquals(listOf("0", "3", "5", "8", "10", "15"), opt.cases.map { it.name })

        val baseParam = baseNodes["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject
        assertEquals(5, baseParam["no_catch_stop_minutes"]!!.jsonPrimitive.int)

        // 合法档位校验通过且不改变 16 键黄金语义哈希
        val baseValid = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            Json.parseToJsonElement("""{"patrol_only":true,"use_map":false}""").jsonObject,
        ) as PiNormalizedConfigResult.Valid
        for (mins in listOf(0, 3, 5, 8, 10, 15)) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                Json.parseToJsonElement("""{"patrol_only":true,"use_map":false,"no_catch_stop_minutes":$mins}""").jsonObject,
            )
            assertTrue("Expected Valid for no_catch_stop_minutes=$mins, got $res", res is PiNormalizedConfigResult.Valid)
            assertEquals(baseValid.semanticHash, (res as PiNormalizedConfigResult.Valid).semanticHash)
        }

        // 非法类型与越界值必须硬拒绝
        for (badJson in listOf(
            """{"no_catch_stop_minutes":"5"}""",
            """{"no_catch_stop_minutes":true}""",
            """{"no_catch_stop_minutes":-1}""",
            """{"no_catch_stop_minutes":1000}""",
        )) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                Json.parseToJsonElement(badJson).jsonObject,
            )
            assertTrue("Expected Rejected for $badJson, got $res", res is PiNormalizedConfigResult.Rejected)
        }
    }

    @Test
    fun unknownActionParamsAreSilentlyIgnoredWithoutAffectingSemanticHash() {
        val base = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            Json.parseToJsonElement("""{"patrol_only":false,"use_map":true}""").jsonObject,
        ) as PiNormalizedConfigResult.Valid
        val withUnknownKey = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            Json.parseToJsonElement("""{"patrol_only":false,"use_map":true,"obsolete_unknown_flag":true}""").jsonObject,
        )
        assertTrue("Expected Valid for generic unknown key, got $withUnknownKey", withUnknownKey is PiNormalizedConfigResult.Valid)
        assertEquals(base.semanticHash, (withUnknownKey as PiNormalizedConfigResult.Valid).semanticHash)
    }

    @Test
    fun detectStartAppServerMismatchFlagsOnlyDivergentOverrides() {
        fun selectOpt(
            optionName: String,
            activeCase: String,
            activeLabel: String,
            customOptionName: String? = null,
            customPkg: String? = null,
        ): OptionEditorState {
            val childOptions = if (activeCase == GameServerPackageResolver.CASE_CUSTOM && customOptionName != null) {
                listOf(
                    OptionEditorState(
                        name = customOptionName,
                        label = "目标应用包名",
                        description = null,
                        kind = OptionKind.Input,
                        depth = 1,
                        value = customPkg?.let { OptionValue.Inputs(mapOf("package" to it)) },
                        cases = emptyList(),
                        inputs = listOf(
                            InputFieldState(
                                name = "package",
                                label = "package",
                                pipelineType = PipelineType.StringType,
                                value = customPkg.orEmpty(),
                                default = GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
                                verify = null,
                                patternMessage = null,
                                description = null,
                            ),
                        ),
                    ),
                )
            } else {
                emptyList()
            }
            return OptionEditorState(
                name = optionName,
                label = optionName,
                description = null,
                kind = OptionKind.Select,
                depth = 0,
                value = OptionValue.SingleCase(activeCase),
                cases = listOf(
                    OptionCaseState(
                        name = activeCase,
                        label = activeLabel,
                        description = null,
                        active = true,
                        children = childOptions,
                    ),
                ),
                inputs = emptyList(),
            )
        }

        val globalOfficial = listOf(
            selectOpt(GameServerPackageResolver.OPTION_GLOBAL_SERVER, "official", "官服（com.miHoYo.Planet）"),
        )
        // 1. 跟随全局 -> 不告警
        assertNull(
            GameServerPackageResolver.detectStartAppServerMismatch(
                taskOptions = listOf(selectOpt(GameServerPackageResolver.OPTION_START_APP_SERVER, "follow_global", "跟随全局设置（推荐）")),
                globalOptions = globalOfficial,
            ),
        )
        // 2. 与全局同为官服 -> 不误报
        assertNull(
            GameServerPackageResolver.detectStartAppServerMismatch(
                taskOptions = listOf(selectOpt(GameServerPackageResolver.OPTION_START_APP_SERVER, "official", "官服（com.miHoYo.Planet）")),
                globalOptions = globalOfficial,
            ),
        )
        // 3. 任务设 B 服、全局为官服 -> 标红告警
        val biliMismatch = GameServerPackageResolver.detectStartAppServerMismatch(
            taskOptions = listOf(selectOpt(GameServerPackageResolver.OPTION_START_APP_SERVER, "bilibili", "B服 / 哔哩哔哩（com.miHoYo.Planet.bilibili）")),
            globalOptions = globalOfficial,
        )
        assertNotNull(biliMismatch)
        assertEquals("bilibili", biliMismatch!!.taskServerCase)
        assertEquals(GameServerPackageResolver.BILIBILI_GAME_PACKAGE, biliMismatch.taskPackage)
        assertEquals("official", biliMismatch.globalServerCase)
        assertEquals(GameServerPackageResolver.OFFICIAL_GAME_PACKAGE, biliMismatch.globalPackage)

        // 4. 自定义包名等于全局解析包名 -> 不告警；不同 -> 告警
        assertNull(
            GameServerPackageResolver.detectStartAppServerMismatch(
                taskOptions = listOf(
                    selectOpt(
                        GameServerPackageResolver.OPTION_START_APP_SERVER,
                        "custom",
                        "自定义包名",
                        GameServerPackageResolver.OPTION_START_APP_PACKAGE,
                        GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
                    ),
                ),
                globalOptions = globalOfficial,
            ),
        )
        val customMismatch = GameServerPackageResolver.detectStartAppServerMismatch(
            taskOptions = listOf(
                selectOpt(
                    GameServerPackageResolver.OPTION_START_APP_SERVER,
                    "custom",
                    "自定义包名",
                    GameServerPackageResolver.OPTION_START_APP_PACKAGE,
                    "com.example.other.planet",
                ),
            ),
            globalOptions = globalOfficial,
        )
        assertNotNull(customMismatch)
        assertEquals("com.example.other.planet", customMismatch!!.taskPackage)
    }

    @Test
    fun runErrorCodeMapsAppStartOutcomesCleanly() {
        assertEquals(RunErrorCode.APP_START_PACKAGE_NOT_FOUND, RunErrorCode.fromAppStartOutcome("package_not_found"))
        assertEquals(RunErrorCode.APP_START_ACTIVITY_FAILED, RunErrorCode.fromAppStartOutcome("start_activity_failed"))
        assertEquals(RunErrorCode.APP_START_ACTIVITY_FAILED, RunErrorCode.fromAppStartOutcome("primary_failed"))
        assertEquals(RunErrorCode.APP_START_PIN_FAILED, RunErrorCode.fromAppStartOutcome("pin_failed_drifted"))
        assertEquals(RunErrorCode.APP_START_PROCESS_DEAD, RunErrorCode.fromAppStartOutcome("first_frame_timeout_process_dead"))
        assertNull(RunErrorCode.fromAppStartOutcome("ok"))
        assertNull(RunErrorCode.fromAppStartOutcome("primary_ok"))
        assertNull(RunErrorCode.fromAppStartOutcome(""))
    }
}
