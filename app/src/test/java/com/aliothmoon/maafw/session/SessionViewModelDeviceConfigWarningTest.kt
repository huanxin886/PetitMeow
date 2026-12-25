package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.privileged.FakeDisplaySizeGateway
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.runner.DeviceConfigEvaluator
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DeviceConfigReport
import com.aliothmoon.maafw.runner.DeviceConfigSnapshot
import com.aliothmoon.maafw.runner.DeviceConfigTier
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.GameFpsReader
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.PassthroughFocusContentResolver
import com.aliothmoon.maafw.runner.RecordingPreviewPort
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.StubRunnerPort
import com.aliothmoon.maafw.runner.StubRunnerScenario
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import kotlinx.serialization.json.JsonObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.FileNotFoundException
import java.io.InputStream
import kotlin.io.path.createTempDirectory

private object EmptyDeviceWarnPiPackage : PiPackage {
    override fun manifest(): List<String> = emptyList()
    override fun open(path: String): InputStream = throw FileNotFoundException(path)
}

@OptIn(ExperimentalCoroutinesApi::class)
class SessionViewModelDeviceConfigWarningTest {

    private val mainDispatcher = UnconfinedTestDispatcher()
    private val emptyJson = JsonObject(emptyMap())

    private val definition = ProjectDefinition(
        name = "demo",
        version = "1",
        controllers = listOf(ControllerDefinition()),
        resources = listOf(ResourceDefinition("官服", listOf("./base"))),
        tasks = listOf(
            TaskDefinition(
                name = "启动游戏",
                entry = "Start",
                label = "启动游戏",
                description = null,
                groups = emptyList(),
                optionNames = emptyList(),
                pipelineOverride = emptyJson,
                controllers = emptyList(),
                resources = emptyList(),
                defaultCheck = true,
            ),
        ),
        groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
        options = emptyMap(),
        templates = emptyList(),
        translations = emptyMap(),
    )

    private lateinit var tempPiDir: java.io.File
    private lateinit var tempLogDir: java.io.File

