package com.aliothmoon.maafw.domain

import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.capability.CapabilityFactory
import com.aliothmoon.maafw.capability.CapabilityPlatform
import com.aliothmoon.maafw.capability.CapabilityResult
import com.aliothmoon.maafw.capability.DefaultCapabilityContext
import com.aliothmoon.maafw.capability.PermissionTier
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.maa.MaaStatus
import com.aliothmoon.maafw.privileged.FakeDisplaySizeGateway
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.PiParser
import com.aliothmoon.maafw.project.PiTextResolver
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.runner.AgentResultChannel
import com.aliothmoon.maafw.runner.AgentTaskResultParser
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.DispatchTaskSpec
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.GameFpsReader
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.PassthroughFocusContentResolver
import com.aliothmoon.maafw.runner.PetitTaskDependencyRegistry
import com.aliothmoon.maafw.runner.RecordingPreviewPort
import com.aliothmoon.maafw.runner.RunDispatchCoordinator
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.runner.RuntimeTask
import com.aliothmoon.maafw.runner.StubRunnerPort
import com.aliothmoon.maafw.runner.StubRunnerScenario
import com.aliothmoon.maafw.runner.TaskCategory
import com.aliothmoon.maafw.runner.TaskOutcome
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogQueryFilter
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.StructuredSqliteLogBackend
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.FileNotFoundException
import java.io.InputStream

