package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.i18n.uiTextFormatted
import com.aliothmoon.maafw.privileged.AuthAndPiErrorCodes
import com.aliothmoon.maafw.privileged.AuthAttemptOutcome
import com.aliothmoon.maafw.privileged.AuthAttemptResult
import com.aliothmoon.maafw.privileged.FakeDisplaySizeGateway
import com.aliothmoon.maafw.privileged.FakePermissionGateway
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.privileged.ShizukuReadiness
import com.aliothmoon.maafw.privileged.ShizukuReadinessStage
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.service.resolveForegroundNotificationSnapshot
import com.aliothmoon.maafw.session.SessionEffect
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionViewModel
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.telemetry.ActiveTelemetry
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.telemetry.TelemetryController
import com.aliothmoon.maafw.telemetry.TelemetryRuntime
import com.aliothmoon.maafw.ui.logs.resolveDefaultDiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.Runs
import io.mockk.every
import io.mockk.just
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.SentryEvent
import io.sentry.SentryLogLevel
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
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
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.io.FileNotFoundException
import java.io.InputStream
import kotlin.io.path.createTempDirectory

/**
 * 覆盖四组跨边界真实入口接线的回归测试（对照 #56 审查清单）：
 * 1. RES-01：`SessionViewModel` 手动分辨率固定后切换资源模板不得静默覆盖，FOLLOW_RESOURCE 仍自动联动；
 * 2. LOG-01：`LogExportController` 默认范围解析（无任务 -> AuthAndBoot、失败 -> LatestFailure、成功 -> CurrentRun）；
 * 3. LOG-01：`RunForegroundService` 通知快照与 `TelemetryController` 本地 `report.json` 统一对齐权威 `AuthoritativeRunSnapshot`；
 * 4. AUTH-01：`SessionViewModel.requestRemoteAccess` 引导事件落地及授权失败本地化错误提示。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class RealEntryCrossGroupWiringTest {

    private val mainDispatcher = UnconfinedTestDispatcher()
    private val emptyJson = JsonObject(emptyMap())
    private lateinit var tempDir: File

    private val multiResourceDefinition = ProjectDefinition(
        name = "petit",
        version = "1",
        controllers = listOf(ControllerDefinition()),
        resources = listOf(
            ResourceDefinition("default", listOf("./resource_720p")),
            ResourceDefinition("1080P", listOf("./resource_1080p")),
        ),
        tasks = listOf(
            TaskDefinition(
                name = "StartGame",
                entry = "PetitStartApp",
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

    private object EmptyPiPackage : PiPackage {
        override fun manifest(): List<String> = emptyList()
        override fun open(path: String): InputStream = throw FileNotFoundException(path)
    }

    private object NoOpTelemetryRuntime : TelemetryRuntime {
        override fun init(
            telemetry: ActiveTelemetry,
            release: String,
            appVersion: String,
            buildType: String,
            secretsProvider: () -> List<String>,
        ) = Unit

        override fun endSessionAndClose() = Unit
        override fun startTransaction(name: String, op: String): ISpan = NoOpSpan.getInstance()
        override fun setTag(key: String, value: String) = Unit
        override fun addBreadcrumb(breadcrumb: Breadcrumb) = Unit
        override fun captureEvent(event: SentryEvent): String = event.eventId.toString()
        override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) = Unit
    }

    @Before
    fun setUp() {
        tempDir = createTempDirectory("real-entry-wiring").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.Default } returns mainDispatcher
        every { MaaDispatchers.IO } returns mainDispatcher
        mockkObject(AppPaths)
        every { AppPaths.ROOT } returns File(tempDir, "root").apply { mkdirs() }
        every { AppPaths.LOG_DIR } returns File(tempDir, "logs").apply { mkdirs() }
        every { AppPaths.DEBUG_DIR } returns File(tempDir, "debug").apply { mkdirs() }
        mockkObject(AppLocales)
        every { AppLocales.apply(any()) } just Runs
        ServiceBootLogger.resetForTest(
            externalDebugDir = File(tempDir, "debug"),
            internalFallbackDir = File(tempDir, "internal-debug"),
        )
        Dispatchers.setMain(mainDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
        unmockkObject(MaaDispatchers)
        unmockkObject(AppPaths)
        unmockkObject(AppLocales)
        tempDir.deleteRecursively()
    }

    private fun TestScope.createVm(
        permissions: PermissionGateway = FakePermissionGateway(),
        settings: FakeAppSettingsGateway = FakeAppSettingsGateway(),
    ): SessionViewModel {
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                activeResourceName = "default",
                configurations = listOf(
                    RunConfiguration(
                        id = RunConfigurationId("c1"),
                        name = "日常",
                        tasks = listOf(ConfiguredTask("StartGame", instanceId = "t1")),
                    ),
                ),
                activeConfigurationId = RunConfigurationId("c1"),
            ),
        )
        val project = FakeProjectRepository(ProjectState.Ready(multiResourceDefinition, emptyList()))
        val runner = StubRunnerPort(
            scope = CoroutineScope(mainDispatcher),
            scenario = StubRunnerScenario(prepareDelayMillis = 0, taskDelayMillis = 0),
        )
        val focusDispatcher = FocusDispatcher(project, PassthroughFocusContentResolver, runner, backgroundScope)
        val recorder = RunLogRecorder(
            focusDispatcher = focusDispatcher,
            store = RunSessionLogStore(),
            renderText = { it.toString() },
            includeDetails = { false },
            scope = backgroundScope,
        )
        val launcher = RunLauncher(
            projectRepository = project,
            configurationStore = store,
            runnerPort = runner,
            prechecks = emptyList(),
            hooks = emptyList(),
            runMode = { settings.runMode.value },
            scope = backgroundScope,
            journal = DiscardingRunJournal,
            renderText = { it.toString() },
        )
        val fpsWatcher = GameFpsWatcher(
            reader = object : GameFpsReader {
                override suspend fun readGameFps(): Float? = 60f
            },
            journal = DiscardingRunJournal,
            scope = backgroundScope,
        )
        val piInstall = PiInstallCoordinator(PiInstaller(EmptyPiPackage, versionCode = 1))
        return SessionViewModel(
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
            gameFpsWatcher = fpsWatcher,
            piInstall = piInstall,
            welcomeResolver = WelcomeResolver { null },
        )
    }

    @Test
    fun `manual resolution preset is preserved when switching resource templates while follow mode auto updates`() =
        runTest(mainDispatcher) {
            val settings = FakeAppSettingsGateway()
            val vm = createVm(settings = settings)
            advanceUntilIdle()

            // 默认 FOLLOW_RESOURCE：切换 1080P 资源自动联动到 1080P 预设
            assertEquals(DisplayResolutionPolicy.FOLLOW_RESOURCE, settings.resolutionPolicy.value)
            vm.onIntent(SessionIntent.SelectResource("1080P"))
            advanceUntilIdle()
            assertEquals(1080, settings.resolutionPreset.value.resolution.height)

            // 用户显式设置自定义 1600x900@260：策略切为 MANUAL_FIXED，后续切回 720P(default) 严禁覆盖
            val customPreset = ResolutionPreset("1600×900", DisplayResolution(1600, 900), 260)
            vm.onIntent(SessionIntent.SetResolutionPreset(customPreset))
            advanceUntilIdle()
            assertEquals(DisplayResolutionPolicy.MANUAL_FIXED, settings.resolutionPolicy.value)
            assertEquals("1600x900@260", settings.resolutionPreset.value.id)

            vm.onIntent(SessionIntent.SelectResource("default"))
            advanceUntilIdle()
            assertEquals("1600x900@260", settings.resolutionPreset.value.id)
        }

    @Test
    fun `requestRemoteAccess logs guide event and emits localized error on fresh failed auth attempt`() =
        runTest(mainDispatcher) {
            val delegate = FakePermissionGateway().apply {
                readiness.value = ShizukuReadiness(ShizukuReadinessStage.Ready)
                readinessIgnoringSkip.value = ShizukuReadiness(ShizukuReadinessStage.NotRunning)
            }
            var nextErrorCode: String? = null
            val permissions = object : PermissionGateway by delegate {
                override suspend fun requestRemoteAccess(): Boolean {
                    val code = nextErrorCode
                    if (code != null) {
                        val attemptId = ServiceBootLogger.nextAttemptId("auth")
                        val ev = ServiceBootLogger.record(
                            source = "auth",
                            stage = "auth",
                            event = "auth_failed",
                            attemptId = attemptId,
                            outcome = "FAILED",
                            errorCode = code,
                            critical = true,
                        )
                        ServiceBootLogger.publishAuthAttempt(
                            AuthAttemptResult(
                                attemptId = attemptId,
                                backend = RemoteBackend.SHIZUKU,
                                granted = false,
                                outcome = AuthAttemptOutcome.CALLBACK_TIMEOUT,
                                errorCode = code,
                                eventId = ev.eventId,
                            ),
                        )
                    }
                    return false
                }
            }
            val vm = createVm(permissions = permissions)
            val effects = mutableListOf<SessionEffect>()
            backgroundScope.launch { vm.effects.collect { effects += it } }
            advanceUntilIdle()

            // 1. Shizuku 未运行时：强制弹引导并落地 auth_guide_shown 诊断事件
            vm.onIntent(SessionIntent.RequestRemoteAccess)
            advanceUntilIdle()
            assertTrue(
                ServiceBootLogger.snapshotEvents().any {
                    it.event == "auth_guide_shown" && it.errorCode == AuthAndPiErrorCodes.AUTH_BINDER_PENDING
                },
            )

            // 2. Shizuku 处于 NeedAuth 但回调超时：必须向用户发出本地化错误提示
            delegate.readinessIgnoringSkip.value = ShizukuReadiness(ShizukuReadinessStage.NeedAuth)
            nextErrorCode = AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT
            vm.onIntent(SessionIntent.RequestRemoteAccess)
            advanceUntilIdle()
            assertTrue(
                effects.any {
                    it is SessionEffect.ShowMessage && it.message.isResource(R.string.auth_error_callback_timeout)
                },
            )

            // 3. 若下一次失败未发布新 AuthAttemptResult，不得重复弹出旧错误
            val countBefore = effects.size
            nextErrorCode = null
            vm.onIntent(SessionIntent.RequestRemoteAccess)
            advanceUntilIdle()
            assertEquals(countBefore, effects.size)
        }

    @Test
    fun `resolveDefaultDiagnosticExportScope routes no-run, failed, and healthy runs accurately`() {
        assertEquals(DiagnosticExportScope.AuthAndBoot, resolveDefaultDiagnosticExportScope(null))

        val bootOnly = AuthoritativeRunSnapshot(appSessionId = "s-1", executionId = null)
        assertEquals(DiagnosticExportScope.AuthAndBoot, resolveDefaultDiagnosticExportScope(bootOnly))

        val failedRun = AuthoritativeRunSnapshot(
            appSessionId = "s-1",
            executionId = "exec-fail",
            sessionOutcome = SessionOutcome.FAILED,
        )
        assertEquals(DiagnosticExportScope.LatestFailure, resolveDefaultDiagnosticExportScope(failedRun))

        val interruptedRun = failedRun.copy(sessionOutcome = SessionOutcome.INTERRUPTED)
        assertEquals(DiagnosticExportScope.LatestFailure, resolveDefaultDiagnosticExportScope(interruptedRun))

        val healthyRun = failedRun.copy(sessionOutcome = SessionOutcome.COMPLETED)
        assertEquals(DiagnosticExportScope.CurrentRun, resolveDefaultDiagnosticExportScope(healthyRun))
    }

    @Test
    fun `foreground notification snapshot prefers matching authoritative snapshot without inflating progress`() {
        val aggregator = RunProgressAggregator(appSessionId = "s-fgs", clock = { 10_000L })
        aggregator.beginRun(
            executionId = "exec-fgs-1",
            plannedTasks = listOf(
                PlannedTaskSpec("start#1", "StartGame", "启动游戏", providesWorldReady = true),
                PlannedTaskSpec("patrol#2", "CoastalPatrol", "海岸巡逻", requiresWorldReady = true),
            ),
        )
        aggregator.onTaskStarted("exec-fgs-1", "start#1", taskAttempt = 1)
        val authSnap = aggregator.currentSnapshot()

        val runnerState = RunnerState(
            phase = RunnerPhase.Running,
            activeExecution = ActiveExecution(
                executionId = "exec-fgs-1",
                runConfigurationId = RunConfigurationId("c1"),
                currentTaskName = "StartGame",
                completedTaskCount = 0,
                totalTaskCount = 2,
                taskResults = emptyList(),
            ),
        )

        val resolved = resolveForegroundNotificationSnapshot(runnerState, "等待进入主世界", authSnap)
        assertEquals(authSnap.snapshotRevision, resolved.snapshotRevision)
        assertEquals(0, resolved.progress)
        assertEquals("0/2", resolved.shortCriticalText)
        assertTrue(resolved.contentText.contains("等待进入主世界"))
    }

    @Test
    fun `telemetry controller reconciles local report with authoritative snapshot regardless of arrival order`() =
        runTest(mainDispatcher) {
            val runsDir = File(tempDir, "runs")
            val store = RunDiagnosticsStore(runsDir)
            val aggregator = RunProgressAggregator(appSessionId = "s-tel", clock = { 20_000L })
            val events = MutableSharedFlow<RunnerEventEnvelope>(extraBufferCapacity = 32)
            val projectState = MutableStateFlow<ProjectState>(ProjectState.Loading)
            val settings = FakeAppSettingsGateway()

            val controller = TelemetryController(
                projectState = projectState,
                settings = settings,
                runnerEvents = events,
                scope = backgroundScope,
                secrets = { emptyList() },
                runtime = NoOpTelemetryRuntime,
                logSources = { emptyList() },
                crashDir = { File(tempDir, "crash") },
                collectRunTags = { emptyMap() },
                diagnosticsStoreProvider = { store },
                clock = { 20_000L },
                ioDispatcher = mainDispatcher,
                authoritativeSnapshotFlow = aggregator.snapshot,
            )
            controller.setup()
            advanceUntilIdle()

            // 模拟 TelemetryController 先收到 ExecutionFinished，稍后 RunProgressAggregator 才提交 ENDED 快照
            val runId = "exec-race-1"
            aggregator.beginRun(
                executionId = runId,
                plannedTasks = listOf(
                    PlannedTaskSpec("start#1", "StartGame", "启动游戏", providesWorldReady = true),
                    PlannedTaskSpec("patrol#2", "CoastalPatrol", "海岸巡逻", requiresWorldReady = true),
                ),
            )
            aggregator.onTaskStarted(runId, "start#1", taskAttempt = 1)
            events.emit(
                RunnerEventEnvelope(
                    executionId = runId,
                    event = RunnerEvent.Progress(completed = 0, total = 2, taskName = "StartGame"),
                    taskLabel = "启动游戏",
                ),
            )
            events.emit(
                RunnerEventEnvelope(
                    executionId = runId,
                    taskLabel = "启动游戏",
                    event = RunnerEvent.Log("hud wait started"),
                ),
            )
            // 先到 ExecutionFinished（此时 aggregator 尚未 endRun）
            events.emit(
                RunnerEventEnvelope(
                    executionId = runId,
                    taskLabel = "启动游戏",
                    event = RunnerEvent.ExecutionFinished(
                        ExecutionResult.Failed(
                            reason = uiTextFormatted("WORLD_HUD_TIMEOUT"),
                            errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                        ),
                    ),
                ),
            )
            advanceUntilIdle()

            // 后到权威快照提交：start#1 FAILED + patrol#2 BLOCKED + endRun
            aggregator.onTaskSettled(
                executionId = runId,
                taskInstanceId = "start#1",
                taskAttempt = 1,
                status = TaskLifecycleStatus.FAILED,
                eventId = "ev-hud-timeout",
                errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
                postTimeoutInputEvidenceCount = 0,
            )
            aggregator.onTaskSettled(
                executionId = runId,
                taskInstanceId = "patrol#2",
                taskAttempt = 0,
                status = TaskLifecycleStatus.BLOCKED,
                eventId = "ev-patrol-blocked",
                errorCode = ObservabilityErrorCode.DEPENDENCY_NOT_READY,
                causeEventId = "ev-hud-timeout",
            )
            val finalSnap = aggregator.endRun(
                executionId = runId,
                requestedOutcome = SessionOutcome.FAILED,
                errorCode = ObservabilityErrorCode.WORLD_HUD_TIMEOUT,
            )
            advanceUntilIdle()

            val persisted = store.loadReport(runId)
            assertNotNull("report.json must be persisted", persisted)
            assertEquals(finalSnap.snapshotRevision, persisted!!.snapshotRevision)
            assertEquals(RunDiagnosticReport.OUTCOME_FAILED, persisted.outcome)
            assertEquals(ObservabilityErrorCode.WORLD_HUD_TIMEOUT, persisted.primaryErrorCode)
            assertEquals("ev-hud-timeout", persisted.primaryCauseEventId)
            assertEquals(0, persisted.postTimeoutInputs)
            assertEquals(2, persisted.tasks.size)
            assertEquals(RunTaskDiagnostic.STATUS_FAILED, persisted.tasks[0].status)
            assertEquals(RunTaskDiagnostic.STATUS_BLOCKED, persisted.tasks[1].status)
            assertEquals("ev-hud-timeout", persisted.tasks[1].causeEventId)
            assertTrue("local logs should be preserved", persisted.recentLogs.any { it.contains("hud wait started") })
        }
}