    @Before
    fun setUp() {
        tempPiDir = createTempDirectory("pi-devwarn-install").toFile()
        tempLogDir = createTempDirectory("pi-devwarn-log").toFile()
        MaaDispatchers.setForTest(io = mainDispatcher, default = mainDispatcher)
        AppPaths.setForTest(root = tempPiDir, logDir = tempLogDir)
        AppLocales.setApplyOverrideForTest { }
        Dispatchers.setMain(mainDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
        MaaDispatchers.resetForTest()
        AppPaths.resetForTest()
        AppLocales.resetForTest()
        tempPiDir.deleteRecursively()
        tempLogDir.deleteRecursively()
    }

    private fun snapshotFor(
        apiLevel: Int = 34,
        abis: List<String> = listOf("arm64-v8a"),
        cores: Int = 8,
        maxCoreFreqMhz: Int = 3_200,
        totalRamMb: Long = 11_000L,
        availRamMb: Long = 3_500L,
        freeStorageMb: Long = 10_000L,
        backend: RemoteBackend = RemoteBackend.SHIZUKU,
        backendAvailable: Boolean = true,
    ): DeviceConfigReport = DeviceConfigEvaluator.evaluate(
        DeviceConfigSnapshot(
            apiLevel = apiLevel,
            androidRelease = "14",
            supportedAbis = abis,
            realCpuCores = cores,
            maxCoreFreqMhz = maxCoreFreqMhz,
            avgCoreFreqMhz = if (maxCoreFreqMhz > 0) 2_600 else -1,
            highPerfCoreCount = if (maxCoreFreqMhz >= 2_200) cores else 0,
            readableFreqCoreCount = if (maxCoreFreqMhz > 0) cores else 0,
            cpuFreqClusterSummary = if (maxCoreFreqMhz > 0) "${cores}×3.20GHz" else "",
            totalRamMb = totalRamMb,
            availRamMb = availRamMb,
            freeStorageMb = freeStorageMb,
            configuredBackend = backend,
            backendAvailable = backendAvailable,
            backendGranted = backendAvailable,
            totalManagedModels = 3,
            installedModelsCount = 3,
        ),
    )

    private fun TestScope.buildVm(
        reportProvider: () -> DeviceConfigReport,
        settings: FakeAppSettingsGateway = FakeAppSettingsGateway(),
        projectState: ProjectState = ProjectState.Ready(definition, emptyList()),
    ): Pair<SessionViewModel, StubRunnerPort> {
        val project = FakeProjectRepository(projectState)
        val configId = RunConfigurationId("c1")
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                activeResourceName = "官服",
                configurations = listOf(
                    RunConfiguration(configId, "日常", listOf(ConfiguredTask("启动游戏", instanceId = "t1"))),
                ),
                activeConfigurationId = configId,
            ),
        )
        val permissions = FakePermissionGateway()
        val runner = StubRunnerPort(
            scope = backgroundScope,
            // 保持短于 RunLauncher.SETTLE_TIMEOUT_MS (60s)，避免与收尾超时在同一虚拟刻度竞态
            scenario = StubRunnerScenario(prepareDelayMillis = 10_000, taskDelayMillis = 10_000),
        )
        val launcher = RunLauncher(
            projectRepository = project,
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = {
                EffectiveRunModeResolver.resolve(
                    requested = settings.runMode.value,
                    backend = permissions.state.value.configuredBackend,
                    foregroundAllowed = true,
                )
            },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { it.toString() },
            releaseDispatcher = mainDispatcher,
        )
        val focusDispatcher = FocusDispatcher(
            projectRepository = project,
            resolver = PassthroughFocusContentResolver,
            runnerPort = runner,
            scope = backgroundScope,
        )
        val recorder = RunLogRecorder(
            focusDispatcher = focusDispatcher,
            store = RunSessionLogStore(),
            renderText = { it.toString() },
            includeDetails = { false },
            scope = backgroundScope,
        )
        val piInstaller = PiInstaller(EmptyDeviceWarnPiPackage, versionCode = 1)
        val vm = SessionViewModel(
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
                object : GameFpsReader {
                    override suspend fun readGameFps(): Float? = 30f
                },
                DiscardingRunJournal,
                backgroundScope,
            ),
            piInstall = PiInstallCoordinator(piInstaller),
            welcomeResolver = WelcomeResolver { null },
            deviceConfigProbe = DeviceConfigProbe { reportProvider() },
        )
        return vm to runner
    }

    @Test
    fun `OPTIMAL and RECOMMENDED tiers start directly with zero warning dialog`() = runTest(mainDispatcher) {
        val optimalReport = snapshotFor()
        assertEquals(DeviceConfigTier.OPTIMAL, optimalReport.tier)
        val (optVm, optRunner) = buildVm(reportProvider = { optimalReport })
        optVm.onIntent(SessionIntent.Start(TaskSurface.InApp))
        assertNull(optVm.uiState.value.pendingDeviceConfigWarning)
        assertTrue(optRunner.state.value.phase != RunnerPhase.Idle)

        val recommendedReport = snapshotFor(totalRamMb = 7_400L)
        assertEquals(DeviceConfigTier.RECOMMENDED, recommendedReport.tier)
        val (recVm, recRunner) = buildVm(reportProvider = { recommendedReport })
        recVm.onIntent(SessionIntent.Start(TaskSurface.InApp))
        assertNull(recVm.uiState.value.pendingDeviceConfigWarning)
        assertTrue(recRunner.state.value.phase != RunnerPhase.Idle)

        // SELinux 受限读取不到主频 -> 封顶 RECOMMENDED 且不触发启动前风险弹窗
        val restrictedFreqReport = snapshotFor(maxCoreFreqMhz = -1)
        assertEquals(DeviceConfigTier.RECOMMENDED, restrictedFreqReport.tier)
        assertTrue(restrictedFreqReport.issues.isEmpty())
        val (rfVm, rfRunner) = buildVm(reportProvider = { restrictedFreqReport })
        rfVm.onIntent(SessionIntent.Start(TaskSurface.InApp))
        assertNull(rfVm.uiState.value.pendingDeviceConfigWarning)
        assertTrue(rfRunner.state.value.phase != RunnerPhase.Idle)
    }

    @Test
    fun `UNUSABLE and MAY_HAVE_ISSUES intercept both InApp and Overlay starts and dismiss keeps suppress false`() =
        runTest(mainDispatcher) {
            val unusable = snapshotFor(abis = listOf("armeabi-v7a"))
            assertEquals(DeviceConfigTier.UNUSABLE, unusable.tier)
            val settings = FakeAppSettingsGateway()
            val (vm, runner) = buildVm(reportProvider = { unusable }, settings = settings)

            vm.onIntent(SessionIntent.Start(surface = TaskSurface.Overlay, range = TaskRange.From("t1")))

            val warning = vm.uiState.value.pendingDeviceConfigWarning
            assertNotNull(warning)
            assertEquals(DeviceConfigTier.UNUSABLE, warning!!.report.tier)
            assertEquals(TaskSurface.Overlay, warning.surface)
            assertEquals(TaskRange.From("t1"), warning.range)
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)

            // 点取消关闭警告后不启动任务，也不持久化永不提示
            vm.onIntent(SessionIntent.DismissDeviceConfigWarning)
            assertNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)
            assertFalse(settings.suppressDeviceConfigWarning.value)
        }

    @Test
    fun `ConfirmDeviceConfigWarning resumes once without double prompt and persists suppress when checked`() =
        runTest(mainDispatcher) {
            val degraded = snapshotFor(totalRamMb = 5_600L)
            assertEquals(DeviceConfigTier.MAY_HAVE_ISSUES, degraded.tier)
            val settings = FakeAppSettingsGateway()
            var probeCount = 0
            val (vm, runner) = buildVm(
                reportProvider = {
                    probeCount++
                    degraded
                },
                settings = settings,
            )

            // 1. 首次点击启动被拦截
            vm.onIntent(SessionIntent.Start(TaskSurface.InApp))
            assertNotNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertEquals(1, probeCount)
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)

            // 2. 不勾选「永不提示」点仍然启动 -> 放行续跑且不连环弹窗
            vm.onIntent(SessionIntent.ConfirmDeviceConfigWarning(suppressFutureWarnings = false))
            assertNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertFalse(settings.suppressDeviceConfigWarning.value)
            assertEquals(1, probeCount)
            assertTrue(runner.state.value.phase != RunnerPhase.Idle)

            // 等本轮结束回到 Idle 后重新启动：由于未勾选永不提示，再次拦截
            vm.onIntent(SessionIntent.Stop)
            advanceTimeBy(65_000)
            runCurrent()
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)
            vm.onIntent(SessionIntent.Start(TaskSurface.InApp))
            assertNotNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertEquals(2, probeCount)

            // 3. 勾选「永不提示」并确认 -> 持久化标记并放行
            vm.onIntent(SessionIntent.ConfirmDeviceConfigWarning(suppressFutureWarnings = true))
            assertTrue(settings.suppressDeviceConfigWarning.value)
            assertNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertTrue(runner.state.value.phase != RunnerPhase.Idle)

            // 4. 回到 Idle 后再启动 -> 永不提示生效，零弹窗直接启动
            vm.onIntent(SessionIntent.Stop)
            advanceTimeBy(65_000)
            runCurrent()
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)
            vm.onIntent(SessionIntent.Start(TaskSurface.InApp))
            assertNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertEquals(2, probeCount)
            assertTrue(runner.state.value.phase != RunnerPhase.Idle)
        }

    @Test
    fun `bypassDeviceConfigWarning skips pre-start warning on continuation flows`() = runTest(mainDispatcher) {
        val unusable = snapshotFor(apiLevel = 27)
        val (vm, runner) = buildVm(reportProvider = { unusable })

        vm.onIntent(SessionIntent.Start(TaskSurface.InApp, bypassDeviceConfigWarning = true))

        assertNull(vm.uiState.value.pendingDeviceConfigWarning)
        assertTrue(runner.state.value.phase != RunnerPhase.Idle)
    }

    @Test
    fun `non-ready project skips warning popup and delegates to normal ProjectNotReady handling`() =
        runTest(mainDispatcher) {
            var probed = false
            val (vm, _) = buildVm(
                reportProvider = {
                    probed = true
                    snapshotFor(apiLevel = 27)
                },
                projectState = ProjectState.Loading,
            )
            val effects = mutableListOf<SessionEffect>()
            val job = launch { vm.effects.collect { effects += it } }

            vm.onIntent(SessionIntent.Start(TaskSurface.InApp))

            assertFalse(probed)
            assertNull(vm.uiState.value.pendingDeviceConfigWarning)
            assertTrue(effects.any { it is SessionEffect.ShowMessage })
            job.cancel()
        }
}
