package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.GameServerPackageResolver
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
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.privileged.FakeDisplaySizeGateway
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.SystemPermissionState
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.ForegroundModePrecheck
import com.aliothmoon.maafw.runner.GameFpsReader
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.KeepAliveHook
import com.aliothmoon.maafw.runner.PassthroughFocusContentResolver
import com.aliothmoon.maafw.runner.RecordingPreviewPort
import com.aliothmoon.maafw.runner.RecordingRunKeepAlive
import com.aliothmoon.maafw.runner.RunLaunchResult
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.StubRunnerPort
import com.aliothmoon.maafw.runner.StubRunnerScenario
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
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

private object EmptyForegroundPiPackage : PiPackage {
    override fun manifest(): List<String> = emptyList()
    override fun open(path: String): InputStream = throw FileNotFoundException(path)
}

@OptIn(ExperimentalCoroutinesApi::class)
class SessionViewModelForegroundTest {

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
        tempPiDir = createTempDirectory("pi-fg-install").toFile()
        tempLogDir = createTempDirectory("pi-fg-log").toFile()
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

    private fun readyStore(
        configId: RunConfigurationId = RunConfigurationId("c1"),
        tasks: List<ConfiguredTask> = listOf(ConfiguredTask("启动游戏", instanceId = "t1")),
    ) = InMemoryUserConfigurationStore(
        UserConfiguration(
            initialized = true,
            activeResourceName = "官服",
            configurations = listOf(RunConfiguration(configId, "日常", tasks)),
            activeConfigurationId = configId,
        ),
    )