/**
 * M5/P5 全链路单测：任务成熟度解析（含真实 48 任务 / 8 分组校验）、筛选统计、实验性护栏、
 * `ReadOnlyTools` 透出与 `TASK_RESULT` `domain` + `maturity` 结构化落库闭环。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class TaskMaturityAndGuardrailTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun repoPiRoot(): File =
        File("../resource").takeIf { File(it, "interface.json").isFile } ?: File("resource")

    @Test
    fun `TaskMaturity fromRaw parses known values tolerantly and falls back to STABLE`() {
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw("stable"))
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw("  STABLE "))
        assertEquals(TaskMaturity.NEW, TaskMaturity.fromRaw("new"))
        assertEquals(TaskMaturity.NEW, TaskMaturity.fromRaw("New"))
        assertEquals(TaskMaturity.EXPERIMENTAL, TaskMaturity.fromRaw("experimental"))
        assertEquals(TaskMaturity.EXPERIMENTAL, TaskMaturity.fromRaw(" EXPERIMENTAL "))
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw(null))
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw(""))
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw("   "))
        assertEquals(TaskMaturity.STABLE, TaskMaturity.fromRaw("beta_unknown"))
    }

    @Test
    fun `PiParser parses maturity field and preserves default STABLE for legacy packs`() {
        val raw = """
            {
              "interface_version": 2,
              "task": [
                {"name": "LegacyStable", "entry": "LegacyStable"},
                {"name": "ExplicitNew", "entry": "ExplicitNew", "maturity": "new"},
                {"name": "ExplicitExp", "entry": "ExplicitExp", "maturity": "experimental"},
                {"name": "UnknownMaturity", "entry": "UnknownMaturity", "maturity": "canary"}
              ]
            }
        """.trimIndent()
        val parsed = PiParser.parseFile("interface.json", raw, PassthroughTextResolver)
        assertTrue(parsed.diagnostics.none { it.severity == DiagnosticSeverity.Error })
        val byName = parsed.tasks.associateBy { it.name }
        assertEquals(TaskMaturity.STABLE, byName.getValue("LegacyStable").maturity)
        assertEquals(TaskMaturity.NEW, byName.getValue("ExplicitNew").maturity)
        assertEquals(TaskMaturity.EXPERIMENTAL, byName.getValue("ExplicitExp").maturity)
        assertEquals(TaskMaturity.STABLE, byName.getValue("UnknownMaturity").maturity)
    }

    @Test
    fun `real repo interface json satisfies 48-task 8-group maturity distribution and de-bracketed labels`() {
        val piRoot = repoPiRoot()
        assertTrue("Expected repo resource/interface.json", File(piRoot, "interface.json").isFile)
        val loaded = ProjectLoader(DirectoryProjectSource(piRoot)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val ready = loaded as ProjectLoadResult.Ready
        assertTrue(
            "Expected zero Error diagnostics, got ${ready.diagnostics}",
            ready.diagnostics.none { it.severity == DiagnosticSeverity.Error },
        )

        val def = ready.definition
        assertEquals(65, def.tasks.size)
        assertEquals(8, def.groups.size)
        assertEquals(
            listOf("game_control", "routine", "periodic", "gathering", "crafting", "mapping", "assist", "developer"),
            def.groups.map { it.name },
        )
        assertTrue(
            "Expected top-level description to mention 65 tasks, got: ${def.metadata.description}",
            def.metadata.description.orEmpty().contains("65"),
        )

        val counts = countTaskMaturities(def.tasks.map { it.maturity })
        assertEquals(65, counts.total)
        assertEquals(27, counts.stable)
        assertEquals(28, counts.newCount)
        assertEquals(10, counts.experimental)

        val expectedNew = setOf(
            "PetitInlandLakeFishing",
            "PetitAlbumSync",
            "PetitOpenMeteors",
            "PetitDailyFriendChat",
            "PetitDailyNeighbor",
            "PetitNeighborPreferenceScan",
            "PetitBackpackScan",
            "PetitFurnitureDyeing",
            "PetitValueCook",
            "PetitCookingInventoryScan",
            "PetitCookingRecipeScan",
            "PetitRecipeExplore",
            "PetitCraftQueue",
            "PetitShopItemScan",
            "PetitGlenSellDailyFish",
            "PetitGlenSellDishes",
            "PetitStaminaResupply",
            "PetitCoastalPickup",
            "PetitCustomSequence",
            "PetitRhythmChallenge",
            "PetitMusicPlay",
            "PetitAutoWoodcutting",
            "PetitWoodcutPickup",
            "PetitIslandMapInit",
            "PetitIslandMapUpdate",
            "PetitIslandHdStitch",
            "PetitAutoFlowerPicking",
            "PetitFlowerPlacement",
        )
        val expectedExtDailyTasks = setOf(
            "PetitExtStarAnchor",
            "PetitExtYunguoCommission",
            "PetitExtCropMarket",
            "PetitExtPhoto78",
            "PetitExtRebelStone",
            "PetitExtNpcGift",
            "PetitExtLucaTree",
        )
        val expectedExperimental = expectedExtDailyTasks + setOf(
            "PetitPlanetBlueprintBuild",
            "PetitInspectUI",
            "PetitSixPondFishing",
        )
        assertEquals(expectedNew, def.tasks.filter { it.maturity == TaskMaturity.NEW }.map { it.name }.toSet())
        assertEquals(
            expectedExperimental,
            def.tasks.filter { it.maturity == TaskMaturity.EXPERIMENTAL }.map { it.name }.toSet(),
        )

        // 8 大分组精确归属校验（assist 仅留 4 项纯伴随探索辅助）
        val tasksByGroup = def.groups.associate { grp ->
            grp.name to def.tasks.filter { grp.name in it.groups }.map { it.name }.toSet()
        }
        assertEquals(setOf("PetitStartApp", "PetitStopApp"), tasksByGroup["game_control"])
        assertEquals(20, tasksByGroup.getValue("routine").size)
        assertEquals(
            setOf(
                "PetitFixedFishing",
                "PetitCoastalFishing",
                "PetitRiverFishing",
                "PetitInlandLakeFishing",
                "PetitBazaarBridgeFishing",
                "PetitSixPondFishing",
            ),
            tasksByGroup["periodic"],
        )
        assertEquals(
            setOf(
                "PetitCoastalPickup",
                "PetitAutoTongs",
                "PetitAutoBugCatch",
                "PetitAutoPickup",
                "PetitAutoWoodcutting",
                "PetitWoodcutPickup",
                "PetitAutoFlowerPicking",
                "PetitFlowerPlacement",
            ),
            tasksByGroup["gathering"],
        )
        assertEquals(
            setOf(
                "PetitAutoCooking",
                "PetitValueCook",
                "PetitCookingInventoryScan",
                "PetitCookingRecipeScan",
                "PetitRecipeExplore",
                "PetitAssistCrafting",
                "PetitCraftQueue",
                "PetitAutoRhythm",
                "PetitRhythmChallenge",
                "PetitMusicPlay",
            ),
            tasksByGroup["crafting"],
        )
        assertEquals(
            setOf(
                "PetitIslandMapInit",
                "PetitIslandMapUpdate",
                "PetitIslandHdStitch",
                "PetitPlanetBlueprintBuild",
                "PetitAutoNavigate",
                "PetitAutoRecovery",
                "PetitCustomSequence",
            ),
            tasksByGroup["mapping"],
        )
        assertEquals(
            setOf("PetitExplorationAssist", "PetitAutoReel", "PetitAutoEat", "PetitAutoDialogue"),
            tasksByGroup["assist"],
        )
        assertEquals(expectedExtDailyTasks + "PetitInspectUI", tasksByGroup["developer"])

        // 去手写括号与 developer 分组校验
        val blueprintBuild = def.task("PetitPlanetBlueprintBuild")
        val inspectUi = def.task("PetitInspectUI")
        assertNotNull(blueprintBuild)
        assertNotNull(inspectUi)
        assertEquals("星球蓝图自动建设", blueprintBuild!!.label)
        assertTrue("PetitInspectUI must keep developer group", "developer" in inspectUi!!.groups)
        assertEquals(null, def.task("PetitExtendedDaily"))
        for (extName in expectedExtDailyTasks) {
            val extTask = def.task(extName)
            assertNotNull("Expected split experimental task $extName", extTask)
            assertTrue("$extName must keep developer group", "developer" in extTask!!.groups)
            assertFalse("$extName must not be default_check=true", extTask.defaultCheck)
        }

        // 老配置中已勾选的实验性任务在解析后依然有效可执行，绝不被静默禁用
        val cfgId = RunConfigurationId("legacy-exp-cfg")
        val userCfg = UserConfiguration(
            initialized = true,
            activeConfigurationId = cfgId,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "老配置兼容",
                    tasks = listOf(
                        ConfiguredTask(taskName = "PetitFixedFishing", enabled = true, instanceId = "t1"),
                        ConfiguredTask(taskName = "PetitInlandLakeFishing", enabled = true, instanceId = "t2"),
                        ConfiguredTask(taskName = "PetitPlanetBlueprintBuild", enabled = true, instanceId = "t3"),
                    ),
                ),
            ),
        )
        val resolved = ConfigurationResolver.resolve(def, userCfg)
        val resolvedTasks = resolved.activeConfiguration!!.tasks
        assertEquals(TaskMaturity.STABLE, resolvedTasks[0].maturity)
        assertEquals(TaskMaturity.NEW, resolvedTasks[1].maturity)
        assertEquals(TaskMaturity.EXPERIMENTAL, resolvedTasks[2].maturity)
        assertTrue("Legacy enabled experimental task must stay effectiveEnabled", resolvedTasks[2].effectiveEnabled)

        val expCatalogItems = filterCatalogGroupsByMaturity(resolved.taskCatalog, TaskMaturityFilter.EXPERIMENTAL)
            .flatMap { it.tasks }
            .map { it.taskName }
            .toSet()
        assertEquals(expectedExperimental, expCatalogItems)

        val newCatalogItems = filterCatalogGroupsByMaturity(resolved.taskCatalog, TaskMaturityFilter.NEW)
            .flatMap { it.tasks }
            .map { it.taskName }
            .toSet()
        assertEquals(expectedNew, newCatalogItems)
    }

    @Test
    fun `experimental guardrail prompts only on first enable when global switch is off`() {
        assertFalse(requiresExperimentalGuardrail(TaskMaturity.STABLE, enabling = true, experimentalTasksEnabled = false, acknowledgedInSession = false))
        assertFalse(requiresExperimentalGuardrail(TaskMaturity.NEW, enabling = true, experimentalTasksEnabled = false, acknowledgedInSession = false))
        assertFalse(requiresExperimentalGuardrail(TaskMaturity.EXPERIMENTAL, enabling = false, experimentalTasksEnabled = false, acknowledgedInSession = false))
        assertTrue(requiresExperimentalGuardrail(TaskMaturity.EXPERIMENTAL, enabling = true, experimentalTasksEnabled = false, acknowledgedInSession = false))
        assertFalse(requiresExperimentalGuardrail(TaskMaturity.EXPERIMENTAL, enabling = true, experimentalTasksEnabled = false, acknowledgedInSession = true))
        assertFalse(requiresExperimentalGuardrail(TaskMaturity.EXPERIMENTAL, enabling = true, experimentalTasksEnabled = true, acknowledgedInSession = false))
    }

    @Test
    fun `SessionViewModel shares session experimental acknowledgements and global switch with fail-closed UI contracts`() {
        val defaultUi = SessionUiState()
        assertFalse("SessionUiState must fail-closed by default", defaultUi.experimentalTasksEnabled)
        assertTrue(defaultUi.acknowledgedExperimentalTasks.isEmpty())

        // 契约核验：主界面与添加面板默认参数均 fail-closed，悬浮窗双入口接入内嵌护栏且不弹 AlertDialog
        val sheetsSrc = File("src/main/java/com/aliothmoon/maafw/ui/tasks/Sheets.kt").readText(Charsets.UTF_8)
        val listSrc = File("src/main/java/com/aliothmoon/maafw/ui/tasks/TasksContentComponents.kt").readText(Charsets.UTF_8)
        val overlaySrc = File("src/main/java/com/aliothmoon/maafw/overlay/OverlayTaskSplit.kt").readText(Charsets.UTF_8)
        assertFalse("Sheets.kt must not default experimentalTasksEnabled to true", "experimentalTasksEnabled: Boolean = true" in sheetsSrc)
        assertFalse("TasksContentComponents.kt must not default experimentalTasksEnabled to true", "experimentalTasksEnabled: Boolean = true" in listSrc)
        assertTrue("OverlayTaskSplit.kt must wire requiresExperimentalGuardrail", "requiresExperimentalGuardrail(" in overlaySrc)
        assertTrue("OverlayTaskSplit.kt must render ExperimentalTaskGuardOverlay", "ExperimentalTaskGuardOverlay(" in overlaySrc)
        assertFalse("OverlayTaskSplit.kt must never use AlertDialog in FloatingX window", "AlertDialog(" in overlaySrc)

        val dispatcher = UnconfinedTestDispatcher()
        val piRoot = temp.newFolder("vm-pi-root")
        val logDir = temp.newFolder("vm-log-dir")
        MaaDispatchers.setForTest(io = dispatcher, default = dispatcher)
        AppPaths.setForTest(root = piRoot, logDir = logDir)
        AppLocales.setApplyOverrideForTest { }
        Dispatchers.setMain(dispatcher)
        var vm: SessionViewModel? = null
        try {
            runTest(dispatcher) {
                val settings = FakeAppSettingsGateway()
                val def = ProjectDefinition(
                    name = "PetitMeow",
                    version = "0.4.0",
                    controllers = listOf(ControllerDefinition()),
                    resources = listOf(ResourceDefinition("default", listOf("resource"))),
                    tasks = listOf(
                        TaskDefinition(
                            name = "PetitPlanetBlueprintBuild",
                            entry = "PetitPlanetBlueprintBuild",
                            label = "星球蓝图自动建设",
                            description = null,
                            groups = listOf("planet"),
                            optionNames = emptyList(),
                            pipelineOverride = JsonObject(emptyMap()),
                            controllers = emptyList(),
                            resources = emptyList(),
                            defaultCheck = false,
                            maturity = TaskMaturity.EXPERIMENTAL,
                        ),
                    ),
                    groups = listOf(TaskGroupDefinition("planet", "星球")),
                    options = emptyMap(),
                    templates = emptyList(),
                )
                val cfgId = RunConfigurationId("c-exp")
                val store = InMemoryUserConfigurationStore(
                    UserConfiguration(
                        initialized = true,
                        activeResourceName = "default",
                        configurations = listOf(
                            RunConfiguration(
                                id = cfgId,
                                name = "实验测试",
                                tasks = listOf(
                                    ConfiguredTask("PetitPlanetBlueprintBuild", enabled = false, instanceId = "exp-1"),
                                ),
                            ),
                        ),
                        activeConfigurationId = cfgId,
                    ),
                )
                val project = FakeProjectRepository(ProjectState.Ready(def, emptyList()))
                val permissions = FakePermissionGateway()
                val runner = StubRunnerPort(scope = backgroundScope, scenario = StubRunnerScenario())
                val launcher = RunLauncher(
                    projectRepository = project,
                    configurationStore = store,
                    runnerPort = runner,
                    prechecks = emptyList(),
                    hooks = emptyList(),
                    runMode = { RunMode.BACKGROUND },
                    scope = backgroundScope,
                    journal = DiscardingRunJournal,
                    renderText = { it.toString() },
                )
                val focusDispatcher = FocusDispatcher(project, PassthroughFocusContentResolver, runner, backgroundScope)
                val recorder = RunLogRecorder(focusDispatcher, RunSessionLogStore(), { it.toString() }, { false }, backgroundScope)
                val emptyPkg = object : PiPackage {
                    override fun manifest(): List<String> = emptyList()
                    override fun open(path: String): InputStream = throw FileNotFoundException(path)
                }
                val createdVm = SessionViewModel(
                    projectRepository = project,
                    configurationStore = store,
                    runnerPort = runner,
                    runLauncher = launcher,
                    previewPort = RecordingPreviewPort(),
                    permissionGateway = permissions,
                    servicePort = FakePrivilegedServicePort(),
                    displaySize = FakeDisplaySizeGateway(),
                    appSettings = settings,
                    focusDispatcher = focusDispatcher,
                    recorder = recorder,
                    gameFpsWatcher = GameFpsWatcher(
                        object : GameFpsReader { override suspend fun readGameFps(): Float? = 30f },
                        DiscardingRunJournal,
                        backgroundScope,
                    ),
                    piInstall = PiInstallCoordinator(PiInstaller(emptyPkg, versionCode = 1)),
                    welcomeResolver = WelcomeResolver { null },
                    deviceConfigProbe = DeviceConfigProbe { mockk(relaxed = true) },
                )
                vm = createdVm

                // 初始：全局关闭且会话确认集为空 -> 首次勾选实验任务触发护栏，且 ViewModel 下沉检查阻断绕过添加/开启
                assertFalse(createdVm.uiState.value.experimentalTasksEnabled)
                assertTrue(createdVm.uiState.value.acknowledgedExperimentalTasks.isEmpty())
                createdVm.onIntent(SessionIntent.ToggleTask(cfgId, "exp-1", true))
                assertFalse(
                    "Unacknowledged experimental task must not be enabled via raw ToggleTask",
                    store.current.configurations.first().tasks.first { it.instanceId == "exp-1" }.enabled,
                )
                createdVm.onIntent(SessionIntent.ConfirmAddTasks(cfgId, listOf("PetitPlanetBlueprintBuild")))
                assertEquals(
                    "Unacknowledged experimental task must not be added via raw ConfirmAddTasks",
                    1,
                    store.current.configurations.first().tasks.size,
                )
                assertTrue(
                    requiresExperimentalGuardrail(
                        maturity = TaskMaturity.EXPERIMENTAL,
                        enabling = true,
                        experimentalTasksEnabled = createdVm.uiState.value.experimentalTasksEnabled,
                        acknowledgedInSession = "PetitPlanetBlueprintBuild" in createdVm.uiState.value.acknowledgedExperimentalTasks,
                    ),
                )

                // 忽略空白名；确认后主界面与悬浮窗共享同一套会话已确认集合，且放行后续启用/添加，不改全局开关
                createdVm.onIntent(SessionIntent.AcknowledgeExperimentalTask("   "))
                createdVm.onIntent(SessionIntent.AcknowledgeExperimentalTask(" PetitPlanetBlueprintBuild "))
                assertEquals(setOf("PetitPlanetBlueprintBuild"), createdVm.uiState.value.acknowledgedExperimentalTasks)
                assertFalse(createdVm.uiState.value.experimentalTasksEnabled)
                createdVm.onIntent(SessionIntent.ToggleTask(cfgId, "exp-1", true))
                assertTrue(
                    "Acknowledged experimental task must be toggleable on",
                    store.current.configurations.first().tasks.first { it.instanceId == "exp-1" }.enabled,
                )
                createdVm.onIntent(SessionIntent.ToggleTask(cfgId, "exp-1", false))
                assertFalse(
                    "Disabling experimental task must never be blocked",
                    store.current.configurations.first().tasks.first { it.instanceId == "exp-1" }.enabled,
                )
                assertFalse(
                    requiresExperimentalGuardrail(
                        maturity = TaskMaturity.EXPERIMENTAL,
                        enabling = true,
                        experimentalTasksEnabled = createdVm.uiState.value.experimentalTasksEnabled,
                        acknowledgedInSession = "PetitPlanetBlueprintBuild" in createdVm.uiState.value.acknowledgedExperimentalTasks,
                    ),
                )

                // 其他未确认实验任务仍触发护栏，直到开启全局开关
                assertTrue(
                    requiresExperimentalGuardrail(
                        maturity = TaskMaturity.EXPERIMENTAL,
                        enabling = true,
                        experimentalTasksEnabled = createdVm.uiState.value.experimentalTasksEnabled,
                        acknowledgedInSession = "PetitExtStarAnchor" in createdVm.uiState.value.acknowledgedExperimentalTasks,
                    ),
                )
                createdVm.onIntent(SessionIntent.SetExperimentalTasksEnabled(true))
                assertTrue(createdVm.uiState.value.experimentalTasksEnabled)
                assertTrue(settings.experimentalTasksEnabled.value)
                assertFalse(
                    requiresExperimentalGuardrail(
                        maturity = TaskMaturity.EXPERIMENTAL,
                        enabling = true,
                        experimentalTasksEnabled = createdVm.uiState.value.experimentalTasksEnabled,
                        acknowledgedInSession = false,
                    ),
                )
            }
        } finally {
            // 必须早于 Dispatchers.resetMain() 取消 viewModelScope，退订 LiveThermalStatusBus 等全局单例流
            vm?.viewModelScope?.cancel()
            Dispatchers.resetMain()
            MaaDispatchers.resetForTest()
            AppPaths.resetForTest()
            AppLocales.resetForTest()
        }
    }

    @Test
    fun `ReadOnlyTools list_tasks and get_task_options expose maturity while keeping PetitInspectUI exposure intact`() = runTest {
        val loaded = ProjectLoader(DirectoryProjectSource(repoPiRoot())).load() as ProjectLoadResult.Ready
        val def = loaded.definition
        val projFlow = MutableStateFlow<ProjectState>(ProjectState.Ready(def, emptyList()))
        val repo = object : ProjectRepository {
            override val state: StateFlow<ProjectState> = projFlow
            override suspend fun reload() = Unit
            override suspend fun ensureLoaded() = Unit
        }
        val cfgFlow = MutableStateFlow(UserConfiguration(initialized = true))
        val cfgStore = object : UserConfigurationStore {
            override val data: Flow<UserConfiguration> = cfgFlow
            override suspend fun update(transform: (UserConfiguration) -> UserConfiguration): UserConfiguration =
                transform(cfgFlow.value).also { cfgFlow.value = it }
        }
        val platform = mockk<CapabilityPlatform>(relaxed = true)
        every { platform.projectRepository } returns repo
        every { platform.configurationStore } returns cfgStore

        val registry = CapabilityFactory.createRegistry(platform)
        val ctx = DefaultCapabilityContext(platform, permissionChecker = { it == PermissionTier.READ_ONLY })

        val listResult = registry.invokeTool("list_tasks", JsonObject(emptyMap()), setOf(PermissionTier.READ_ONLY), ctx)
        assertTrue("Expected Success, got $listResult", listResult is CapabilityResult.Success)
        val tasksArr = (listResult as CapabilityResult.Success).data.getValue("tasks").jsonArray
        val byName = tasksArr.associate { it.jsonObject.getValue("name").jsonPrimitive.content to it.jsonObject }

        // developer 组隐藏 7 项 PetitExt* 实验任务，维持 PetitInspectUI 与新增业务任务显式公开暴露策略
        assertEquals(58, byName.size)
        assertTrue("PetitBackpackScan must be exposed", "PetitBackpackScan" in byName)
        assertTrue("PetitMusicPlay must be exposed", "PetitMusicPlay" in byName)
        assertEquals("new", byName.getValue("PetitMusicPlay").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitIslandHdStitch must be exposed", "PetitIslandHdStitch" in byName)
        assertEquals("new", byName.getValue("PetitIslandHdStitch").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitFurnitureDyeing must be exposed", "PetitFurnitureDyeing" in byName)
        assertEquals("new", byName.getValue("PetitFurnitureDyeing").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitGlenSellDishes must be exposed", "PetitGlenSellDishes" in byName)
        assertEquals("new", byName.getValue("PetitGlenSellDishes").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitNeighborPreferenceScan must be exposed", "PetitNeighborPreferenceScan" in byName)
        assertEquals("new", byName.getValue("PetitNeighborPreferenceScan").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitShopItemScan must be exposed", "PetitShopItemScan" in byName)
        assertEquals("new", byName.getValue("PetitShopItemScan").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitValueCook must be exposed", "PetitValueCook" in byName)
        assertTrue("PetitCookingInventoryScan must be exposed", "PetitCookingInventoryScan" in byName)
        assertEquals("new", byName.getValue("PetitCookingInventoryScan").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitCookingRecipeScan must be exposed", "PetitCookingRecipeScan" in byName)
        assertEquals("new", byName.getValue("PetitCookingRecipeScan").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitRecipeExplore must be exposed", "PetitRecipeExplore" in byName)
        assertEquals("new", byName.getValue("PetitRecipeExplore").getValue("maturity").jsonPrimitive.content)
        assertTrue("PetitCraftQueue must be exposed", "PetitCraftQueue" in byName)
        assertTrue("PetitWoodcutPickup must be exposed", "PetitWoodcutPickup" in byName)
        assertTrue("PetitFlowerPlacement must be exposed", "PetitFlowerPlacement" in byName)
        assertEquals("new", byName.getValue("PetitFlowerPlacement").getValue("maturity").jsonPrimitive.content)
        assertFalse("PetitSixPondCalibrate must be removed", "PetitSixPondCalibrate" in byName)
        assertTrue("PetitInspectUI must stay explicitly exposed", "PetitInspectUI" in byName)
        assertEquals("experimental", byName.getValue("PetitInspectUI").getValue("maturity").jsonPrimitive.content)
        val hiddenExtTasks = listOf(
            "PetitExtendedDaily",
            "PetitExtStarAnchor",
            "PetitExtYunguoCommission",
            "PetitExtCropMarket",
            "PetitExtPhoto78",
            "PetitExtRebelStone",
            "PetitExtNpcGift",
            "PetitExtLucaTree",
        )
        for (hiddenName in hiddenExtTasks) {
            assertFalse("$hiddenName must stay hidden in developer group", hiddenName in byName)
        }
        val hiddenOptResult = registry.invokeTool(
            "get_task_options",
            buildJsonObject { put("task", "PetitExtStarAnchor") },
            setOf(PermissionTier.READ_ONLY),
            ctx,
        )
        assertTrue("Hidden developer task must be rejected by get_task_options", hiddenOptResult is CapabilityResult.Failure)
        assertEquals("stable", byName.getValue("PetitFixedFishing").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitInlandLakeFishing").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitAutoFlowerPicking").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitOpenMeteors").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitGlenSellDailyFish").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitStaminaResupply").getValue("maturity").jsonPrimitive.content)
        assertEquals("new", byName.getValue("PetitRhythmChallenge").getValue("maturity").jsonPrimitive.content)
        assertEquals("experimental", byName.getValue("PetitPlanetBlueprintBuild").getValue("maturity").jsonPrimitive.content)

        val optResult = registry.invokeTool(
            "get_task_options",
            buildJsonObject { put("task", "PetitPlanetBlueprintBuild") },
            setOf(PermissionTier.READ_ONLY),
            ctx,
        )
        assertTrue("Expected Success, got $optResult", optResult is CapabilityResult.Success)
        val optObj = (optResult as CapabilityResult.Success).data
        assertEquals("experimental", optObj.getValue("maturity").jsonPrimitive.content)
    }

    @Test
    fun `PetitBackpackScan is registered as self-preflight business task skipping live world probe`() {
        val dep = PetitTaskDependencyRegistry.resolve("PetitBackpackScan")
        assertFalse(dep.providesWorldReady)
        assertFalse(dep.requiresWorldReady)
        assertEquals(TaskCategory.BUSINESS, dep.category)
        assertTrue(PetitTaskDependencyRegistry.blocksOnWorldProviderFailure("PetitBackpackScan"))

        val musicDep = PetitTaskDependencyRegistry.resolve("PetitMusicPlay")
        assertFalse(musicDep.providesWorldReady)
        assertFalse(musicDep.requiresWorldReady)
        assertEquals(TaskCategory.BUSINESS, musicDep.category)
        assertTrue(PetitTaskDependencyRegistry.blocksOnWorldProviderFailure("PetitMusicPlay"))

        val stitchDep = PetitTaskDependencyRegistry.resolve("PetitIslandHdStitch")
        assertFalse(stitchDep.providesWorldReady)
        assertTrue(stitchDep.requiresWorldReady)
        assertEquals(TaskCategory.BUSINESS, stitchDep.category)
        assertTrue(PetitTaskDependencyRegistry.blocksOnWorldProviderFailure("PetitIslandHdStitch"))
    }

    @Test
    fun `TASK_RESULT domain and maturity propagate from C++ stdout through coordinator into SQLite structured_events`() {
        val dispatcher = UnconfinedTestDispatcher()
        val logDir = temp.newFolder("m5-logs")
        val resultDir = temp.newFolder("m5-results")
        AppPaths.setForTest(logDir = logDir)
        MaaDispatchers.setForTest(io = dispatcher)
        try {
            runTest(dispatcher) {
                val channel = AgentResultChannel(resultDir)
                val resultFile = channel.prepareForTask(
                    executionId = "exec-m5-37",
                    taskInstanceId = "inst-blueprint",
                    taskAttempt = 1,
                    displayGeneration = 11L,
                    taskName = "PetitPlanetBlueprintBuild",
                    entry = "PetitPlanetBlueprintBuild",
                )
                channel.onDirectAgentOutput(
                    """@@PETIT:TASK_RESULT@@ {"action":"PetitPlanetBlueprintBuild","ok":true,"domain":"planet","maturity":"experimental","stage":"completed","detail":"placed_all"}""",
                )

                val receipt = channel.readReceipt(
                    executionId = "exec-m5-37",
                    taskInstanceId = "inst-blueprint",
                    taskAttempt = 1,
                    resultFile = resultFile,
                    awaitIfMissing = false,
                )
                assertNotNull(receipt)
                assertEquals("planet", receipt!!.domain)
                assertEquals("experimental", receipt.maturity)

                // 幂等合并：主回执缺 domain 时从次要回执无损补齐
                val parsedPrimary = AgentTaskResultParser.parseJson(
                    """{"action":"PetitAutoWoodcutting","ok":true,"stage":"chop_finished","maturity":"new"}""",
                )!!
                val parsedSecondary = AgentTaskResultParser.parseJson(
                    """{"action":"PetitAutoWoodcutting","ok":true,"domain":"world","maturity":"new","fallback":true}""",
                )!!
                val merged = AgentTaskResultParser.chooseMoreSpecificReceipt(parsedSecondary, parsedPrimary)
                assertEquals("world", merged.domain)
                assertEquals("new", merged.maturity)

                val coordinator = RunDispatchCoordinator(
                    executionId = "exec-m5-37",
                    frozenDisplayGeneration = 11L,
                    strictDisplayGeneration = true,
                )
                val settled = coordinator.settleExecutedTask(
                    task = DispatchTaskSpec(
                        index = 0,
                        taskName = "PetitPlanetBlueprintBuild",
                        entry = "PetitPlanetBlueprintBuild",
                        taskInstanceId = "inst-blueprint",
                        taskAttempt = 1,
                        providesWorldReady = false,
                        requiresWorldReady = false,
                        taskCategory = TaskCategory.BUSINESS,
                    ),
                    frameworkStatus = MaaStatus.SUCCEEDED,
                    receipt = receipt,
                    currentDisplayGeneration = 11L,
                )
                assertEquals(TaskOutcome.SUCCEEDED.name, settled.outcome.outcome)
                assertEquals("planet", settled.outcome.evidence["domain"])
                assertEquals("experimental", settled.outcome.evidence["maturity"])

                val backend = InMemoryStructuredBackend()
                val store = SingleWriterLogStore(
                    backend = backend,
                    baseDispatcher = StandardTestDispatcher(testScheduler),
                    appSessionId = "app-m5-37",
                )
                val runner = LocalTestRunnerPort()
                val aggregator = RunProgressAggregator("app-m5-37", clock = { 30_000L })
                val recorder = RunLogRecorder(
                    focusDispatcher = FocusDispatcher(
                        projectRepository = FakeProjectRepository(
                            ProjectState.Ready(
                                ProjectDefinition(
                                    name = "PetitMeow",
                                    version = "0.4.0",
                                    resources = emptyList(),
                                    tasks = emptyList(),
                                    groups = emptyList(),
                                    options = emptyMap(),
                                    templates = emptyList(),
                                ),
                                emptyList(),
                            ),
                        ),
                        resolver = PassthroughFocusContentResolver,
                        runnerPort = runner,
                        scope = backgroundScope,
                    ),
                    store = RunSessionLogStore(),
                    renderText = { text -> (text as? UiText.Verbatim)?.value ?: "<res>" },
                    includeDetails = { false },
                    scope = backgroundScope,
                    clock = { 30_000L },
                    progressAggregator = aggregator,
                    structuredStore = store,
                )
                val plan = RunPlan(
                    projectName = "PetitMeow",
                    projectVersion = "0.4.0",
                    controller = ControllerDefinition(),
                    resource = ResourceDefinition("default", listOf("resource")),
                    runConfigurationId = RunConfigurationId("cfg-m5-37"),
                    tasks = listOf(
                        RuntimeTask(
                            taskName = "PetitPlanetBlueprintBuild",
                            entry = "PetitPlanetBlueprintBuild",
                            pipelineOverrides = emptyList(),
                            label = "星球蓝图自动建设",
                            taskInstanceId = "inst-blueprint",
                            taskAttempt = 1,
                        ),
                    ),
                )
                recorder.begin(plan, "exec-m5-37")
                runner.emit(
                    RunnerEvent.TaskFinished(
                        index = settled.outcome.index,
                        success = settled.outcome.success,
                        cancelled = settled.outcome.cancelled,
                        taskInstanceId = settled.outcome.taskInstanceId,
                        taskAttempt = settled.outcome.taskAttempt,
                        outcome = TaskOutcome.fromWire(settled.outcome.outcome),
                        errorCode = settled.outcome.errorCode,
                        causeEventId = settled.outcome.causeEventId,
                        eventId = settled.outcome.eventId,
                        sourceSeq = settled.outcome.sourceSeq,
                        lastStage = settled.outcome.lastStage,
                        message = settled.outcome.message,
                        evidence = settled.outcome.evidence,
                    ),
                    executionId = "exec-m5-37",
                )
                advanceUntilIdle()

                val persisted = store.queryStructured(StructuredEventFilter(executionId = "exec-m5-37"))
                val blueprintEvent = persisted.firstOrNull { it.taskInstanceId == "inst-blueprint" }
                assertNotNull(blueprintEvent)
                assertEquals("planet", blueprintEvent!!.evidence["domain"])
                assertEquals("experimental", blueprintEvent.evidence["maturity"])
                store.close()
            }
        } finally {
            AppPaths.resetForTest()
            MaaDispatchers.resetForTest()
        }
    }

    private object PassthroughTextResolver : PiTextResolver {
        override fun label(raw: String?): String? = raw
        override fun description(raw: String?): String? = raw
    }

    private class LocalTestRunnerPort : RunnerPort {
        override val state: StateFlow<RunnerState> = MutableStateFlow(RunnerState(phase = RunnerPhase.Idle))
        private val flow = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
        override val events: Flow<RunnerEventEnvelope> = flow
        override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult = RunnerCommandResult.Accepted
        override suspend fun stop(): RunnerCommandResult = RunnerCommandResult.Accepted
        suspend fun emit(event: RunnerEvent, executionId: String) {
            flow.emit(RunnerEventEnvelope(executionId = executionId, taskLabel = "星球蓝图自动建设", event = event))
        }
    }

    private class InMemoryStructuredBackend : StructuredSqliteLogBackend {
        val structuredEvents = mutableListOf<StructuredLogEvent>()
        val snapshots = linkedMapOf<String, AuthoritativeRunSnapshot>()

        override fun initializeSchema() = Unit
        override fun schemaVersion(): Int = 2
        override fun insertBatch(events: List<LogEvent>) = Unit
        override fun query(filter: LogQueryFilter): List<LogEvent> = emptyList()
        override fun pruneOldestBeyond(maxRows: Int): Int = 0
        override fun countAll(): Int = 0
        override fun insertStructuredBatch(events: List<StructuredLogEvent>) {
            for (e in events) {
                if (structuredEvents.none { it.eventId == e.eventId }) {
                    structuredEvents += e
                }
            }
        }
        override fun queryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> =
            structuredEvents
                .filter { filter.executionId == null || it.executionId == filter.executionId }
                .filter { filter.taskInstanceId == null || it.taskInstanceId == filter.taskInstanceId }
                .take(filter.limit)
        override fun pruneStructuredBeyond(maxRows: Int): Int = 0
        override fun countStructured(): Int = structuredEvents.size
        override fun upsertSessionSnapshot(snapshot: AuthoritativeRunSnapshot) {
            snapshots[snapshot.executionId ?: "app:${snapshot.appSessionId}"] = snapshot
        }
        override fun queryUnclosedSessionSnapshots(excludeAppSessionId: String): List<AuthoritativeRunSnapshot> = emptyList()
        override fun queryLatestSnapshot(executionId: String?, onlyFailed: Boolean): AuthoritativeRunSnapshot? =
            executionId?.let { snapshots[it] } ?: snapshots.values.lastOrNull()
        override fun close() = Unit
    }
}
