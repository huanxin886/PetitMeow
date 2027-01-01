package com.aliothmoon.maafw.di

import android.app.KeyguardManager
import com.aliothmoon.maafw.AppTaskCollapseHelper
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.MaaFwApp
import com.aliothmoon.maafw.capability.RedeemCodeStore
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.passwordPlaintexts
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.log.AppLogWriter
import com.aliothmoon.maafw.overlay.OverlayController
import com.aliothmoon.maafw.overlay.screensaver.PureBlackScreensaverManager
import com.aliothmoon.maafw.overlay.screensaver.ScreenSaverOverlayManager
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository
import com.aliothmoon.maafw.runner.AndroidDeviceHardwareProbe
import com.aliothmoon.maafw.runner.AppBlacklist
import com.aliothmoon.maafw.runner.AppBlacklistHook
import com.aliothmoon.maafw.runner.AppBlacklistPrecheck
import com.aliothmoon.maafw.runner.AutoSleepHook
import com.aliothmoon.maafw.runner.IdleProbeHook
import com.aliothmoon.maafw.runner.BackgroundModePrecheck
import com.aliothmoon.maafw.runner.BlackScreensaverHook
import com.aliothmoon.maafw.runner.CloseTargetAppHook
import com.aliothmoon.maafw.runner.CollapseAfterRunHook
import com.aliothmoon.maafw.runner.CompletionScreenshotHook
import com.aliothmoon.maafw.runner.CountdownHook
import com.aliothmoon.maafw.runner.DisplayHazardNoticeHook
import com.aliothmoon.maafw.runner.DisplayHazardPrecheck
import com.aliothmoon.maafw.runner.DisplayHazardProbe
import com.aliothmoon.maafw.runner.FocusContentResolver
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.GameFpsHook
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.RemoteGameFpsReader
import com.aliothmoon.maafw.telemetry.TelemetryController
import com.aliothmoon.maafw.telemetry.TelemetryHook
import com.aliothmoon.maafw.runner.ForegroundModePrecheck
import com.aliothmoon.maafw.runner.PrivilegedAccessPrecheck
import com.aliothmoon.maafw.runner.PrivilegedConnectHook
import com.aliothmoon.maafw.runner.QueuedIdleHandoff
import com.aliothmoon.maafw.runner.OverlayClearHook
import com.aliothmoon.maafw.runner.KeepAliveHook
import com.aliothmoon.maafw.runner.LocalAccessibilityRunnerPort
import com.aliothmoon.maafw.runner.MaaFrameworkRunnerPort
import com.aliothmoon.maafw.runner.NotificationHook
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.PreviewPort
import com.aliothmoon.maafw.runner.PrivilegedFocusContentResolver
import com.aliothmoon.maafw.runner.RemotePreviewPort
import com.aliothmoon.maafw.runner.RoutingRunnerPort
import com.aliothmoon.maafw.runner.RunDurationLimitHook
import com.aliothmoon.maafw.runner.RunKeepAlive
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunJournal
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunScreenSaver
import com.aliothmoon.maafw.runner.ScreenSaverShow
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.runner.ScreenPowerOffHook
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.ModelVariantScanner
import com.aliothmoon.maafw.runner.ScreenSaverHook
import com.aliothmoon.maafw.runner.SessionLogHook
import com.aliothmoon.maafw.runner.SqliteRunTelemetryHook
import com.aliothmoon.maafw.runner.SystemDisplayHazardProbe
import com.aliothmoon.maafw.schedule.UnlockGestureStore
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import com.aliothmoon.maafw.runner.WakeUnlockHook
import com.aliothmoon.maafw.runner.WatchdogNoticeHook
import com.aliothmoon.maafw.service.AccessibilityTextInputSink
import com.aliothmoon.maafw.service.ForegroundRunKeepAlive
import com.aliothmoon.maafw.service.RunWakeLock
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.util.LauncherApps
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.withContext
import org.koin.android.ext.koin.androidContext
import org.koin.core.qualifier.named
import org.koin.dsl.module

