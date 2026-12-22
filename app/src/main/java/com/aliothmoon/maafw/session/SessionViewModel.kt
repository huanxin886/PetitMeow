package com.aliothmoon.maafw.session

import androidx.lifecycle.ViewModel
import com.aliothmoon.maafw.runner.RunLogVisibility
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.passwordFields
import com.aliothmoon.maafw.config.withPasswordFieldsMarked
import com.aliothmoon.maafw.config.withSecretFields
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.EffectiveRunModeResolver
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.requiresExperimentalGuardrail
import com.aliothmoon.maafw.domain.duplicateTask
import com.aliothmoon.maafw.domain.renameTask
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.domain.duplicate
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.privileged.AuthAndPiErrorCodes
import com.aliothmoon.maafw.privileged.DISPLAY_CALL_TIMEOUT_MS
import com.aliothmoon.maafw.privileged.DisplaySizeGateway
import com.aliothmoon.maafw.privileged.DisplaySizeResult
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.RemoteAccessFailure
import com.aliothmoon.maafw.privileged.remoteAccessMessage
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.privileged.ServiceBindResult
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.privileged.ShizukuReadiness
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.SystemPermissionState
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.privileged.ShizukuReadinessStage
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.ResolvedWelcome
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.runner.DisplayResolutionConfigState
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.DisplayResolutionResolver
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.domain.ResolvedProjectSession
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.FocusChannel
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.FocusMessage
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import com.aliothmoon.maafw.settings.PreviewSmoothnessMode
import com.aliothmoon.maafw.settings.PreviewStatusSnapshot
import com.aliothmoon.maafw.runner.GameFpsSourceKind
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.PreviewPort
import com.aliothmoon.maafw.runner.PreviewTouchMarker
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.RunLaunchResult
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.ConfirmToken
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.runner.focusPlainText
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.i18n.uiTextFormatted
import com.aliothmoon.maafw.i18n.uiTextFromProject
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.ui.i18n.diagnosticsSummaryUiText
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.telemetry.TelemetryPolicy
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.i18n.AppLocales
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.flatMapLatest
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.ExperimentalCoroutinesApi
import timber.log.Timber
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.time.Duration.Companion.seconds
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/** app 设置的一次快照；combine 的元数上限是 5，几项设置得先并成一个 */
private data class SettingsSnapshot(
    val runMode: RunMode,
    val overlayControlMode: OverlayControlMode,
    val screenSaverEnabled: Boolean,
    val resolutionPreset: ResolutionPreset,
    val debugMode: Boolean,
    val runLogVisibility: RunLogVisibility = RunLogVisibility(),
    val saveOnError: Boolean = true,
    val themeStyle: ThemeStyle = ThemeStyle.DEFAULT,
    val quick: QuickSnapshot = QuickSnapshot(),
)


/** 快捷面板「自动设置」那两项；同样只为压元数 */
private data class QuickSnapshot(
    val closeAppAfterTask: Boolean = false,
    val touchPreviewEnabled: Boolean = true,
    val telemetryEnabled: Boolean = false,
    val telemetryAttachScreenshots: Boolean = false,
)

/** 提权相关几条流的一次快照；只为把外层 combine 的元数压回 4 以内 */
private data class PrivilegedSnapshot(
    val access: RemoteAccessState,
    val granting: Boolean,
    val readiness: ShizukuReadiness,
    val serviceState: PrivilegedServiceState,
    val systemPermissions: SystemPermissionState,
)