    private fun TestScope.buildFixture(
        settings: FakeAppSettingsGateway = FakeAppSettingsGateway(),
        permissions: FakePermissionGateway = FakePermissionGateway(),
        servicePort: FakePrivilegedServicePort = FakePrivilegedServicePort(),
        displaySize: FakeDisplaySizeGateway = FakeDisplaySizeGateway(aspectSupported = false),
        preview: RecordingPreviewPort = RecordingPreviewPort(),
        runner: StubRunnerPort = StubRunnerPort(
            scope = backgroundScope,
            scenario = StubRunnerScenario(prepareDelayMillis = 60_000, taskDelayMillis = 60_000),
        ),
    ): Pair<SessionViewModel, RunLauncher> {
        val project = FakeProjectRepository(ProjectState.Ready(definition, emptyList()))
        val store = readyStore()
        val launcher = RunLauncher(
            projectRepository = project,
            configurationStore = store,
            runnerPort = runner,
            prechecks = listOf(ForegroundModePrecheck),
            hooks = listOf(KeepAliveHook(RecordingRunKeepAlive())),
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
        val vm = SessionViewModel(
            projectRepository = project,
            configurationStore = store,
            runnerPort = runner,
            runLauncher = launcher,
            previewPort = preview,
            permissionGateway = permissions,
            servicePort = servicePort,
            displaySize = displaySize,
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
            piInstall = PiInstallCoordinator(PiInstaller(EmptyForegroundPiPackage, versionCode = 1)),
            welcomeResolver = WelcomeResolver { null },
        )
        return vm to launcher
    }

    @Test
    fun `effective run mode forces foreground and clears preview resolution under accessibility backend`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.BACKGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.ACCESSIBILITY)
            }
            val (vm, _) = buildFixture(settings = settings, permissions = permissions)
            backgroundScope.launch { vm.uiState.collect {} }
            advanceUntilIdle()

            assertEquals(RunMode.FOREGROUND, vm.uiState.value.runMode)
            assertNull(vm.uiState.value.previewResolution)

            // 切回特权后端 + 后台模式后恢复后台预览分辨率
            permissions.state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
            advanceUntilIdle()
            assertEquals(RunMode.BACKGROUND, vm.uiState.value.runMode)
            assertNotNull(vm.uiState.value.previewResolution)
        }

    @Test
    fun `openControlOverlay succeeds under accessibility backend on non 16 to 9 display without privileged service`() =
        runTest(mainDispatcher) {
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(
                    configuredBackend = RemoteBackend.ACCESSIBILITY,
                    accessibilityAvailable = true,
                    accessibilityGranted = false,
                )
                serviceState.value = PrivilegedServiceState.Disconnected
                systemPermissions.value = SystemPermissionState(overlay = true)
            }
            val (vm, _) = buildFixture(
                permissions = permissions,
                displaySize = FakeDisplaySizeGateway(aspectSupported = false),
            )
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            vm.onIntent(SessionIntent.ShowOverlay)
            advanceUntilIdle()

            assertTrue(effects.any { it is SessionEffect.ShowOverlay })
            assertTrue(
                effects.none {
                    it is SessionEffect.ShowMessage &&
                        (it.message.isResource(R.string.foreground_service_required) ||
                            it.message.isResource(R.string.foreground_resolution_required))
                },
            )
        }

    @Test
    fun `openControlOverlay guides accessibility and overlay permissions when missing`() =
        runTest(mainDispatcher) {
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(
                    configuredBackend = RemoteBackend.ACCESSIBILITY,
                    accessibilityAvailable = false,
                )
                systemPermissions.value = SystemPermissionState(overlay = false)
            }
            val (vm, _) = buildFixture(permissions = permissions)
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            vm.onIntent(SessionIntent.ShowOverlay)
            advanceUntilIdle()
            assertTrue(SessionEffect.RequestSystemPermission(SystemPermission.Accessibility) in effects)
            assertTrue(effects.none { it is SessionEffect.ShowOverlay })

            effects.clear()
            permissions.state.value = permissions.state.value.copy(accessibilityAvailable = true)
            vm.onIntent(SessionIntent.ShowOverlay)
            advanceUntilIdle()
            assertTrue(SessionEffect.RequestSystemPermission(SystemPermission.Overlay) in effects)
            assertTrue(effects.none { it is SessionEffect.ShowOverlay })
        }

    @Test
    fun `in app foreground start checks overlay permission then accessibility capture before launching`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.FOREGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(
                    configuredBackend = RemoteBackend.ACCESSIBILITY,
                    accessibilityAvailable = true,
                    accessibilityGranted = false,
                )
                systemPermissions.value = SystemPermissionState(overlay = false)
            }
            val runner = StubRunnerPort(
                scope = backgroundScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 60_000, taskDelayMillis = 60_000),
            )
            val (vm, _) = buildFixture(settings = settings, permissions = permissions, runner = runner)
            backgroundScope.launch { vm.uiState.collect {} }
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            // 1. 缺悬浮窗权限先引导授权
            vm.onIntent(SessionIntent.Start(surface = TaskSurface.InApp, range = TaskRange.From("t1")))
            advanceUntilIdle()
            assertTrue(SessionEffect.RequestSystemPermission(SystemPermission.Overlay) in effects)
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)

            // 2. 有悬浮窗但缺 MediaProjection 录屏授权：下发录屏授权续跑请求
            effects.clear()
            permissions.systemPermissions.value = SystemPermissionState(overlay = true)
            vm.onIntent(SessionIntent.Start(surface = TaskSurface.InApp, range = TaskRange.From("t1")))
            advanceUntilIdle()
            val pending = vm.uiState.value.pendingScreenCaptureStart
            assertNotNull(pending)
            assertEquals(TaskRange.From("t1"), pending?.range)
            assertEquals(RunnerPhase.Idle, runner.state.value.phase)

            vm.onIntent(SessionIntent.ConsumeScreenCaptureStart(pending!!.requestId))
            advanceUntilIdle()
            assertNull(vm.uiState.value.pendingScreenCaptureStart)

            // 3. 录屏授权就绪后一键拉起控制层并直接起跑，不再触发 runner_foreground_blocked
            effects.clear()
            permissions.state.value = permissions.state.value.copy(accessibilityGranted = true)
            vm.onIntent(SessionIntent.Start(surface = TaskSurface.InApp, range = TaskRange.From("t1")))
            advanceUntilIdle()
            assertTrue(effects.any { it is SessionEffect.ShowOverlay })
            assertTrue(
                effects.none {
                    it is SessionEffect.ShowMessage && it.message.isResource(R.string.runner_foreground_blocked)
                },
            )
            assertTrue(runner.state.value.phase.isBusy)
        }

    @Test
    fun `in app foreground start migrates live virtual display game before launching and degrades on failure`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.FOREGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
                serviceState.value = PrivilegedServiceState.Connected
                systemPermissions.value = SystemPermissionState(overlay = true)
            }
            val preview = RecordingPreviewPort().apply {
                targetAliveOnVirtualDisplay = true
                migrateToPrimaryResult = false // 模拟旧远端或热迁失败，仍应优雅降级继续主屏启动
            }
            val runner = StubRunnerPort(
                scope = backgroundScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 60_000, taskDelayMillis = 60_000),
            )
            val (vm, _) = buildFixture(
                settings = settings,
                permissions = permissions,
                preview = preview,
                runner = runner,
            )
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            vm.onIntent(SessionIntent.Start(surface = TaskSurface.InApp))
            advanceUntilIdle()

            assertTrue(effects.any { it is SessionEffect.ShowOverlay })
            assertEquals(listOf(GameServerPackageResolver.OFFICIAL_GAME_PACKAGE), preview.migrateCalls)
            assertTrue(runner.state.value.phase.isBusy)
        }

    @Test
    fun `SetRunMode to foreground clears idle empty VD silently and asks confirmation when game is alive`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply {
                runMode.value = RunMode.BACKGROUND
                suppressForegroundModeWarning.value = true
            }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
                serviceState.value = PrivilegedServiceState.Connected
            }
            val preview = RecordingPreviewPort().apply { targetAliveOnVirtualDisplay = false }
            val (vm, _) = buildFixture(settings = settings, permissions = permissions, preview = preview)
            backgroundScope.launch { vm.uiState.collect {} }
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            // 空屏关闭后台开关：静默切 FOREGROUND 并调 setVirtualDisplayModePrimary 释放空屏
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertEquals(RunMode.FOREGROUND, settings.runMode.value)
            assertEquals(1, preview.setPrimaryModeCount)
            assertNull(vm.uiState.value.pendingForegroundSwitchDialog)

            // 切回后台，模拟虚拟屏游戏存活
            vm.onIntent(SessionIntent.SetRunMode(RunMode.BACKGROUND))
            advanceUntilIdle()
            preview.targetAliveOnVirtualDisplay = true

            // 关闭后台开关：不得静默杀屏，必须弹二选一确认对话框
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertEquals(RunMode.BACKGROUND, settings.runMode.value)
            assertEquals(1, preview.setPrimaryModeCount)
            assertNotNull(vm.uiState.value.pendingForegroundSwitchDialog)

            // 选择「仅切换为前台模式」：只落配置，不迁移也不拆屏
            vm.onIntent(SessionIntent.ConfirmForegroundSwitchKeepOnly)
            advanceUntilIdle()
            assertEquals(RunMode.FOREGROUND, settings.runMode.value)
            assertNull(vm.uiState.value.pendingForegroundSwitchDialog)
            assertTrue(preview.migrateCalls.isEmpty())
            assertEquals(1, preview.setPrimaryModeCount)

            // 再次切回后台再关闭，选「迁回主屏并关闭虚拟屏」：写 FOREGROUND + 调 migrateAppToPrimaryDisplay
            vm.onIntent(SessionIntent.SetRunMode(RunMode.BACKGROUND))
            advanceUntilIdle()
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertNotNull(vm.uiState.value.pendingForegroundSwitchDialog)

            vm.onIntent(SessionIntent.ConfirmForegroundSwitchMigrate)
            advanceUntilIdle()
            assertEquals(RunMode.FOREGROUND, settings.runMode.value)
            assertNull(vm.uiState.value.pendingForegroundSwitchDialog)
            assertEquals(listOf(GameServerPackageResolver.OFFICIAL_GAME_PACKAGE), preview.migrateCalls)
            assertTrue(
                effects.any {
                    it is SessionEffect.ShowMessage && it.message.isResource(R.string.msg_migrated_to_primary_manual)
                },
            )
        }

    @Test
    fun `SetRunMode and manual migrate are rejected while running to preserve background isolation`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.BACKGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.ROOT)
                serviceState.value = PrivilegedServiceState.Connected
            }
            val preview = RecordingPreviewPort().apply { targetAliveOnVirtualDisplay = true }
            val runner = StubRunnerPort(
                scope = backgroundScope,
                scenario = StubRunnerScenario(prepareDelayMillis = 60_000, taskDelayMillis = 60_000),
            )
            val (vm, _) = buildFixture(
                settings = settings,
                permissions = permissions,
                preview = preview,
                runner = runner,
            )
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            // 先进入后台运行态
            vm.onIntent(SessionIntent.Start())
            advanceUntilIdle()
            assertTrue(runner.state.value.phase.isBusy)

            // 运行中禁止切模式也禁止切主屏
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            vm.onIntent(SessionIntent.MigrateToPrimaryForManualPlay)
            advanceUntilIdle()

            assertEquals(RunMode.BACKGROUND, settings.runMode.value)
            assertTrue(preview.migrateCalls.isEmpty())
            assertEquals(0, preview.setPrimaryModeCount)
            assertTrue(
                effects.any {
                    it is SessionEffect.ShowMessage && it.message.isResource(R.string.msg_locked_while_running)
                },
            )
        }

    @Test
    fun `manual migrate to primary keeps background preference and reports result`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.BACKGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
                serviceState.value = PrivilegedServiceState.Connected
            }
            val service = object : FakePrivilegedService() {
                override fun watchdogTargetPackage(): String = GameServerPackageResolver.BILIBILI_GAME_PACKAGE
            }
            val preview = RecordingPreviewPort().apply { migrateToPrimaryResult = true }
            val (vm, _) = buildFixture(
                settings = settings,
                permissions = permissions,
                servicePort = FakePrivilegedServicePort(service),
                preview = preview,
            )
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            vm.onIntent(SessionIntent.MigrateToPrimaryForManualPlay)
            advanceUntilIdle()

            assertEquals(listOf(GameServerPackageResolver.BILIBILI_GAME_PACKAGE), preview.migrateCalls)
            assertEquals(RunMode.BACKGROUND, settings.runMode.value)
            assertTrue(
                effects.any {
                    it is SessionEffect.ShowMessage && it.message.isResource(R.string.msg_migrated_to_primary_manual)
                },
            )
        }

    @Test
    fun `scheduled trigger remains blocked by ForegroundModePrecheck in foreground mode`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.FOREGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
            }
            val (_, launcher) = buildFixture(settings = settings, permissions = permissions)
            advanceUntilIdle()

            val result = launcher.launch(RunTrigger.Schedule(strategyId = "s1"))
            assertTrue(result is RunLaunchResult.Blocked)
            assertTrue((result as RunLaunchResult.Blocked).reason.isResource(R.string.runner_foreground_schedule_blocked))
        }

    @Test
    fun `disabling background mode shows warning until suppressed and never suppresses on dismiss`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway().apply { runMode.value = RunMode.BACKGROUND }
            val permissions = FakePermissionGateway().apply {
                state.value = RemoteAccessState(configuredBackend = RemoteBackend.SHIZUKU)
                serviceState.value = PrivilegedServiceState.Connected
            }
            val preview = RecordingPreviewPort().apply { targetAliveOnVirtualDisplay = false }
            val (vm, _) = buildFixture(settings = settings, permissions = permissions, preview = preview)
            backgroundScope.launch { vm.uiState.collect {} }
            advanceUntilIdle()

            // 未抑制时关闭后台模式：先弹出警告，不立即切换、不动虚拟屏
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertTrue(vm.uiState.value.pendingForegroundModeWarning)
            assertEquals(RunMode.BACKGROUND, settings.runMode.value)
            assertEquals(0, preview.setPrimaryModeCount)
            assertFalse(settings.suppressForegroundModeWarning.value)

            // 取消弹窗：维持后台模式，绝不落盘抑制标记
            vm.onIntent(SessionIntent.DismissForegroundModeWarning)
            advanceUntilIdle()
            assertFalse(vm.uiState.value.pendingForegroundModeWarning)
            assertEquals(RunMode.BACKGROUND, settings.runMode.value)
            assertFalse(settings.suppressForegroundModeWarning.value)

            // 再次关闭并确认（不勾选永不提示）：切换到前台模式且不落盘抑制标记
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertTrue(vm.uiState.value.pendingForegroundModeWarning)
            vm.onIntent(SessionIntent.ConfirmForegroundModeWarning(suppressFutureWarnings = false))
            advanceUntilIdle()
            assertFalse(vm.uiState.value.pendingForegroundModeWarning)
            assertEquals(RunMode.FOREGROUND, settings.runMode.value)
            assertEquals(1, preview.setPrimaryModeCount)
            assertFalse(settings.suppressForegroundModeWarning.value)

            // 前台切回后台：永不弹窗，直接切回
            vm.onIntent(SessionIntent.SetRunMode(RunMode.BACKGROUND))
            advanceUntilIdle()
            assertFalse(vm.uiState.value.pendingForegroundModeWarning)
            assertEquals(RunMode.BACKGROUND, settings.runMode.value)

            // 再次关闭并勾选永不提示：先落盘抑制标记再走既有存活游戏迁移弹窗
            preview.targetAliveOnVirtualDisplay = true
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertTrue(vm.uiState.value.pendingForegroundModeWarning)
            vm.onIntent(SessionIntent.ConfirmForegroundModeWarning(suppressFutureWarnings = true))
            advanceUntilIdle()
            assertFalse(vm.uiState.value.pendingForegroundModeWarning)
            assertTrue(settings.suppressForegroundModeWarning.value)
            assertNotNull(vm.uiState.value.pendingForegroundSwitchDialog)
            vm.onIntent(SessionIntent.ConfirmForegroundSwitchKeepOnly)
            advanceUntilIdle()
            assertEquals(RunMode.FOREGROUND, settings.runMode.value)

            // 后续从后台再切前台：已抑制，不再弹出分辨率警告，直接进入迁移检测
            vm.onIntent(SessionIntent.SetRunMode(RunMode.BACKGROUND))
            advanceUntilIdle()
            vm.onIntent(SessionIntent.SetRunMode(RunMode.FOREGROUND))
            advanceUntilIdle()
            assertFalse(vm.uiState.value.pendingForegroundModeWarning)
            assertNotNull(vm.uiState.value.pendingForegroundSwitchDialog)
        }
}