val runnerModule = module {
    single<DeviceConfigProbe> {
        AndroidDeviceHardwareProbe(
            context = androidContext(),
            permissionGateway = get(),
            appSettings = get(),
            piInstaller = get(),
            piInstallCoordinator = get(),
            projectRepository = get(),
        )
    }

    // StubRunnerPort 保留给测试与 Preview，不再进 DI
    single<RunnerPort> {
        val context = androidContext()
        val settings = get<AppSettingsManager>()
        val scope = get<CoroutineScope>(named<AppCoroutineScope>())
        val effectiveRunMode: () -> RunMode = {
            EffectiveRunModeResolver.resolve(
                requested = settings.runMode.value,
                backend = settings.startupBackend.value,
                foregroundAllowed = BuildConfig.MAFW_FOREGROUND_ALLOWED,
            )
        }
        val maxAllowedInferenceThreads = CpuTopologyProbe.detectBounds().maxAllowedThreads
        val inferenceThreadsProvider: () -> Int = {
            CpuTopologyProbe.clampConfiguredThreads(
                requested = settings.aiInferenceThreads.value,
                maxAllowed = maxAllowedInferenceThreads,
            )
        }
        val modelPrecisionsProvider: () -> Map<String, String> = {
            val piRoot = runCatching { get<PiInstaller>().installedDir() }.getOrNull()
            if (piRoot != null) {
                ModelVariantScanner.resolveEffectiveEnvMap(piRoot, settings.aiModelPrecisionsSnapshot())
            } else {
                emptyMap()
            }
        }
        val fishDetLutProvider = settings::fishDetLutConfigSnapshot
        val visionTelemetryCaptureProvider: () -> Boolean = {
            settings.telemetryEnabled.value && settings.telemetryAttachScreenshots.value
        }
        val privileged = MaaFrameworkRunnerPort(
            installer = get(),
            apkPath = context.applicationInfo.sourceDir,
            nativeLibraryDir = context.applicationInfo.nativeLibraryDir,
            runMode = effectiveRunMode,
            resolutionPreset = settings.resolutionPreset::value,
            virtualDisplayBackend = settings.virtualDisplayBackend::value,
            debugMode = settings.debugMode::value,
            saveOnError = settings.saveOnError::value,
            scope = scope,
            servicePort = get(),
            accessPort = get(),
            textInputSink = { get<AccessibilityTextInputSink>() },
            packageName = context.packageName,
            appUid = context.applicationInfo.uid,
            foregroundSafeInsets = { PetitAgentEnv.readForegroundSafeInsets(context) },
            foregroundDisplayDpi = { PetitAgentEnv.readForegroundDisplayDpi(context) },
            foregroundDisplayShortSide = { PetitAgentEnv.readForegroundDisplayShortSide(context) },
            backendProvider = settings.startupBackend::value,
            inferenceThreadsProvider = inferenceThreadsProvider,
            inferenceEpProvider = settings.aiInferenceEp::value,
            aiCpuAffinityProvider = settings.aiCpuAffinity::value,
            aiNcnnFp16Provider = settings.aiNcnnFp16::value,
            experimentalMobileModelsProvider = settings.experimentalMobileModels::value,
            modelPrecisionsProvider = modelPrecisionsProvider,
            fishDetLutProvider = fishDetLutProvider,
            visionTelemetryCaptureEnabled = visionTelemetryCaptureProvider,
            onDisplaySummaryCaptured = { summary -> get<RunJournal>().updateDisplaySummary(summary) },
        )
        val local = LocalAccessibilityRunnerPort(
            context = context,
            installer = get(),
            runMode = effectiveRunMode,
            debugMode = settings.debugMode::value,
            saveOnError = settings.saveOnError::value,
            inferenceThreadsProvider = inferenceThreadsProvider,
            inferenceEpProvider = settings.aiInferenceEp::value,
            aiCpuAffinityProvider = settings.aiCpuAffinity::value,
            aiNcnnFp16Provider = settings.aiNcnnFp16::value,
            experimentalMobileModelsProvider = settings.experimentalMobileModels::value,
            modelPrecisionsProvider = modelPrecisionsProvider,
            fishDetLutProvider = fishDetLutProvider,
            visionTelemetryCaptureEnabled = visionTelemetryCaptureProvider,
        )
        RoutingRunnerPort(
            privileged = privileged,
            accessibility = local,
            backendProvider = settings.startupBackend::value,
            scope = scope,
        )
    }

    single {
        AccessibilityTextInputSink(
            journal = get(),
            activeExecutionId = { get<RunnerPort>().state.value.activeExecution?.executionId },
        )
    }

    single<FocusContentResolver> {
        PrivilegedFocusContentResolver(
            source = get(),
            servicePort = get(),
        )
    }

    // notification 那一档要在 Activity 销毁后仍然响
    single {
        FocusDispatcher(
            projectRepository = get(),
            resolver = get(),
            runnerPort = get(),
            scope = get(named<AppCoroutineScope>()),
        )
    }

    single {
        val configurationStore = get<UserConfigurationStore>()
        TelemetryController(
            context = androidContext(),
            projectRepository = get(),
            settings = get(),
            runnerPort = get(),
            servicePort = get(),
            scope = get(named<AppCoroutineScope>()),
            secrets = {
                buildList {
                    addAll(configurationStore.data.first().passwordPlaintexts())
                    get<AppSettingsManager>().githubToken.value.takeIf(String::isNotBlank)?.let(::add)
                }
            },
            progressAggregator = get(),
            httpClient = get(),
            appLogDroppedProvider = { get<AppLogWriter>().droppedCount() },
        )
    }

    single { RunProgressAggregator(appSessionId = ServiceBootLogger.appSessionId) }

    single { RunSessionLogStore() }

    single {
        RunLogRecorder(
            focusDispatcher = get(),
            store = get(),
            renderText = get<LocalizedTextRenderer>()::render,
            includeDetails = get<AppSettingsManager>().debugMode::value,
            scope = get(named<AppCoroutineScope>()),
            progressAggregator = get(),
            structuredStore = get(),
            logVisibility = get<AppSettingsManager>().runLogVisibility,
        )
    }
    single<RunJournal> { get<RunLogRecorder>() }

    single {
        // 《星布谷地》手机版当前锁 30 FPS：保留预览实时帧率显示，静音低于 30/50 FPS 的运行日志告警，
        // 并将运行期实测帧率写入 LiveRunMetricsBus 供常规无 Agent FPS 样本的任务回落使用
        GameFpsWatcher(
            reader = RemoteGameFpsReader(get()),
            journal = get(),
            scope = get(named<AppCoroutineScope>()),
            warnLowFps = false,
            onRunFpsSample = { executionId, fps ->
                com.aliothmoon.maafw.runner.LiveRunMetricsBus.default.recordObservedFps(
                    fps = fps.toDouble(),
                    expectedRunId = executionId,
                )
            },
        )
    }

    single<PreviewPort> {
        val settings = get<AppSettingsManager>()
        RemotePreviewPort(
            scope = get(named<AppCoroutineScope>()),
            servicePort = get(),
            touchPreviewEnabled = settings.touchPreviewEnabled,
            onPreviewActiveChanged = get<GameFpsWatcher>()::setPreviewActive,
            livePreviewDisabled = settings.disableLivePreview,
        )
    }

    single { RunWakeLock(androidContext()) }

    single<RunKeepAlive> { ForegroundRunKeepAlive(androidContext(), get()) }

    single<RunScreenSaver> {
        val manager = get<ScreenSaverOverlayManager>()
        object : RunScreenSaver {
            override suspend fun show(): ScreenSaverShow = manager.show()
            override suspend fun hide() = manager.hide()
        }
    }

    single<DisplayHazardProbe> { SystemDisplayHazardProbe(androidContext(), get()) }

    single {
        val context = androidContext()
        val settings = get<AppSettingsManager>()
        val servicePort = get<PrivilegedServicePort>()
        val external = get<com.aliothmoon.maafw.notification.ExternalNotificationService>()
        com.aliothmoon.maafw.runner.DeviceShutdown(
            acquireWakeLock = { timeoutMs ->
                val wl = com.aliothmoon.maafw.schedule.ScheduleWakeLock.acquire(context, timeoutMs)
                ({ com.aliothmoon.maafw.schedule.ScheduleWakeLock.release(wl) })
            },
            runnerState = get<RunnerPort>().state,
            hasWaitersFlow = get<RunLauncher>().hasWaitersFlow,
            withShutdownGuard = { block -> get<RunLauncher>().withShutdownGuard(block) },
            awaitPendingNotifications = external::awaitPendingSends,
            requestRemoteShutdown = { canProceed ->
                servicePort.useService { service ->
                    if (canProceed() && settings.shutdownAfterTaskEnabled.value) {
                        com.aliothmoon.maafw.runner.DeviceShutdown.invokeRemoteShutdown(service)
                    } else {
                        null
                    }
                }
            },
            notice = get(),
            mode = {
                if (settings.shutdownAfterTaskEnabled.value) {
                    settings.shutdownOnTaskEnd.value
                } else {
                    com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF
                }
            },
            setMode = settings::setShutdownOnTaskEnd,
            scope = get(named<AppCoroutineScope>()),
            modeChanges = kotlinx.coroutines.flow.combine(
                settings.shutdownAfterTaskEnabled,
                settings.shutdownOnTaskEnd,
            ) { enabled, mode ->
                if (enabled) mode else com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF
            },
        )
    }

    single {
        val keyguardLocked = {
            androidContext().getSystemService(KeyguardManager::class.java)?.isKeyguardLocked == true
        }
        val blacklist = AppBlacklist(
            servicePort = get(),
            blacklist = get<AppSettingsManager>().scheduleAppBlacklist::value,
            keyguardLocked = keyguardLocked,
            appLabel = { LauncherApps.label(androidContext(), it) ?: it },
        )
        val queuedIdleHandoff = QueuedIdleHandoff()
        RunLauncher(
            projectRepository = get(),
            configurationStore = get(),
            runnerPort = get(),
            datasetCaptureEnabled = {
                val s = get<AppSettingsManager>()
                s.telemetryEnabled.value && s.telemetryAttachScreenshots.value
            },
            piRootProvider = { runCatching { get<PiInstaller>().installedDir() }.getOrNull() },
            queueResilience = {
                val s = get<AppSettingsManager>()
                com.aliothmoon.maafw.runner.QueueResilienceConfig(
                    continueOnFailure = s.continueOnTaskFailure.value,
                    maxConsecutiveFailures = s.maxConsecutiveTaskFailures.value,
                )
            },
            recoveryPolicy = {
                val s = get<AppSettingsManager>()
                com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig(
                    autoRelaunchEnabled = s.autoRelaunchOnInputFailure.value,
                    autoRelaunchMaxAttempts = s.autoRelaunchMaxAttempts.value,
                    skipStartAppWhenInWorld = s.skipStartAppWhenInWorld.value,
                    autoRelaunchOnUnexpectedTaskFailure = s.autoRelaunchOnUnexpectedTaskFailure.value,
                    autoRelaunchResetAttemptsOnRecovery = s.autoRelaunchResetAttemptsOnRecovery.value,
                )
            },
            prechecks = listOf(
                PrivilegedAccessPrecheck(get(), get()),
                AppBlacklistPrecheck(blacklist, get()),
                ForegroundModePrecheck,
                BackgroundModePrecheck(),
                DisplayHazardPrecheck(get()),
            ),
            hooks = listOf(
                // 调用时才取：DeviceShutdown 依赖 RunLauncher.hasWaitersFlow，构造期取会成环
                com.aliothmoon.maafw.runner.DeviceShutdownHook { get<com.aliothmoon.maafw.runner.DeviceShutdown>() },
                CollapseAfterRunHook(
                    servicePort = get(),
                    // 调用时才取：此刻 RunLauncher 还在构造
                    runQueued = { get<RunLauncher>().hasWaiters },
                    willShutdown = { reason, stoppedAtLimit, mode ->
                        get<com.aliothmoon.maafw.runner.DeviceShutdown>().armedFor(reason, stoppedAtLimit, mode)
                    },
                    closeUi = {
                        withContext(Dispatchers.Main) {
                            // 仅退回后台绝不调 finishAndRemoveTask()，避免触发 onTaskRemoved() 误杀进程与虚拟屏
                            AppTaskCollapseHelper.moveAppTaskToBack()
                        }
                    },
                ),
                SessionLogHook(
                    journal = get(),
                    captureDisplaySummary = { executionId ->
                        val service = get<PrivilegedServicePort>().serviceOrNull()
                        if (service == null) {
                            null
                        } else {
                            val infoJson = runCatching { service.getVirtualDisplayInfo() }.getOrNull()
                            val diagJson = runCatching { service.getDisplayDiagnosticsJson(executionId, null) }.getOrNull()
                            val tier = runCatching { service.virtualDisplayFlagTier }.getOrNull()
                            com.aliothmoon.maafw.runner.parseDisplaySnapshotSummary(
                                virtualDisplayInfoJson = infoJson,
                                diagnosticsJson = diagJson,
                                fallbackFlagTier = tier,
                            )
                        }
                    },
                ),
                SqliteRunTelemetryHook(
                    logStore = get(),
                    scope = get(named<AppCoroutineScope>()),
                    ackTimeoutMs = SqliteRunTelemetryHook.DEFAULT_ACK_TIMEOUT_MS,
                    runnerPort = get(),
                ),
                TelemetryHook { get() },
                NotificationHook(
                    center = get(),
                    runnerPort = get(),
                    scope = get(named<AppCoroutineScope>()),
                ),
                PrivilegedConnectHook(
                    servicePort = get(),
                    isLocalBackend = { get<AppSettingsManager>().startupBackend.value == RemoteBackend.ACCESSIBILITY },
                ),
                IdleProbeHook(get(), keyguardLocked, queuedIdleHandoff),
                AutoSleepHook(
                    servicePort = get(),
                    runQueued = { get<RunLauncher>().hasWaiters },
                    idleHandoff = queuedIdleHandoff,
                ),
                AppBlacklistHook(blacklist, afterCountdown = false),
                WakeUnlockHook(
                    servicePort = get(),
                    settings = get<AppSettingsManager>(),
                    gestures = get<UnlockGestureStore>(),
                    keyguardLocked = keyguardLocked,
                    deviceSecure = {
                        androidContext().getSystemService(KeyguardManager::class.java)?.isDeviceSecure == true
                    },
                ),
                BlackScreensaverHook(
                    settings = get<AppSettingsManager>(),
                    screenSaver = object : RunScreenSaver {
                        private val manager get() = get<PureBlackScreensaverManager>()
                        override suspend fun show(): ScreenSaverShow = manager.show()
                        override suspend fun hide() = manager.hide()
                    },
                ),
                ScreenSaverHook(get<AppSettingsManager>(), get()),
                CloseTargetAppHook(get(), get<AppSettingsManager>()),
                CompletionScreenshotHook(get(), get()),
                CountdownHook,
                AppBlacklistHook(blacklist, afterCountdown = true),
                // 调用时才取：OverlayController 经 SessionViewModel 依赖 RunLauncher，构造期取会成环
                OverlayClearHook { get<OverlayController>().awaitPanelCleared() },
                KeepAliveHook(get()),
                ScreenPowerOffHook(
                    servicePort = get(),
                    runQueued = { get<RunLauncher>().hasWaiters },
                    idleHandoff = queuedIdleHandoff,
                    settings = get<AppSettingsManager>(),
                ),
                GameFpsHook(get()),
                DisplayHazardNoticeHook(
                    probe = get(),
                    journal = get(),
                    virtualDisplayStatus = {
                        val service = get<PrivilegedServicePort>().serviceOrNull()
                            ?: return@DisplayHazardNoticeHook null
                        withContext(MaaDispatchers.IO) {
                            val raw = runCatching { service.virtualDisplayStatusJson }.getOrNull()
                            VirtualDisplayStatus.fromWireJson(raw)
                                ?: runCatching { VirtualDisplayStatus(flagTier = service.virtualDisplayFlagTier) }
                                    .getOrNull()
                        }
                    },
                ),
                WatchdogNoticeHook(
                    watchdogState = get<PermissionGateway>().watchdogState,
                    servicePort = get(),
                    journal = get(),
                    scope = get(named<AppCoroutineScope>()),
                    exitRecorder = get(),
                    notifications = get(),
                ),
                com.aliothmoon.maafw.runner.ScheduleStopDeadlineHook(
                    runnerPort = get(),
                    scope = get(named<AppCoroutineScope>()),
                ),
                RunDurationLimitHook(
                    settings = get<AppSettingsManager>(),
                    runnerPort = get(),
                    scope = get(named<AppCoroutineScope>()),
                ),
                com.aliothmoon.maafw.runner.AutoOpsGuardHook(
                    settings = get<AppSettingsManager>(),
                    runnerPort = get(),
                    logStore = get(),
                    notifications = get(),
                    thermalReader = com.aliothmoon.maafw.runner.AndroidBatteryThermalReader(androidContext()),
                    scope = get(named<AppCoroutineScope>()),
                ),
            ),
            runMode = {
                val settings = get<AppSettingsManager>()
                EffectiveRunModeResolver.resolve(
                    requested = settings.runMode.value,
                    backend = settings.startupBackend.value,
                    foregroundAllowed = BuildConfig.MAFW_FOREGROUND_ALLOWED,
                )
            },
            scope = get(named<AppCoroutineScope>()),
            journal = get(),
            renderText = get<LocalizedTextRenderer>()::render,
            // 懒读取 RedeemCodeStore（并在 IO 调度器读盘），避免与 capabilityModule（依赖 RunLauncher）构造期成环
            extraRedeemCodes = {
                withContext(MaaDispatchers.IO) {
                    getOrNull<RedeemCodeStore>()?.rawCustomCsv().orEmpty()
                }
            },
            // 按需注入在线/缓存兑换码、UTC+8 过期过滤与当前哈希账号已兑跳过表；仅在显式开启自动同步开关时才联网
            redeemCodeInjection = {
                withContext(MaaDispatchers.IO) {
                    val settings = get<AppSettingsManager>()
                    val extraCustom = getOrNull<RedeemCodeStore>()?.rawCustomCsv().orEmpty()
                    getOrNull<RedeemCodeSyncRepository>()?.resolveInjectionForRun(
                        allowNetworkSync = settings.redeemAutoSyncBeforeRun.value,
                        extraCustomCsv = extraCustom,
                        selectedAccountHash = settings.redeemSelectedAccountHash.value,
                    )
                }
            },
            // 按需读取当前账号做菜背包策略（IO 线程兜底首次加载），自动注入 PetitAutoCooking 的螃蟹护栏、保留规则与食材组
            cookingBackpackState = {
                withContext(MaaDispatchers.IO) {
                    (androidContext().applicationContext as? MaaFwApp)
                        ?.getOrCreateCookingBackpackStore()
                        ?.state
                        ?.value
                }
            },
        )
    }
}