class SessionViewModel(
    private val projectRepository: ProjectRepository,
    private val configurationStore: UserConfigurationStore,
    private val runnerPort: RunnerPort,
    private val runLauncher: RunLauncher,
    private val previewPort: PreviewPort,
    private val permissionGateway: PermissionGateway,
    /** 只为「立刻关掉目标应用」这一个动作 */
    private val servicePort: PrivilegedServicePort,
    /** 主屏分辨率的改与撤；前台模式的前置条件都由它判 */
    private val displaySize: DisplaySizeGateway,
    private val appSettings: AppSettingsGateway,
    /** 已补完的 focus 模板；补完在进程级做，见 [FocusDispatcher] */
    private val focusDispatcher: FocusDispatcher,
    /** 运行日志的产地；VM 只转发它的流并转达「清空」 */
    private val recorder: RunLogRecorder,
    /** 后台运行期的实时 FPS；单独转发，不并入聚合 UI 状态 */
    private val gameFpsWatcher: GameFpsWatcher,
    private val piInstall: PiInstallCoordinator,
    /** URL 形态的 welcome 要先拉正文才知道看没看过 */
    private val welcomeResolver: WelcomeResolver,
    /** 启动前本机配置四档探测；单测未显式传入时默认高配放行 */
    private val deviceConfigProbe: DeviceConfigProbe = DeviceConfigProbe.OPTIMAL_DEFAULT,
) : ViewModel() {

    /**
     * 首页「请求权限」在 Shizuku 没装 / 没起时置位：照样弹引导，点过「跳过检查」也弹（照上游 359f49f8）。
     * 置位期间引导跟着不看跳过的那份就绪状态走，用户去启动了 Shizuku 回来，弹窗自己往下一步走
     */
    private val shizukuGuideForced = MutableStateFlow(false)

    @OptIn(ExperimentalCoroutinesApi::class)
    private val shownReadiness: Flow<ShizukuReadiness> = shizukuGuideForced.flatMapLatest { forced ->
        if (forced) permissionGateway.readinessIgnoringSkip else permissionGateway.readiness
    }

    private val privilegedState: Flow<PrivilegedSnapshot> = combine(
        permissionGateway.state,
        permissionGateway.isGranting,
        shownReadiness,
        permissionGateway.serviceState,
        permissionGateway.systemPermissions,
    ) { access, granting, readiness, service, system ->
        PrivilegedSnapshot(access, granting, readiness, service, system)
    }

    private val settingsState: Flow<SettingsSnapshot> = combine(
        appSettings.runMode,
        appSettings.overlayControlMode,
        appSettings.screenSaverEnabled,
        appSettings.resolutionPreset,
        appSettings.debugMode,
    ) { runMode, overlayMode, screenSaver, resolution, debug ->
        SettingsSnapshot(runMode, overlayMode, screenSaver, resolution, debug)
    }.combine(appSettings.themeStyle) { snapshot, style ->
        snapshot.copy(themeStyle = style)
    }.combine(appSettings.runLogVisibility) { snapshot, levels ->
        snapshot.copy(runLogVisibility = levels)
    }.combine(appSettings.saveOnError) { snapshot, save ->
        snapshot.copy(saveOnError = save)
    }.combine(
            combine(
                appSettings.closeAppAfterTask,
                appSettings.touchPreviewEnabled,
                appSettings.telemetryEnabled,
                appSettings.telemetryAttachScreenshots,
                ::QuickSnapshot,
            ),
        ) { snapshot, quick -> snapshot.copy(quick = quick) }

    /** 当前 PI 的公告正文与指纹；未就绪、在拉取或拉取失败时为 null */
    private val resolvedWelcome = MutableStateFlow<ResolvedWelcome?>(null)

    private val welcomePrompt: Flow<List<String>> =
        combine(resolvedWelcome, configurationStore.data) { welcome, config ->
            welcome?.bodies?.takeIf { welcome.fingerprint != config.welcomeFingerprint }.orEmpty()
        }.distinctUntilChanged()

    /** 失效的 resource 选择写回 null 后 Resolver 不再报，这条提示只留在本进程里，重开即丢 */
    private val staleResourceNotice = MutableStateFlow<Diagnostic?>(null)

    /** 关后台开关检测到虚拟屏游戏存活时的二选一确认框状态 */
    private val pendingForegroundSwitchDialog = MutableStateFlow<ForegroundSwitchDialogState?>(null)

    /** 无障碍一键前台起跑缺录屏授权时的续跑请求状态 */
    private val pendingScreenCaptureStart = MutableStateFlow<PendingScreenCaptureStart?>(null)
    private val screenCaptureRequestSeq = AtomicLong(0L)

    /** 启动任务前检测到 UNUSABLE / MAY_HAVE_ISSUES 时的拦截提示态 */
    private val pendingDeviceConfigWarning = MutableStateFlow<DeviceConfigWarningUiState?>(null)
    /** 当前会话内已确认过风险的实验性任务名集合（主界面与悬浮窗共享） */
    private val acknowledgedExperimentalTasks = MutableStateFlow<Set<String>>(emptySet())

    val uiState: StateFlow<SessionUiState> = combine(
        projectRepository.state,
        configurationStore.data,
        runnerPort.state,
        privilegedState,
        settingsState,
    ) { project, config, runner, privileged, settings ->
        buildUiState(project, config, runner, privileged, settings)
    }.flowOn(MaaDispatchers.Default) // resolve 属重计算，不占用主线程
        .combine(permissionGateway.watchdogState) { base, wd -> base.copy(watchdogState = wd) }
        .combine(piInstall.state) { base, install -> base.copy(piInstallState = install) }
        .combine(welcomePrompt) { base, welcome -> base.copy(welcomePrompt = welcome) }
        .combine(staleResourceNotice) { base, notice ->
            // 写回落定前 Resolver 自己还在报同一条，不去重会闪出两行
            if (notice == null || base.projectState !is ProjectState.Ready || notice in base.sessionDiagnostics) {
                base
            } else {
                base.copy(sessionDiagnostics = listOf(notice) + base.sessionDiagnostics)
            }
        }
        .combine(pendingForegroundSwitchDialog) { base, dialog ->
            base.copy(pendingForegroundSwitchDialog = dialog)
        }
        .combine(pendingScreenCaptureStart) { base, capture ->
            base.copy(pendingScreenCaptureStart = capture)
        }
        .combine(pendingDeviceConfigWarning) { base, warning ->
            base.copy(pendingDeviceConfigWarning = warning)
        }
        .combine(appSettings.customThemeConfig) { base, customTheme ->
            base.copy(customThemeConfig = customTheme)
        }
        .combine(appSettings.experimentalTasksEnabled) { base, expTasks ->
            base.copy(experimentalTasksEnabled = expTasks)
        }
        .combine(acknowledgedExperimentalTasks) { base, acked ->
            base.copy(acknowledgedExperimentalTasks = acked)
        }
        .combine(previewPort.coordinateSource) { base, coordSource ->
            // 08-D: 后台模式将预览尺寸与 displayGeneration 原子绑定到同一坐标源，前台模式统一清空
            if (base.runMode == RunMode.BACKGROUND && base.projectState is ProjectState.Ready) {
                base.copy(
                    previewResolution = coordSource.resolution ?: base.previewResolution,
                    previewDisplayGeneration = coordSource.displayGeneration,
                )
            } else {
                base.copy(
                    previewResolution = null,
                    previewDisplayGeneration = -1L,
                )
            }
        }
        .stateIn(
            scope = viewModelScope,
            started = SharingStarted.Eagerly,
            initialValue = SessionUiState(),
        )

    /**
     * 预览上的触点，单独一条流不进 SessionUiState：
     * 一次滑动能连发几十个触点，混进聚合态会让整棵树按触摸频率重组
     */
    val previewMarkers: StateFlow<List<PreviewTouchMarker>> = previewPort.markers

    /** 预览面按它重建，见 [PreviewPort.surfaceEpoch] */
    val previewSurfaceEpoch: StateFlow<Int> = previewPort.surfaceEpoch

    /** FPS 每秒更新，独立成流避免整棵 UI 树跟着重组 */
    val gameFps: StateFlow<Float?> = gameFpsWatcher.fps

    /** FPS 真实采样源（SurfaceFlinger TaskFps vs AImageReader FrameCount），独立成流避免整棵 UI 树重组 */
    val gameFpsSource: StateFlow<GameFpsSourceKind> = gameFpsWatcher.fpsSource

    /** 纯手操预览期持续检测到低帧（<=18 FPS）时的轻量引导态，绝不自动切屏 */
    val manualLowFpsHint: StateFlow<Boolean> = gameFpsWatcher.manualLowFpsHint

    /** 内置预览稳帧/补帧用户模式（默认严格 OFF） */
    val previewSmoothnessMode: StateFlow<PreviewSmoothnessMode> = appSettings.previewSmoothnessMode

    private val _previewPipOrHidden = MutableStateFlow(false)
    private val _previewStatus = MutableStateFlow<PreviewStatusSnapshot?>(null)

    /** 原生预览管线实时状态快照（仅开启稳帧/补帧时按需轮询；OFF 时保持 null，零开销） */
    val previewStatus: StateFlow<PreviewStatusSnapshot?> = _previewStatus.asStateFlow()

    fun updatePreviewDisplayRefreshRateHz(refreshHz: Float) {
        if (refreshHz.isFinite() && refreshHz > 0f) {
            previewPort.setPreviewDisplayRefreshRateHz(refreshHz)
        }
    }

    fun updatePreviewPipOrHidden(pipOrHidden: Boolean) {
        _previewPipOrHidden.value = pipOrHidden
    }

    /** 手动全屏预览向虚拟屏注入文本；自动化运行中拒绝，结果由 UI 提示 */
    suspend fun sendPreviewText(text: String): Boolean {
        if (text.isEmpty()) return true
        if (uiState.value.runner.phase.isBusy) return false
        return previewPort.inputText(text)
    }

    /** 08-D: 主动重同步后台虚拟屏坐标源（实测尺寸 + displayGeneration） */
    fun resyncPreviewCoordinateSource() {
        viewModelScope.launch {
            previewPort.resyncCoordinateSource()
        }
    }

    /**
     * 运行日志，同样单独一条流：一次长跑上千条，混进聚合态会让整棵树按日志频率重组
     *
     * 合成与落盘都在进程级的 [RunLogRecorder] 里，这里只是转发——挂在 VM 上时切语言
     * Activity 一重建日志就没了，定时触发更是压根没有 VM
     */
    val runLog: StateFlow<RunLogSnapshot> = recorder.runLog

    private val _effects = MutableSharedFlow<SessionEffect>(
        extraBufferCapacity = 64,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val effects: SharedFlow<SessionEffect> = _effects.asSharedFlow()

    private val _pendingConfirm = MutableStateFlow<SessionEffect.ConfirmStart?>(null)
    val pendingConfirm: StateFlow<SessionEffect.ConfirmStart?> = _pendingConfirm.asStateFlow()

    private fun emitEffect(effect: SessionEffect) {
        // 确认请求走状态而不是一次性 effect：转屏/重组空窗期没有订阅者时
        // tryEmit 会直接丢弃，用户点了开始就永远等不到确认框
        if (effect is SessionEffect.ConfirmStart) {
            _pendingConfirm.value = effect
            return
        }
        _effects.tryEmit(effect)
    }

    /** UI 关闭确认框后调用，避免重组时重新弹 */
    fun consumeConfirm() {
        _pendingConfirm.value = null
    }

    // Intent 串行消费，保证配置写入不交错
    private val intents = Channel<SessionIntent>(Channel.UNLIMITED)

    // 手操触摸独立通道：剥离 intents 串行队列并按 contact 合并积压 MOVE，绝不丢或乱序 DOWN/UP
    private val previewTouchDispatcher = PreviewTouchDispatcher(
        scope = viewModelScope,
        previewPort = previewPort,
    )

    private var reinstallJob: Job? = null
    private var closeTargetJob: Job? = null
    private var migrateJob: Job? = null
    private var startJob: Job? = null

    /** 运行中到的语言切换；这一轮结束时补重载，否则 PI 文案停在旧语言直到进程重启 */
    private val localeReloadPending = AtomicBoolean(false)

    init {
        viewModelScope.launch {
            runnerPort.state.map { it.phase.isBusy }.distinctUntilChanged().collect { busy ->
                if (!busy && localeReloadPending.compareAndSet(true, false)) projectRepository.reload()
            }
        }
        // 08-D: 特权服务连上、分辨率档位切换或看门狗/运行态变化时，原子重同步后台预览坐标源
        viewModelScope.launch {
            combine(
                permissionGateway.serviceState,
                appSettings.resolutionPreset,
                permissionGateway.watchdogState,
                runnerPort.state.map { it.phase }.distinctUntilChanged(),
            ) { serviceState, preset, watchdog, phase ->
                listOf(serviceState, preset.id, watchdog, phase)
            }.distinctUntilChanged().collect {
                if (permissionGateway.serviceState.value == PrivilegedServiceState.Connected) {
                    previewPort.resyncCoordinateSource()
                }
            }
        }
        // 08-D/08-G: 虚拟屏 displayGeneration 变更时立即清空排队中的旧代次手操触点
        viewModelScope.launch {
            var lastGeneration = -1L
            previewPort.coordinateSource.map { it.displayGeneration }.distinctUntilChanged().collect { currentGen ->
                if (lastGeneration >= 0L && currentGen != lastGeneration) {
                    previewTouchDispatcher.clearActiveContacts()
                }
                lastGeneration = currentGen
            }
        }
        // 解包在前、加载在后；解包没成不要 reload，半包会被当成已解包
        viewModelScope.launch {
            if (piInstall.ensureInstalled()) projectRepository.ensureLoaded()
        }
        // NET-03: 当前已加载资源包未配置受信任 DSN 时，真实撤回 DataStore 历史同意（不再只做 UI 遮蔽），
        // 避免后续切回有 DSN 的资源包时未重新确认即静默复燃
        viewModelScope.launch {
            combine(
                projectRepository.state,
                appSettings.loaded,
                appSettings.telemetryEnabled,
                appSettings.telemetryAttachScreenshots,
            ) { project, loaded, enabled, attach ->
                loaded &&
                    project is ProjectState.Ready &&
                    !TelemetryPolicy.isDeclared(project.definition.telemetry) &&
                    (enabled || attach)
            }.distinctUntilChanged().collect { shouldRevoke ->
                if (shouldRevoke) {
                    appSettings.setTelemetryEnabled(false)
                }
            }
        }
        viewModelScope.launch {
            for (intent in intents) {
                // 单个 intent 失败（写盘 IOException、解析异常）不能终止消费循环：
                // 循环一死，之后所有界面操作都静默无效，直到 Activity 重建
                try {
                    handle(intent)
                } catch (cancellation: CancellationException) {
                    throw cancellation
                } catch (t: Throwable) {
                    Timber.e(t, "session intent failed: %s", intent)
                }
            }
        }
        viewModelScope.launch {
            focusDispatcher.resolved.collect { focus -> dispatchFocus(focus) }
        }
        // P4: 同步 App 全局危险性设置（预览稳帧/补帧）到特权端；非特权后端强制归零 OFF
        viewModelScope.launch {
            combine(
                appSettings.previewSmoothnessMode,
                permissionGateway.state.map { it.configuredBackend.isPrivileged }.distinctUntilChanged(),
            ) { mode, privileged ->
                if (privileged) mode else PreviewSmoothnessMode.OFF
            }.distinctUntilChanged().collect { effectiveRequested ->
                previewPort.setPreviewSmoothnessMode(effectiveRequested.nativeMode)
                if (effectiveRequested == PreviewSmoothnessMode.OFF) {
                    _previewStatus.value = null
                }
            }
        }
        // P4: 同步温控（42°C 降级 / 45°C 强制回退 OFF）与 PiP/隐藏守卫到特权端
        viewModelScope.launch {
            combine(
                LiveThermalStatusBus.state,
                _previewPipOrHidden,
            ) { thermal, pipOrHidden ->
                val throttle = thermal.tier == ThermalTier.THROTTLE ||
                    thermal.tier == ThermalTier.CRITICAL_PAUSE
                val critical = thermal.tier == ThermalTier.CRITICAL_PAUSE
                Triple(throttle, critical, pipOrHidden)
            }.distinctUntilChanged().collect { (throttle, critical, pipOrHidden) ->
                previewPort.setPreviewGuardState(
                    thermalThrottle = throttle,
                    thermalCritical = critical,
                    pipOrHidden = pipOrHidden,
                    staleGuardBlocked = false,
                )
            }
        }
        // 仅在启用稳帧/补帧且特权后端就绪时每秒拉取一次原生状态，供双态 FPS 角标如实显示
        viewModelScope.launch {
            combine(
                appSettings.previewSmoothnessMode,
                permissionGateway.state.map { it.configuredBackend.isPrivileged }.distinctUntilChanged(),
            ) { mode, privileged -> privileged && mode != PreviewSmoothnessMode.OFF }
                .distinctUntilChanged()
                .collectLatest { shouldPoll ->
                    if (!shouldPoll) {
                        _previewStatus.value = null
                        return@collectLatest
                    }
                    while (true) {
                        _previewStatus.value = PreviewStatusSnapshot.parseOrNull(
                            previewPort.getPreviewStatusJson(),
                        )
                        kotlinx.coroutines.delay(1_000L)
                    }
                }
        }
        viewModelScope.launch {
            projectRepository.state
                .map { project ->
                    (project as? ProjectState.Ready)?.definition?.let { it.metadata to it.version }
                }
                .distinctUntilChanged()
                .collectLatest { current ->
                    resolvedWelcome.value = null
                    resolvedWelcome.value = current?.let { (metadata, version) ->
                        welcomeResolver.resolve(metadata, version)
                    }
                }
        }
        viewModelScope.launch {
            combine(projectRepository.state, configurationStore.data) { p, c -> p to c }
                .collect { (project, config) ->
                    if (project !is ProjectState.Ready) return@collect
                    val definition = project.definition
                    val staleResource = ConfigurationResolver.staleResourceSelection(definition, config)
                    if (!config.initialized) {
                        configurationStore.update { current ->
                            if (current.initialized) current
                            else ConfigurationResolver.initialize(definition, current)
                        }
                    } else if (staleResource != null) {
                        // PI 更新后 resource 改名或下架：存的名字清成 null（跟随第一个），提示只留本进程
                        Timber.w("stored resource %s is no longer declared, cleared", config.activeResourceName)
                        staleResourceNotice.value = staleResource
                        configurationStore.update { current ->
                            if (ConfigurationResolver.staleResourceSelection(definition, current) == null) current
                            else current.copy(activeResourceName = null)
                        }
                    } else {
                        val cleaned = ConfigurationResolver
                            .pruneObsoleteEntries(definition, config)
                            .withPasswordFieldsMarked(definition)
                        if (cleaned != config) {
                            // PI 更新或切包后自动清理废弃选项键与失效 case，并补齐 password 标记后幂等写回
                            configurationStore.update { current ->
                                val next = ConfigurationResolver
                                    .pruneObsoleteEntries(definition, current)
                                    .withPasswordFieldsMarked(definition)
                                if (next == current) current else next
                            }
                        }
                    }
                }
        }
    }

    fun onIntent(intent: SessionIntent) {
        if (intent is SessionIntent.PreviewTouch) {
            previewTouchDispatcher.enqueue(intent)
            return
        }
        intents.trySend(intent)
    }

    /**
     * Toast 那一档
     *
     * Log 档归 [RunLogRecorder]，Notification 档归前台服务——后者在 app 退到后台时也得响，
     * 拿不到 VM。三档各收各的，同一条 focus 因此可能同时走三条路，这是协议本来的语义
     */
    private fun dispatchFocus(focus: FocusMessage) {
        if (FocusChannel.Toast !in focus.channels) return
        // snackbar 是纯文本面；只有一张图的模板剥完记号什么都不剩，不弹空条
        val text = focusPlainText(focus.content).ifEmpty { return }
        emitEffect(SessionEffect.ShowMessage(uiTextFromProject(text)))
    }

    /** 写入口当场补 password 标记：等加载时的迁移去补的话，这一笔会先以明文落一次盘 */
    private fun OptionValue.secured(optionName: String): OptionValue {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition ?: return this
        return withSecretFields(definition.passwordFields()[optionName])
    }

    /** Android 上跑不了的任务不让加、不让勾；UI 已锁住，这里兜住所有入口 */
    private fun isTaskSupported(taskName: String): Boolean {
        val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition ?: return true
        val task = definition.task(taskName) ?: return true
        return ConfigurationResolver.isControllerSupported(definition, task)
    }

    // resolve 只依赖 (project, config)；runner tick 触发 combine 时复用缓存
    private var resolveCacheKey: Pair<ProjectState, UserConfiguration>? = null
    private var resolveCacheValue: ResolvedProjectSession? = null

    private fun resolveCached(project: ProjectState.Ready, config: UserConfiguration): ResolvedProjectSession {
        val cached = resolveCacheValue
        val key = resolveCacheKey
        if (cached != null && key != null && key.first === project && key.second === config) return cached
        return ConfigurationResolver.resolve(project.definition, config).also {
            resolveCacheKey = project to config
            resolveCacheValue = it
        }
    }

    private fun effectiveRunMode(
        requested: RunMode = appSettings.runMode.value,
        backend: RemoteBackend = permissionGateway.state.value.configuredBackend,
    ): RunMode = EffectiveRunModeResolver.resolve(
        requested = requested,
        backend = backend,
        foregroundAllowed = BuildConfig.MAFW_FOREGROUND_ALLOWED,
    )

    private fun buildUiState(
        project: ProjectState,
        config: UserConfiguration,
        runner: RunnerState,
        privileged: PrivilegedSnapshot,
        settings: SettingsSnapshot,
    ): SessionUiState {
        val runMode = effectiveRunMode(settings.runMode, privileged.access.configuredBackend)
        val base = SessionUiState(
            projectState = project,
            runner = runner,
            themeMode = config.themeMode,
            debugMode = settings.debugMode,
            runLogVisibility = settings.runLogVisibility,
            saveOnError = settings.saveOnError,
            themeStyle = settings.themeStyle,
            runMode = runMode,
            overlayControlMode = settings.overlayControlMode,
            screenSaverEnabled = settings.screenSaverEnabled,
            closeAppAfterTask = settings.quick.closeAppAfterTask,
            touchPreviewEnabled = settings.quick.touchPreviewEnabled,
            telemetryEnabled = false,
            telemetryAttachScreenshots = false,
            resolutionPreset = settings.resolutionPreset,
            remoteAccess = privileged.access,
            remoteAccessGranting = privileged.granting,
            shizukuReadiness = privileged.readiness,
            privilegedService = privileged.serviceState,
            systemPermissions = privileged.systemPermissions,
        )
        if (project !is ProjectState.Ready) return base
        val session = resolveCached(project, config)
        val metadata = project.definition.metadata
        val telemetryDeclared = TelemetryPolicy.isDeclared(project.definition.telemetry)
        val touchBackendTag = when (privileged.access.configuredBackend) {
            RemoteBackend.ACCESSIBILITY -> "accessibility"
            RemoteBackend.ROOT -> "root"
            RemoteBackend.SHIZUKU -> "shizuku"
        }
        val patrolSummaries = when (val built = RunPlanBuilder.build(project.definition, config)) {
            is RunPlanResult.Success -> RunPlanBuilder.summarizePatrolRun(
                plan = built.plan,
                touchBackendOverride = touchBackendTag,
            )
            else -> emptyList()
        }
        return base.copy(
            projectMetadata = metadata,
            telemetryDeclared = telemetryDeclared,
            // NET-03: 未配置受信任 DSN 时已同步撤回 DataStore 历史同意，此处再按声明态兜底门控
            telemetryEnabled = telemetryDeclared && settings.quick.telemetryEnabled,
            telemetryAttachScreenshots = telemetryDeclared &&
                settings.quick.telemetryEnabled &&
                settings.quick.telemetryAttachScreenshots,
            configurationList = session.configurationList,
            activeConfiguration = session.activeConfiguration,
            taskCatalog = session.taskCatalog,
            globalOptions = session.globalOptions,
            settingSections = session.settingSections,
            resourceOptions = session.resourceOptions,
            controllerOptions = session.controllerOptions,
            templates = session.templates,
            environment = session.environment,
            sessionDiagnostics = session.diagnostics,
            patrolRunSummaries = patrolSummaries,
            // 前台模式无后台虚拟屏画面，置 null 避免误挂载虚拟屏 SurfaceView 与纯预览 FPS 轮询
            previewResolution = if (runMode == RunMode.BACKGROUND) settings.resolutionPreset.resolution else null,
        )
    }

    private suspend fun handle(intent: SessionIntent) {
        when (intent) {
            is SessionIntent.CreateConfiguration -> guarded {
                appendAndActivate(RunConfiguration(ConfigurationResolver.newConfigurationId(), intent.name))
            }

            is SessionIntent.CreateFromTemplate -> guarded {
                val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition
                val config = configurationStore.data.first()
                val controller = definition?.controller(config.activeControllerName)
                val template = definition?.templates?.firstOrNull { it.name == intent.templateName }
                if (template != null && controller != null && !template.runsOn(controller)) {
                    return@guarded
                }
                val created = definition?.let {
                    ConfigurationResolver.createFromTemplate(
                        definition = it,
                        templateName = intent.templateName,
                        configurationName = intent.configurationName,
                        taskNames = intent.taskNames,
                        rememberedTaskOptions = config.rememberedTaskOptions,
                    )
                }
                if (created == null) {
                    emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_template_not_found, intent.templateName)))
                } else {
                    appendAndActivate(created)
                }
            }

            is SessionIntent.SelectConfiguration -> guarded {
                configurationStore.update { config ->
                    if (config.configurations.any { it.id == intent.id }) {
                        config.copy(activeConfigurationId = intent.id)
                    } else {
                        config
                    }
                }
            }

            is SessionIntent.DuplicateConfiguration -> guarded {
                configurationStore.update { config ->
                    val source = config.configuration(intent.id) ?: return@update config
                    val duplicated = source.duplicate(
                        id = ConfigurationResolver.newConfigurationId(),
                        name = intent.name,
                    )
                    config.copy(
                        configurations = config.configurations + duplicated,
                        activeConfigurationId = duplicated.id,
                    )
                }
            }

            is SessionIntent.RenameConfiguration -> guarded {
                mutateConfiguration(intent.id) { it.copy(name = intent.name) }
            }

            is SessionIntent.DeleteConfiguration -> guarded {
                configurationStore.update { config ->
                    val remaining = config.configurations.filterNot { it.id == intent.id }
                    config.copy(
                        configurations = remaining,
                        activeConfigurationId = if (config.activeConfigurationId == intent.id) {
                            remaining.firstOrNull()?.id
                        } else {
                            config.activeConfigurationId
                        },
                    )
                }
            }

            is SessionIntent.ConfirmAddTasks -> guarded {
                val definition = (projectRepository.state.value as? ProjectState.Ready)?.definition
                val allowedTaskNames = intent.orderedTaskNames.filter { taskName ->
                    if (!isTaskSupported(taskName)) return@filter false
                    if (isBlockedByExperimentalGuardrail(taskName, definition)) {
                        Timber.w("Blocked adding unacknowledged experimental task: %s", taskName)
                        return@filter false
                    }
                    true
                }
                if (allowedTaskNames.isEmpty()) return@guarded
                configurationStore.update { config ->
                    val added = allowedTaskNames.map { taskName ->
                        // 新建/重加任务统一走 initialOptionsForNewTask，隔离历史 CoastalFish_PatrolOnly=off 污染，同时不改动既有旧实例。
                        val initialOptions = if (definition != null) {
                            ConfigurationResolver.initialOptionsForNewTask(
                                definition = definition,
                                taskName = taskName,
                                rememberedTaskOptions = config.rememberedTaskOptions,
                            )
                        } else {
                            config.rememberedTaskOptions[taskName].orEmpty()
                        }
                        ConfiguredTask(
                            taskName = taskName,
                            optionValues = initialOptions,
                        )
                    }
                    config.copy(
                        configurations = config.configurations.map { rc ->
                            if (rc.id == intent.configurationId) rc.copy(tasks = rc.tasks + added) else rc
                        },
                    )
                }
            }

            is SessionIntent.RemoveTask -> guarded {
                mutateConfiguration(intent.configurationId) { configuration ->
                    configuration.copy(
                        tasks = configuration.tasks.filterNot { it.instanceId == intent.taskInstanceId },
                    )
                }
            }
            is SessionIntent.DuplicateTask -> guarded {
                mutateConfiguration(intent.configurationId) {
                    it.duplicateTask(intent.taskInstanceId, intent.customLabel)
                }
            }

            is SessionIntent.RenameTask -> guarded {
                mutateConfiguration(intent.configurationId) {
                    it.renameTask(intent.taskInstanceId, intent.customLabel)
                }
            }

            is SessionIntent.ToggleTask -> guarded {
                mutateTask(intent.configurationId, intent.taskInstanceId) {
                    if (intent.enabled && (!isTaskSupported(it.taskName) || isBlockedByExperimentalGuardrail(it.taskName))) {
                        if (intent.enabled && isTaskSupported(it.taskName)) {
                            Timber.w("Blocked enabling unacknowledged experimental task: %s", it.taskName)
                        }
                        it
                    } else {
                        it.copy(enabled = intent.enabled)
                    }
                }
            }

            is SessionIntent.MoveTask -> guarded {
                mutateConfiguration(intent.configurationId) { configuration ->
                    val tasks = configuration.tasks.toMutableList()
                    val index = tasks.indexOfFirst { it.instanceId == intent.taskInstanceId }
                    if (index < 0) return@mutateConfiguration configuration
                    val task = tasks.removeAt(index)
                    tasks.add(intent.targetIndex.coerceIn(0, tasks.size), task)
                    configuration.copy(tasks = tasks)
                }
            }

            is SessionIntent.SetTaskOption -> guarded {
                val value = intent.value.secured(intent.optionName)
                configurationStore.update { config ->
                    var rememberedOwnerTaskName: String? = null
                    var rememberedMergedOptions: Map<String, OptionValue>? = null
                    val nextConfigs = config.configurations.map { rc ->
                        if (rc.id != intent.configurationId) {
                            rc
                        } else {
                            rc.copy(
                                tasks = rc.tasks.map { task ->
                                    if (task.instanceId == intent.taskInstanceId) {
                                        val nextOptions = task.optionValues + (intent.optionName to value)
                                        rememberedOwnerTaskName = task.taskName
                                        rememberedMergedOptions = nextOptions
                                        task.copy(optionValues = nextOptions)
                                    } else {
                                        task
                                    }
                                },
                            )
                        }
                    }
                    val ownerName = rememberedOwnerTaskName
                    val mergedOpts = rememberedMergedOptions
                    val nextRemembered = if (ownerName != null && mergedOpts != null) {
                        val prev = config.rememberedTaskOptions[ownerName].orEmpty()
                        config.rememberedTaskOptions + (ownerName to (prev + mergedOpts))
                    } else {
                        config.rememberedTaskOptions
                    }
                    config.copy(
                        configurations = nextConfigs,
                        rememberedTaskOptions = nextRemembered,
                    )
                }
            }

            is SessionIntent.SetGlobalOption -> guarded {
                val value = intent.value.secured(intent.optionName)
                configurationStore.update {
                    it.copy(globalOptionValues = it.globalOptionValues + (intent.optionName to value))
                }
            }

            is SessionIntent.SetResourceOption -> guarded {
                val known = (projectRepository.state.value as? ProjectState.Ready)
                    ?.definition?.resources?.any { it.name == intent.resourceName } == true
                if (!known) return@guarded
                val value = intent.value.secured(intent.optionName)
                configurationStore.update { config ->
                    val current = config.resourceOptionValues[intent.resourceName].orEmpty()
                    config.copy(
                        resourceOptionValues = config.resourceOptionValues +
                            (intent.resourceName to (current + (intent.optionName to value))),
                    )
                }
            }

            is SessionIntent.SetControllerOption -> guarded {
                val known = (projectRepository.state.value as? ProjectState.Ready)
                    ?.definition?.controllers?.any { it.name == intent.controllerName } == true
                if (!known) return@guarded
                val value = intent.value.secured(intent.optionName)
                configurationStore.update { config ->
                    val current = config.controllerOptionValues[intent.controllerName].orEmpty()
                    config.copy(
                        controllerOptionValues = config.controllerOptionValues +
                            (intent.controllerName to (current + (intent.optionName to value))),
                    )
                }
            }

            is SessionIntent.SelectResource -> guarded {
                configurationStore.update { it.copy(activeResourceName = intent.resourceName) }
                // 经 DisplayResolutionResolver 统一仲裁：MANUAL_FIXED 下禁止静默覆盖手动分辨率档位，
                // 仅 FOLLOW_RESOURCE 模式才联动 1080P/720P 资源基准。
                val resDef = (projectRepository.state.value as? ProjectState.Ready)
                    ?.definition?.resources?.find { it.name == intent.resourceName }
                val currentState = DisplayResolutionConfigState(
                    policy = appSettings.resolutionPolicy.value,
                    selected = appSettings.resolutionPreset.value,
                    lastVerified = appSettings.lastVerifiedResolutionPreset.value,
                )
                val outcome = DisplayResolutionResolver.onResourceSelected(
                    state = currentState,
                    resourceName = intent.resourceName,
                    resourcePaths = resDef?.paths.orEmpty(),
                    availablePresets = ResolutionPresets.available,
                )
                if (outcome.state.selected.id != currentState.selected.id) {
                    appSettings.setResolutionPreset(outcome.state.selected)
                }
                // 用户自己选过了，「已回退到 X」那句不再成立
                staleResourceNotice.value = null
            }

            is SessionIntent.SelectController -> guarded {
                configurationStore.update { it.copy(activeControllerName = intent.controllerName) }
            }

            // 展示偏好不锁配置、不改变 Definition/RunPlan
            is SessionIntent.SetThemeMode ->
                configurationStore.update { it.copy(themeMode = intent.mode) }

            // 只有开启才重启：setup() 每轮现读 debugMode，关掉之后下一轮自然是 false，
            // 没必要把用户的页面掀掉；已经起来的 logcat 抓取不去停它，多抓几行不影响什么
            is SessionIntent.SetDebugMode -> {
                appSettings.setDebugMode(intent.enabled)
                if (intent.enabled) emitEffect(SessionEffect.RestartApp)
            }

            // 环境开关：每轮 setup 后现读，运行中改不影响本轮已冻结的状态
            is SessionIntent.SetRunLogLevel ->
                appSettings.setRunLogLevel(intent.level, intent.enabled)

            is SessionIntent.SetSaveOnError ->
                appSettings.setSaveOnError(intent.enabled)

            is SessionIntent.SetThemeStyle ->
                appSettings.setThemeStyle(intent.style)

            is SessionIntent.SetCustomThemeConfig ->
                appSettings.setCustomThemeConfig(intent.config)


            // 运行模式在 prepare 阶段读一次就固定，运行中改会让这轮的屏与下轮的判定对不上
            is SessionIntent.SetRunMode -> guarded {
                handleSetRunMode(intent.mode)
            }

            SessionIntent.ConfirmForegroundSwitchMigrate -> guarded {
                confirmForegroundSwitchMigrate()
            }

            SessionIntent.ConfirmForegroundSwitchKeepOnly -> guarded {
                confirmForegroundSwitchKeepOnly()
            }

            SessionIntent.DismissForegroundSwitchDialog -> {
                pendingForegroundSwitchDialog.value = null
            }

            SessionIntent.MigrateToPrimaryForManualPlay -> guarded {
                launchMigrateToPrimaryForManualPlay()
            }

            is SessionIntent.ConsumeScreenCaptureStart -> {
                if (pendingScreenCaptureStart.value?.requestId == intent.requestId) {
                    pendingScreenCaptureStart.value = null
                }
            }

            is SessionIntent.SetOverlayControlMode -> guarded {
                appSettings.setOverlayControlMode(intent.mode)
            }

            is SessionIntent.SetResolutionPreset -> guarded {
                // 用户显式选择分辨率即固定为 MANUAL_FIXED，后续切换资源模板不得覆盖
                appSettings.setResolutionPolicy(DisplayResolutionPolicy.MANUAL_FIXED)
                appSettings.setResolutionPreset(intent.preset)
            }

            // 以下几项都不走 guarded：改的是环境动作，与运行配置无关，
            // 运行中恰恰是它们最该动的时候
            is SessionIntent.SetScreenSaverEnabled ->
                appSettings.setScreenSaverEnabled(intent.enabled)

            is SessionIntent.SetCloseAppAfterTask ->
                appSettings.setCloseAppAfterTask(intent.enabled)

            is SessionIntent.SetTelemetryEnabled -> {
                val declared = TelemetryPolicy.isDeclared(
                    (projectRepository.state.value as? ProjectState.Ready)?.definition?.telemetry,
                )
                if (!intent.enabled || declared) {
                    appSettings.setTelemetryEnabled(intent.enabled)
                }
            }

            is SessionIntent.SetTelemetryAttachScreenshots -> {
                val declared = TelemetryPolicy.isDeclared(
                    (projectRepository.state.value as? ProjectState.Ready)?.definition?.telemetry,
                )
                if (!intent.enabled) {
                    appSettings.setTelemetryAttachScreenshots(false)
                } else if (declared && appSettings.telemetryEnabled.value) {
                    appSettings.setTelemetryAttachScreenshots(true)
                }
            }

            is SessionIntent.SetTouchPreviewEnabled ->
                appSettings.setTouchPreviewEnabled(intent.enabled)

            is SessionIntent.SetExperimentalTasksEnabled -> guarded {
                appSettings.setExperimentalTasksEnabled(intent.enabled)
            }

            is SessionIntent.AcknowledgeExperimentalTask -> {
                val name = intent.taskName.trim()
                if (name.isNotEmpty()) {
                    acknowledgedExperimentalTasks.value = acknowledgedExperimentalTasks.value + name
                }
            }

            SessionIntent.ShowOverlay -> openControlOverlay()
            SessionIntent.ApplyForegroundResolution -> applyForegroundResolution()
            SessionIntent.ResetForegroundResolution -> resetForegroundResolution()
            SessionIntent.ShowScreenSaver -> emitEffect(SessionEffect.ShowScreenSaver)
            SessionIntent.CaptureVirtualDisplay -> captureVirtualDisplay()
            SessionIntent.CloseTargetApp ->
                if (locked()) emitEffect(SessionEffect.ConfirmCloseTargetApp) else launchCloseTargetApp()
            SessionIntent.CloseTargetAppConfirmed -> launchCloseTargetApp()

            // 语言切换会触发 PI 重载（翻译加载期物化），运行中同样拦截
            is SessionIntent.SetLanguage -> guarded {
                AppLocales.apply(intent.localeTag)
            }

            SessionIntent.ReloadProject -> guarded {
                projectRepository.reload()
            }

            SessionIntent.LocaleChanged -> reloadForLocale()

            SessionIntent.DismissWelcome -> {
                val fingerprint = resolvedWelcome.value?.fingerprint
                if (fingerprint != null) {
                    configurationStore.update { it.copy(welcomeFingerprint = fingerprint) }
                }
            }

            // whenIdle 要等上一轮连收尾都走完，可能几小时：放进循环里等，「停止」就一直排在后面
            SessionIntent.ReinstallPi -> guarded {
                if (reinstallJob?.isActive != true) {
                    reinstallJob = viewModelScope.launch {
                        runLauncher.whenIdle { if (piInstall.reinstall()) projectRepository.reload() }
                    }
                }
            }

            is SessionIntent.Start -> launchStart(intent)
            is SessionIntent.ConfirmDeviceConfigWarning -> confirmDeviceConfigWarning(intent.suppressFutureWarnings)
            SessionIntent.DismissDeviceConfigWarning -> {
                pendingDeviceConfigWarning.value = null
            }
            SessionIntent.Stop -> stop()

            // 不走 guarded：预览与配置写入无关，运行中反而更需要它
            is SessionIntent.AttachPreviewSurface -> previewPort.attachSurface(intent.surface)
            SessionIntent.DetachPreviewSurface -> {
                previewTouchDispatcher.clearActiveContacts()
                previewPort.detachSurface()
            }

            is SessionIntent.PreviewTouch -> previewTouchDispatcher.enqueue(intent)

            // 提权一律不走 guarded：它不改 UserConfiguration，运行中断了连也得能重授
            SessionIntent.RequestRemoteAccess -> requestRemoteAccess()
            SessionIntent.TogglePrivilegedService -> togglePrivilegedService()
            // 强制弹出来的那次关掉只是收起：用户早就点过跳过，不必再写一遍
            SessionIntent.SkipShizukuCheck ->
                if (shizukuGuideForced.value) shizukuGuideForced.value = false else permissionGateway.skipShizukuCheck()
            SessionIntent.InstallShizuku -> emitEffect(SessionEffect.InstallShizuku)
            SessionIntent.OpenShizuku -> emitEffect(SessionEffect.OpenShizuku)
            is SessionIntent.RequestSystemPermission -> requestSystemPermission(intent.permission)

            SessionIntent.RefreshPermissions -> permissionGateway.refresh()

            SessionIntent.ClearRunLog -> recorder.clear()
        }
    }

    /**
     * 先强停看门狗盯着的目标应用，再停虚拟屏：只停屏的话按钮名不副实，应用还在后台活着。
     * 没有目标包（还没跑过一轮）或强停失败都照样关屏——屏一没，屏上的应用也跟着走
     *
     * 只用现成连接：一颗次级按钮，不值得为它弹授权请求
     */
    /** 收尾卡住时要等到判卡（15s 起），不能占着 intent 循环；连点只跑一次 */
    private fun launchCloseTargetApp() {
        if (closeTargetJob?.isActive == true) return
        closeTargetJob = viewModelScope.launch { closeTargetApp() }
    }

    private suspend fun closeTargetApp() {
        val service = servicePort.serviceOrNull() ?: return
        val stopped = servicePort.callWithTimeout(CLOSE_TARGET_TIMEOUT) { it.stopTargetApp() }
        if (stopped != true) Timber.w("stopTargetApp did not succeed (%s), closing the display anyway", stopped)
        try {
            servicePort.callOrRestart(service, "stopVirtualDisplay", DISPLAY_CALL_TIMEOUT_MS) { it.stopVirtualDisplay() }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            // 卡死已重启特权进程、进程已死，两种情况屏都随进程没了
            Timber.w(e, "stopVirtualDisplay failed")
        }
    }

    private suspend fun captureVirtualDisplay() {
        if (effectiveRunMode() != RunMode.BACKGROUND) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_screenshot_failed)))
            return
        }

        val dir = File(AppPaths.LOG_DIR, AppFiles.MANUAL_SCREENSHOT_DIR)
        val target = File(dir, "manual_${SCREENSHOT_STAMP.format(Date())}.png")
        val saved = servicePort.callWithTimeout(CAPTURE_TIMEOUT) {
            it.saveDisplayFrame(target.absolutePath).also { pruneManualScreenshots(dir) }
        } == true

        emitEffect(
            SessionEffect.ShowMessage(
                uiTextOf(if (saved) R.string.msg_screenshot_saved else R.string.msg_screenshot_failed),
            ),
        )
    }

    private fun pruneManualScreenshots(dir: File) {
        dir.listFiles()
            ?.filter { it.isFile }
            ?.sortedByDescending { it.lastModified() }
            ?.drop(MANUAL_SCREENSHOT_KEEP)
            ?.forEach { it.delete() }
    }

    /**
     * 下沉至 ViewModel 的实验任务防御性护栏：确保快捷入口或任意非 UI 路径在添加/开启
     * `"experimental"` 任务时不会绕过 [requiresExperimentalGuardrail] 确认机制；
     * 既有老配置中已启用的实验任务或取消勾选不受影响。
     */
    private fun isBlockedByExperimentalGuardrail(
        taskName: String,
        definition: ProjectDefinition? = (projectRepository.state.value as? ProjectState.Ready)?.definition,
    ): Boolean {
        val maturity = definition?.tasks?.firstOrNull { it.name == taskName }?.maturity ?: return false
        return requiresExperimentalGuardrail(
            maturity = maturity,
            enabling = true,
            experimentalTasksEnabled = appSettings.experimentalTasksEnabled.value,
            acknowledgedInSession = taskName in acknowledgedExperimentalTasks.value,
        )
    }

    /** Screen 禁用之外的第二层写锁：写入前再读 RunnerState */
    private suspend fun guarded(block: suspend () -> Unit) {
        // 起跑在循环外：检查与挂载那段 phase 还没 busy，计划却已按当时的配置冻好，这时写进去界面就和在跑的对不上
        if (locked() || startJob?.isActive == true) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_locked_while_running)))
            return
        }
        block()
    }

    private fun locked(): Boolean = runnerPort.state.value.phase.isBusy

    private suspend fun reloadForLocale() {
        if (!locked()) {
            projectRepository.reload()
            return
        }
        localeReloadPending.set(true)
        // 记账与这一轮落回 Idle 可能前后脚：收集器已经过去了的话，这里自己补
        if (!locked() && localeReloadPending.compareAndSet(true, false)) projectRepository.reload()
    }

    private suspend fun appendAndActivate(configuration: RunConfiguration) {
        configurationStore.update { config ->
            config.copy(
                configurations = config.configurations + configuration,
                activeConfigurationId = configuration.id,
            )
        }
    }

    private suspend fun mutateConfiguration(
        id: RunConfigurationId,
        transform: (RunConfiguration) -> RunConfiguration,
    ) {
        configurationStore.update { config ->
            config.copy(
                configurations = config.configurations.map {
                    if (it.id == id) transform(it) else it
                },
            )
        }
    }

    private suspend fun mutateTask(
        configurationId: RunConfigurationId,
        taskInstanceId: String,
        transform: (ConfiguredTask) -> ConfiguredTask,
    ) {
        mutateConfiguration(configurationId) { configuration ->
            configuration.copy(
                tasks = configuration.tasks.map {
                    if (it.instanceId == taskInstanceId) transform(it) else it
                },
            )
        }
    }

    /**
     * 先试特权代授，不成再把用户送去系统权限页
     *
     * 两条路都得留：代授要特权进程在线，而无障碍这类项被系统页撤掉之后
     * 只靠上线那次全集代授补不回来
     */
    private suspend fun requestSystemPermission(permission: SystemPermission) {
        if (permissionGateway.quickGrant(permission)) return
        emitEffect(SessionEffect.RequestSystemPermission(permission))
    }

    /**
     * 断开会 destroy 特权进程，在跑的那一轮随之结束，Runner 见到 Disconnected 自己收回
     * 运行中不拦：跑飞了的时候用户就该能一脚踹开这条连接
     */
    private suspend fun togglePrivilegedService() {
        if (permissionGateway.serviceState.value == PrivilegedServiceState.Connected) {
            permissionGateway.unbindService()
            return
        }
        val message = when (val result = permissionGateway.bindService()) {
            ServiceBindResult.Started, ServiceBindResult.AlreadyConnected -> return
            is ServiceBindResult.BackendUnavailable ->
                remoteAccessMessage(result.backend, RemoteAccessFailure.UNAVAILABLE)

            is ServiceBindResult.AuthRejected ->
                remoteAccessMessage(result.backend, RemoteAccessFailure.NOT_GRANTED)

            is ServiceBindResult.Failed -> uiTextOf(R.string.msg_bind_service_failed, result.reason)
        }
        emitEffect(SessionEffect.ShowMessage(message))
    }

    /**
     * 解析目标游戏包名：优先采用特权看门狗已锁定的活跃包名，其次解析用户配置（官服/B服/国际服/自定义）。
     */
    private suspend fun resolveTargetGamePackage(): String {
        val watchdogPkg = servicePort.callWithTimeout(WATCHDOG_PKG_TIMEOUT) { it.watchdogTargetPackage() }
        val userConfig = runCatching { configurationStore.data.first() }.getOrNull()
        return GameServerPackageResolver.resolveActiveTargetPackage(
            watchdogPackage = watchdogPkg,
            userConfig = userConfig,
        )
    }

    /**
     * 切换运行模式（零误杀约束）：
     * - 切回 BACKGROUND 仅落盘，不触碰主屏；
     * - 无障碍后端恒为 FOREGROUND，忽略无效切后台请求；
     * - 切回 FOREGROUND 时若特权侧虚拟屏有存活游戏，弹出二选一确认框，绝不静默杀屏；
     * - 若无存活游戏，静默保存 FOREGROUND 并通知远端切 DisplayMode.PRIMARY 释放空屏。
     */
    private suspend fun handleSetRunMode(requestedMode: RunMode) {
        val backend = permissionGateway.state.value.configuredBackend
        val resolvedMode = effectiveRunMode(requestedMode, backend)
        if (requestedMode == RunMode.BACKGROUND && resolvedMode == RunMode.FOREGROUND) {
            pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.FOREGROUND)
            return
        }
        if (resolvedMode == RunMode.BACKGROUND) {
            pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.BACKGROUND)
            return
        }
        if (!backend.isPrivileged || servicePort.serviceOrNull() == null) {
            pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.FOREGROUND)
            return
        }
        val targetPkg = resolveTargetGamePackage()
        if (previewPort.isTargetAliveOnVirtualDisplay(targetPkg)) {
            pendingForegroundSwitchDialog.value = ForegroundSwitchDialogState(targetPackage = targetPkg)
            return
        }
        pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        previewPort.setVirtualDisplayModePrimary()
    }

    private suspend fun confirmForegroundSwitchMigrate() {
        val dialog = pendingForegroundSwitchDialog.value
        pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        launchMigrateToPrimary(preferredPackage = dialog?.targetPackage)
    }

    private suspend fun confirmForegroundSwitchKeepOnly() {
        pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_switch_kept_only_notice)))
    }

    private fun launchMigrateToPrimaryForManualPlay() {
        val backend = permissionGateway.state.value.configuredBackend
        if (!backend.isPrivileged || servicePort.serviceOrNull() == null) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_service_required)))
            return
        }
        launchMigrateToPrimary(preferredPackage = null)
    }

    /** 热迁回主屏涉及跨进程校验等待，脱离 intent 串行通道防阻塞停止操作；连点只跑一次 */
    private fun launchMigrateToPrimary(preferredPackage: String?) {
        if (migrateJob?.isActive == true) return
        migrateJob = viewModelScope.launch {
            val targetPkg = preferredPackage?.takeIf(String::isNotBlank) ?: resolveTargetGamePackage()
            val migrated = previewPort.migrateAppToPrimaryDisplay(targetPkg)
            val messageRes = if (migrated) {
                R.string.msg_migrated_to_primary_manual
            } else {
                R.string.msg_migrate_to_primary_failed
            }
            emitEffect(SessionEffect.ShowMessage(uiTextOf(messageRes)))
        }
    }

    /**
     * 校验悬浮窗权限（SYSTEM_ALERT_WINDOW）：前台模式切至游戏后必须保留随时停止入口。
     * 特权后端已连时先尝试代授，不成再引导去系统授权页。
     */
    private suspend fun ensureOverlayPermission(canQuickGrant: Boolean): Boolean {
        if (permissionGateway.systemPermissions.value.overlay) return true
        if (canQuickGrant && permissionGateway.quickGrant(SystemPermission.Overlay)) return true
        emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_overlay_permission_required)))
        emitEffect(SessionEffect.RequestSystemPermission(SystemPermission.Overlay))
        return false
    }

    /**
     * 打开控制层前的按后端前置校验：
     * - 无障碍后端无需特权服务连接，仅校验无障碍服务与悬浮窗权限；
     * - Root / Shizuku 校验特权连接与悬浮窗权限；
     * - 已移除过时的 16:9 比例强拦，20:9 / 折叠屏由 C++ CoordMapper 与 PETIT_SAFE_INSETS 原生适配。
     */
    private suspend fun openControlOverlay() {
        permissionGateway.refresh()
        val backend = permissionGateway.state.value.configuredBackend
        if (backend == RemoteBackend.ACCESSIBILITY) {
            if (!permissionGateway.state.value.accessibilityAvailable) {
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_backend_accessibility_not_enabled)))
                emitEffect(SessionEffect.RequestSystemPermission(SystemPermission.Accessibility))
                return
            }
            if (!ensureOverlayPermission(canQuickGrant = false)) return
            emitEffect(SessionEffect.ShowOverlay)
            return
        }
        if (permissionGateway.serviceState.value != PrivilegedServiceState.Connected) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_service_required)))
            return
        }
        if (!ensureOverlayPermission(canQuickGrant = true)) return
        emitEffect(SessionEffect.ShowOverlay)
    }

    private suspend fun applyForegroundResolution() {
        report(displaySize.applyFit16x9())
    }

    private suspend fun resetForegroundResolution() {
        report(displaySize.reset())
    }

    private suspend fun report(result: DisplaySizeResult) {
        val message = when (result) {
            is DisplaySizeResult.Applied ->
                uiTextOf(
                    R.string.foreground_resolution_applied,
                    uiTextFormatted("${result.width}x${result.height}"),
                )

            DisplaySizeResult.Cleared -> uiTextOf(R.string.foreground_resolution_cleared)
            DisplaySizeResult.ServiceUnavailable -> uiTextOf(R.string.foreground_service_required)
            is DisplaySizeResult.Failed -> result.reason
        }
        emitEffect(SessionEffect.ShowMessage(message))
    }

    /**
     * 准备阶段要连特权进程、建虚拟屏，几十秒起：放进 intent 循环里等的话，「停止」与预览操作全排在它后面。
     * 连点只受理一次，并发起跑本来也会被 RunLauncher 的闸门挡下
     */
    private fun launchStart(intent: SessionIntent.Start) {
        if (startJob?.isActive == true) return
        startJob = viewModelScope.launch {
            start(
                surface = intent.surface,
                acknowledged = intent.acknowledged,
                startFromInstanceId = intent.startFromInstanceId,
                bypassDeviceConfigWarning = intent.bypassDeviceConfigWarning,
            )
        }
    }

    private suspend fun confirmDeviceConfigWarning(suppressFutureWarnings: Boolean) {
        val pending = pendingDeviceConfigWarning.value ?: return
        pendingDeviceConfigWarning.value = null
        if (suppressFutureWarnings) {
            appSettings.setSuppressDeviceConfigWarning(true)
        }
        launchStart(
            SessionIntent.Start(
                surface = pending.surface,
                acknowledged = pending.acknowledged,
                startFromInstanceId = pending.startFromInstanceId,
                bypassDeviceConfigWarning = true,
            ),
        )
    }

    /**
     * 发起本身在 [RunLauncher]（进程级，定时触发共用同一条）；这里完成前台起跑闭环并把结局翻成 UI 消息。
     *
     * 应用内前台起跑闭环（仅有效 FOREGROUND 下触发，绝不影响后台隔离铁律）：
     * 1. 校验 SYSTEM_ALERT_WINDOW（缺失引导授权，确保随时有停止入口）；
     * 2. 无障碍后端校验无障碍服务已连接与 MediaProjection 录屏授权（缺录屏则通知任务页拉起授权并续跑）；
     * 3. 拉起 OverlayController.show() 挂载控制入口；
     * 4. Root / Shizuku 若检测到目标游戏仍在后台虚拟屏存活，先无损热迁回 Display #0（失败安全降级）再开跑。
     * 定时触发的前台防打扰护栏仍由 ForegroundModePrecheck 守住。
     */
    private suspend fun start(
        surface: TaskSurface,
        acknowledged: Set<ConfirmToken>,
        startFromInstanceId: String?,
        bypassDeviceConfigWarning: Boolean = false,
    ) {
        // 启动前硬件与运行环境风险拦截：仅对手动 UI 入口生效（天然豁免定时调度与本地 MCP）；
        // 排在悬浮窗拉起与主屏迁移之前，用户点取消时零副作用。
        val projectReady = projectRepository.state.value is ProjectState.Ready
        val runnerBusy = runnerPort.state.value.phase.isBusy
        if (projectReady && !runnerBusy && !bypassDeviceConfigWarning && !appSettings.suppressDeviceConfigWarning.value) {
            val report = withContext(MaaDispatchers.IO) {
                runCatching { deviceConfigProbe.inspect() }
                    .onFailure { Timber.w(it, "pre-start device config probe failed") }
                    .getOrNull()
            }
            if (report != null && report.requiresPreStartWarning) {
                pendingDeviceConfigWarning.value = DeviceConfigWarningUiState(
                    report = report,
                    surface = surface,
                    acknowledged = acknowledged,
                    startFromInstanceId = startFromInstanceId,
                )
                return
            }
        }

        val effectiveMode = effectiveRunMode()
        val backend = permissionGateway.state.value.configuredBackend
        if (effectiveMode == RunMode.FOREGROUND) {
            if (surface == TaskSurface.InApp) {
                permissionGateway.refresh()
                val canQuickGrantOverlay = backend.isPrivileged &&
                    permissionGateway.serviceState.value == PrivilegedServiceState.Connected
                if (!ensureOverlayPermission(canQuickGrant = canQuickGrantOverlay)) return

                if (backend == RemoteBackend.ACCESSIBILITY) {
                    val access = permissionGateway.state.value
                    if (!access.accessibilityAvailable) {
                        emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_backend_accessibility_not_enabled)))
                        emitEffect(SessionEffect.RequestSystemPermission(SystemPermission.Accessibility))
                        return
                    }
                    if (!access.accessibilityGranted) {
                        pendingScreenCaptureStart.value = PendingScreenCaptureStart(
                            requestId = screenCaptureRequestSeq.incrementAndGet(),
                            acknowledged = acknowledged,
                            startFromInstanceId = startFromInstanceId,
                            bypassDeviceConfigWarning = true,
                        )
                        emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_screen_capture_required)))
                        return
                    }
                }

                emitEffect(SessionEffect.ShowOverlay)
            }

            if (backend.isPrivileged && servicePort.serviceOrNull() != null) {
                val targetPkg = resolveTargetGamePackage()
                if (previewPort.isTargetAliveOnVirtualDisplay(targetPkg)) {
                    val migrated = previewPort.migrateAppToPrimaryDisplay(targetPkg)
                    if (!migrated) {
                        Timber.w("migrateAppToPrimaryDisplay failed for %s; falling back to primary launch", targetPkg)
                    }
                }
            }
        }
        // 悬浮窗里弹不了确认框：提醒类照跑，由运行日志兜底
        val trigger = when (surface) {
            TaskSurface.InApp -> RunTrigger.Manual
            TaskSurface.Overlay -> RunTrigger.Overlay
        }
        when (val result = runLauncher.launch(trigger, acknowledged, startFromInstanceId = startFromInstanceId)) {
            RunLaunchResult.Started -> emitEffect(SessionEffect.ShowRunLog(surface))

            // 手动发起不传 requestId、不排队，这两条到不了
            RunLaunchResult.DuplicateRequest, RunLaunchResult.QueueTimedOut -> Unit

            RunLaunchResult.ProjectNotReady ->
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_project_not_loaded)))

            RunLaunchResult.NoExecutableTasks ->
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_no_executable_tasks)))

            // 首页只跑当前激活的配置，不点名，所以这条到不了这里；定时才会撞上
            RunLaunchResult.ConfigurationMissing ->
                emitEffect(
                    SessionEffect.ShowMessage(uiTextOf(R.string.schedule_reason_configuration_missing)),
                )

            is RunLaunchResult.Invalid -> {
                emitEffect(SessionEffect.ShowDiagnostics(result.diagnostics))
                if (surface == TaskSurface.Overlay) {
                    val errors = result.diagnostics.count { it.severity == DiagnosticSeverity.Error }
                    emitEffect(
                        SessionEffect.ShowMessage(
                            diagnosticsSummaryUiText(result.diagnostics.size, errors),
                        ),
                    )
                }
            }

            is RunLaunchResult.Rejected ->
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_cannot_start, result.reason)))

            is RunLaunchResult.Blocked ->
                emitEffect(SessionEffect.ShowMessage(result.reason))

            is RunLaunchResult.NeedsConfirmation ->
                emitEffect(SessionEffect.ConfirmStart(result.prompt, acknowledged + result.token, startFromInstanceId))
        }
    }

    /**
     * 差授权就直接请求；Shizuku 没装 / 没起时请求只会白返回 false、界面毫无反应，改弹引导。
     * Root 各家管理器不同，引导不了，照旧直接请求
     */
    private suspend fun requestRemoteAccess() {
        val backend = permissionGateway.state.value.configuredBackend
        if (backend == RemoteBackend.SHIZUKU) {
            val stage = permissionGateway.resolveReadinessIgnoringSkip().stage
            if (stage == ShizukuReadinessStage.NotInstalled || stage == ShizukuReadinessStage.NotRunning) {
                shizukuGuideForced.value = true
                // AUTH-01：Shizuku 未安装/未运行时仍在主应用本地落地可导出的诊断事件
                ServiceBootLogger.record(
                    source = "auth",
                    stage = "auth",
                    event = "auth_guide_shown",
                    outcome = "GUIDE_SHOWN",
                    errorCode = AuthAndPiErrorCodes.AUTH_BINDER_PENDING,
                    evidence = mapOf(
                        "backend" to backend.name,
                        "readinessStage" to stage.name,
                    ),
                    nextAction = "install_or_start_shizuku",
                    critical = true,
                )
                return
            }
        }
        shizukuGuideForced.value = false
        val beforeAttempt = ServiceBootLogger.lastAuthAttempt.value
        val granted = permissionGateway.requestRemoteAccess()
        if (!granted) {
            val attempt = ServiceBootLogger.lastAuthAttempt.value
            val isFreshAttempt = attempt != null && (
                beforeAttempt == null ||
                    attempt.attemptId != beforeAttempt.attemptId ||
                    attempt.eventId != beforeAttempt.eventId
                )
            if (attempt != null && isFreshAttempt && !attempt.granted) {
                val messageRes = when (attempt.errorCode) {
                    AuthAndPiErrorCodes.AUTH_BINDER_PENDING -> R.string.auth_error_binder_pending
                    AuthAndPiErrorCodes.AUTH_DENIED -> R.string.auth_error_denied
                    AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT -> R.string.auth_error_callback_timeout
                    AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                    AuthAndPiErrorCodes.AUTH_BACKEND_UNAVAILABLE,
                    -> R.string.auth_error_request_failed
                    else -> null
                }
                if (messageRes != null) {
                    emitEffect(SessionEffect.ShowMessage(uiTextOf(messageRes)))
                }
            }
        }
    }

    private suspend fun stop() {
        when (val command = runnerPort.stop()) {
            is RunnerCommandResult.Accepted -> Unit
            is RunnerCommandResult.Rejected ->
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_cannot_stop, command.reason)))
        }
    }

    private companion object {
        // 整帧 PNG 编码在特权进程里做，高分辨率下要几百毫秒
        val CAPTURE_TIMEOUT = 5.seconds
        val CLOSE_TARGET_TIMEOUT = 5.seconds
        val WATCHDOG_PKG_TIMEOUT = 2.seconds
        const val MANUAL_SCREENSHOT_KEEP = 20
        val SCREENSHOT_STAMP = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US)
    }
}

/**
 * 虚拟屏手操触摸独立派发器：
 * 1. 与 `SessionViewModel.intents` 串行主通道完全脱钩，避免截帧/写盘等挂起 Intent 卡住手操响应；
 * 2. 在连续 `MOVE` 段内按 `contact` 原地合并积压中间坐标，仅向远端注入最新坐标；
 * 3. 任何 `DOWN` / `UP` 均作为严格顺序屏障，绝不丢弃、绝不跨离散事件或跨 `contact` 乱序。
 */
internal class PreviewTouchDispatcher(
    scope: CoroutineScope,
    private val previewPort: PreviewPort,
    private val onError: (SessionIntent.PreviewTouch, Throwable) -> Unit = { event, err ->
        Timber.e(err, "preview touch dispatch failed: %s", event)
    },
) {
    private class QueuedTouch(
        var x: Int,
        var y: Int,
        val action: PreviewTouchAction,
        val contact: Int,
        val displayGeneration: Long,
    )

    private val lock = Any()
    private val queue = ArrayDeque<QueuedTouch>()
    private val coalescableMoves = HashMap<Int, QueuedTouch>()
    private val activeContacts = HashSet<Int>()
    private val wakeSignal = Channel<Unit>(Channel.CONFLATED)

    init {
        scope.launch {
            for (ignored in wakeSignal) {
                drain()
            }
        }
    }

    fun enqueue(event: SessionIntent.PreviewTouch) {
        synchronized(lock) {
            if (event.action == PreviewTouchAction.Move) {
                val existing = coalescableMoves[event.contact]
                if (existing != null && existing.displayGeneration == event.displayGeneration) {
                    existing.x = event.x
                    existing.y = event.y
                    return
                }
                if (existing != null) {
                    // 代次变化视为顺序屏障，不跨 displayGeneration 合并坐标
                    coalescableMoves.clear()
                }
                val node = QueuedTouch(event.x, event.y, event.action, event.contact, event.displayGeneration)
                queue.addLast(node)
                coalescableMoves[event.contact] = node
            } else {
                // DOWN / UP 建立顺序屏障，防止后续 MOVE 合并到离散边界之前破坏手势时序
                coalescableMoves.clear()
                queue.addLast(QueuedTouch(event.x, event.y, event.action, event.contact, event.displayGeneration))
            }
        }
        wakeSignal.trySend(Unit)
    }

    internal fun pendingCountForTest(): Int = synchronized(lock) { queue.size }

    private fun pollNext(): SessionIntent.PreviewTouch? = synchronized(lock) {
        val node = queue.removeFirstOrNull() ?: return null
        if (node.action == PreviewTouchAction.Move && coalescableMoves[node.contact] === node) {
            coalescableMoves.remove(node.contact)
        }
        SessionIntent.PreviewTouch(node.x, node.y, node.action, node.contact, node.displayGeneration)
    }

    internal fun clearActiveContacts() {
        val hadContacts = synchronized(lock) {
            queue.clear()
            coalescableMoves.clear()
            activeContacts.isNotEmpty().also { activeContacts.clear() }
        }
        if (hadContacts) {
            runCatching { previewPort.notifyPreviewTouchActive(false) }
        }
    }

    private fun isStaleGeneration(displayGeneration: Long): Boolean {
        if (displayGeneration < 0L) return false
        val activeGeneration = previewPort.coordinateSource.value.displayGeneration
        return displayGeneration != activeGeneration
    }

    internal fun drain() {
        while (true) {
            val event = pollNext() ?: return
            try {
                if (isStaleGeneration(event.displayGeneration)) {
                    // 08-G: 丢弃旧 displayGeneration 触摸，同时若为 UP 需清理本地活跃触点计数
                    if (event.action == PreviewTouchAction.Up) {
                        val nowEmpty = synchronized(lock) {
                            activeContacts.remove(event.contact) && activeContacts.isEmpty()
                        }
                        if (nowEmpty) {
                            runCatching { previewPort.notifyPreviewTouchActive(false) }
                        }
                    }
                    continue
                }
                when (event.action) {
                    PreviewTouchAction.Down -> {
                        val firstContact = synchronized(lock) {
                            val wasEmpty = activeContacts.isEmpty()
                            activeContacts.add(event.contact)
                            wasEmpty
                        }
                        if (firstContact) {
                            runCatching { previewPort.notifyPreviewTouchActive(true) }
                        }
                        previewPort.touchDown(event.x, event.y, event.contact, event.displayGeneration)
                    }
                    PreviewTouchAction.Move ->
                        previewPort.touchMove(event.x, event.y, event.contact, event.displayGeneration)
                    PreviewTouchAction.Up -> {
                        try {
                            previewPort.touchUp(event.x, event.y, event.contact, event.displayGeneration)
                        } finally {
                            val nowEmpty = synchronized(lock) {
                                activeContacts.remove(event.contact)
                                activeContacts.isEmpty()
                            }
                            if (nowEmpty) {
                                runCatching { previewPort.notifyPreviewTouchActive(false) }
                            }
                        }
                    }
                }
            } catch (cancellation: CancellationException) {
                throw cancellation
            } catch (t: Throwable) {
                onError(event, t)
            }
        }
    }
}
