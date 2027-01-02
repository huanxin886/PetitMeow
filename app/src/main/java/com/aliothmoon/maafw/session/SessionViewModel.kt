package com.aliothmoon.maafw.session

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.config.withPasswordFieldsMarked
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.FlowEditSnapshot
import com.aliothmoon.maafw.domain.FlowHistory
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskLoopGroup
import com.aliothmoon.maafw.domain.TaskLoopGrouping
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.i18n.uiTextFromProject
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.DisplaySizeGateway
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.ShizukuReadiness
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.ResolvedWelcome
import com.aliothmoon.maafw.project.WelcomeResolver
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.FocusChannel
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.FocusMessage
import com.aliothmoon.maafw.runner.GameFpsSourceKind
import com.aliothmoon.maafw.runner.GameFpsWatcher
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import com.aliothmoon.maafw.runner.PreviewPort
import com.aliothmoon.maafw.runner.PreviewTouchMarker
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunLogSnapshot
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.focusPlainText
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.settings.PreviewSmoothnessMode
import com.aliothmoon.maafw.settings.PreviewStatusSnapshot
import com.aliothmoon.maafw.telemetry.TelemetryPolicy
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.BufferOverflow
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
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.flatMapLatest
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch
import timber.log.Timber
import java.util.concurrent.atomic.AtomicBoolean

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

    private val _effects = MutableSharedFlow<SessionEffect>(
        extraBufferCapacity = 64,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val effects: SharedFlow<SessionEffect> = _effects.asSharedFlow()

    private val _pendingConfirm = MutableStateFlow<SessionEffect.ConfirmStart?>(null)
    val pendingConfirm: StateFlow<SessionEffect.ConfirmStart?> = _pendingConfirm.asStateFlow()

    /** 当前 PI 的公告正文与指纹；未就绪、在拉取或拉取失败时为 null */
    private val resolvedWelcome = MutableStateFlow<ResolvedWelcome?>(null)

    /** 失效的 resource 选择写回 null 后 Resolver 不再报，这条提示只留在本进程里，重开即丢 */
    private val staleResourceNotice = MutableStateFlow<Diagnostic?>(null)

    /** 当前会话内已确认过风险的实验性任务名集合（主界面与悬浮窗共享） */
    private val acknowledgedExperimentalTasks = MutableStateFlow<Set<String>>(emptySet())

    /** 当前激活配置的 50 步有界撤销/重做历史与空循环草稿（仅在串行 intents 协程内读写，零竞态）。 */
    private val flowHistory = FlowHistory()
    private var flowHistoryScopeId: RunConfigurationId? = null
    private var activeFlowDrafts: List<TaskLoopGroup> = emptyList()
    private val _flowHistoryUi = MutableStateFlow(FlowHistoryUiState())

    private val stateAssembler = SessionStateAssembler()

    private val startPrecheckHelper = SessionStartPrecheckHelper(
        scope = viewModelScope,
        projectRepository = projectRepository,
        configurationStore = configurationStore,
        runnerPort = runnerPort,
        runLauncher = runLauncher,
        previewPort = previewPort,
        permissionGateway = permissionGateway,
        servicePort = servicePort,
        displaySize = displaySize,
        appSettings = appSettings,
        deviceConfigProbe = deviceConfigProbe,
        effectiveRunMode = stateAssembler::effectiveRunMode,
        emitEffect = ::emitEffect,
    )

    private val configMutationHandler = SessionConfigMutationHandler(
        projectRepository = projectRepository,
        configurationStore = configurationStore,
        appSettings = appSettings,
        acknowledgedExperimentalTasks = acknowledgedExperimentalTasks,
        staleResourceNotice = staleResourceNotice,
        emitEffect = ::emitEffect,
    )

    @OptIn(ExperimentalCoroutinesApi::class)
    private val shownReadiness: Flow<ShizukuReadiness> =
        startPrecheckHelper.shizukuGuideForced.flatMapLatest { forced ->
            if (forced) permissionGateway.readinessIgnoringSkip else permissionGateway.readiness
        }

    private val privilegedState: Flow<PrivilegedSnapshot> =
        stateAssembler.buildPrivilegedFlow(permissionGateway, shownReadiness)

    private val settingsState: Flow<SettingsSnapshot> =
        stateAssembler.buildSettingsFlow(appSettings)

    private val welcomePrompt: Flow<List<String>> =
        combine(resolvedWelcome, configurationStore.data) { welcome, config ->
            welcome?.bodies?.takeIf { welcome.fingerprint != config.welcomeFingerprint }.orEmpty()
        }.distinctUntilChanged()

    val uiState: StateFlow<SessionUiState> = combine(
        projectRepository.state,
        configurationStore.data,
        runnerPort.state,
        privilegedState,
        settingsState,
    ) { project, config, runner, privileged, settings ->
        stateAssembler.buildUiState(project, config, runner, privileged, settings)
    }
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
        .combine(startPrecheckHelper.pendingForegroundModeWarning) { base, showWarning ->
            base.copy(pendingForegroundModeWarning = showWarning)
        }
        .combine(startPrecheckHelper.pendingForegroundSwitchDialog) { base, dialog ->
            base.copy(pendingForegroundSwitchDialog = dialog)
        }
        .combine(startPrecheckHelper.pendingScreenCaptureStart) { base, capture ->
            base.copy(pendingScreenCaptureStart = capture)
        }
        .combine(startPrecheckHelper.pendingDeviceConfigWarning) { base, warning ->
            base.copy(pendingDeviceConfigWarning = warning)
        }
        .combine(appSettings.customThemeConfig) { base, customTheme ->
            base.copy(customThemeConfig = customTheme)
        }
        .combine(appSettings.experimentalTasksEnabled) { base, expTasks ->
            base.copy(experimentalTasksEnabled = expTasks)
        }
        .combine(appSettings.shutdownAfterTaskEnabled) { base, shutdownEnabled ->
            base.copy(shutdownLabEnabled = shutdownEnabled)
        }
        .combine(appSettings.shutdownOnTaskEnd) { base, shutdownMode ->
            base.copy(shutdownOnTaskEnd = shutdownMode)
        }
        .combine(acknowledgedExperimentalTasks) { base, acked ->
            base.copy(acknowledgedExperimentalTasks = acked)
        }
        .combine(_flowHistoryUi) { base, historyUi ->
            base.copy(
                canUndoFlow = historyUi.canUndo,
                canRedoFlow = historyUi.canRedo,
                flowLoopDrafts = historyUi.drafts,
            )
        }
        .combine(previewPort.coordinateSource) { base, coordSource ->
            // 08-D: 后台模式将预览尺寸与 displayGeneration 原子绑定到同一坐标源，前台模式统一清空
            if (base.runMode == RunMode.BACKGROUND && base.projectState is ProjectState.Ready) {
                base.copy(
                    previewResolution = coordSource.resolution ?: base.previewResolution,
                    previewDisplayGeneration = coordSource.displayGeneration,
                    virtualDisplayUntrustedOrGroup0 = coordSource.isUntrustedOrSharedGroup,
                )
            } else {
                base.copy(
                    previewResolution = null,
                    previewDisplayGeneration = -1L,
                    virtualDisplayUntrustedOrGroup0 = false,
                )
            }
        }
        // flowOn 置于全部 13 层 combine 之后，确保 buildUiState 与全部合流派生均运行于后台默认调度器，不占用主线程
        .flowOn(MaaDispatchers.Default)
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

    /** FPS 真实采样源（SurfaceFlinger TaskFps vs AImageReader FrameCount），独立成流避免整棵 UI 树跟着重组 */
    val gameFpsSource: StateFlow<GameFpsSourceKind> = gameFpsWatcher.fpsSource

    /** 纯手操预览期持续检测到低帧（<=18 FPS）时的轻量引导态，绝不自动切屏 */
    val manualLowFpsHint: StateFlow<Boolean> = gameFpsWatcher.manualLowFpsHint

    /** 内置预览稳帧/补帧用户模式（默认严格 OFF） */
    val previewSmoothnessMode: StateFlow<PreviewSmoothnessMode> = appSettings.previewSmoothnessMode

    private val _previewPipOrHidden = MutableStateFlow(false)
    private val _previewStatus = MutableStateFlow<PreviewStatusSnapshot?>(null)

    /** 原生预览管线实时状态快照（仅开启稳帧/补帧时按需轮询；OFF 时保持 null，零开销） */
    val previewStatus: StateFlow<PreviewStatusSnapshot?> = _previewStatus.asStateFlow()

    /**
     * 运行日志，同样单独一条流：一次长跑上千条，混进聚合态会让整棵树按日志频率重组
     *
     * 合成与落盘都在进程级的 [RunLogRecorder] 里，这里只是转发——挂在 VM 上时切语言
     * Activity 一重建日志就没了，定时触发更是压根没有 VM
     */
    val runLog: StateFlow<RunLogSnapshot> = recorder.runLog

    // Intent 串行消费，保证配置写入不交错
    private val intents = Channel<SessionIntent>(Channel.UNLIMITED)

    // 手操触摸独立通道：剥离 intents 串行队列并按 contact 合并积压 MOVE，绝不丢或乱序 DOWN/UP
    private val previewTouchDispatcher = PreviewTouchDispatcher(
        scope = viewModelScope,
        previewPort = previewPort,
    )

    private var reinstallJob: Job? = null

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
        // P4: 同步 App 全局危险性设置（预览稳帧/补帧）到特权端；非特权后端或已关闭实时预览时强制归零 OFF
        viewModelScope.launch {
            combine(
                appSettings.previewSmoothnessMode,
                appSettings.disableLivePreview,
                permissionGateway.state.map { it.configuredBackend.isPrivileged }.distinctUntilChanged(),
            ) { mode, previewDisabled, privileged ->
                if (privileged && !previewDisabled) mode else PreviewSmoothnessMode.OFF
            }.distinctUntilChanged().collect { effectiveRequested ->
                previewPort.setPreviewSmoothnessMode(effectiveRequested.nativeMode)
                if (effectiveRequested == PreviewSmoothnessMode.OFF) {
                    _previewStatus.value = null
                }
            }
        }
        // P4: 同步温控（42°C 降级 / 45°C 强制回退 OFF）与 PiP/隐藏/关闭预览守卫到特权端
        viewModelScope.launch {
            combine(
                LiveThermalStatusBus.state,
                _previewPipOrHidden,
                appSettings.disableLivePreview,
            ) { thermal, pipOrHidden, previewDisabled ->
                val throttle = thermal.tier == ThermalTier.THROTTLE ||
                    thermal.tier == ThermalTier.CRITICAL_PAUSE
                val critical = thermal.tier == ThermalTier.CRITICAL_PAUSE
                Triple(throttle, critical, pipOrHidden || previewDisabled)
            }.distinctUntilChanged().collect { (throttle, critical, pipOrHidden) ->
                previewPort.setPreviewGuardState(
                    thermalThrottle = throttle,
                    thermalCritical = critical,
                    pipOrHidden = pipOrHidden,
                    staleGuardBlocked = false,
                )
            }
        }
        // 仅在启用稳帧/补帧、未关闭实时预览且特权后端就绪时每秒拉取一次原生状态，供双态 FPS 角标如实显示
        viewModelScope.launch {
            combine(
                appSettings.previewSmoothnessMode,
                appSettings.disableLivePreview,
                permissionGateway.state.map { it.configuredBackend.isPrivileged }.distinctUntilChanged(),
            ) { mode, previewDisabled, privileged ->
                privileged && !previewDisabled && mode != PreviewSmoothnessMode.OFF
            }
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

    /** UI 关闭确认框后调用，避免重组时重新弹 */
    fun consumeConfirm() {
        _pendingConfirm.value = null
    }

    fun onIntent(intent: SessionIntent) {
        if (intent is SessionIntent.PreviewTouch) {
            previewTouchDispatcher.enqueue(intent)
            return
        }
        intents.trySend(intent)
    }

    private fun emitEffect(effect: SessionEffect) {
        // 确认请求走状态而不是一次性 effect：转屏/重组空窗期没有订阅者时
        // tryEmit 会直接丢弃，用户点了开始就永远等不到确认框
        if (effect is SessionEffect.ConfirmStart) {
            _pendingConfirm.value = effect
            return
        }
        _effects.tryEmit(effect)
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

    private suspend fun handle(intent: SessionIntent) {
        when (intent) {
            is SessionIntent.CreateConfiguration,
            is SessionIntent.CreateFromTemplate,
            is SessionIntent.SelectConfiguration,
            is SessionIntent.DuplicateConfiguration,
            is SessionIntent.DeleteConfiguration,
            -> guarded {
                configMutationHandler.handle(intent)
                syncFlowHistoryWithConfig(configurationStore.data.first())
            }

            is SessionIntent.ConfirmAddTasks,
            is SessionIntent.RemoveTask,
            is SessionIntent.DuplicateTask,
            is SessionIntent.RenameTask,
            is SessionIntent.ToggleTask,
            is SessionIntent.MoveTask,
            is SessionIntent.SetTaskOption,
            is SessionIntent.SetTaskLoop,
            is SessionIntent.DropTaskInQueue,
            is SessionIntent.DropLoopGroupInQueue,
            -> guarded {
                syncFlowHistoryWithConfig(configurationStore.data.first())
                configMutationHandler.handle(intent)
                syncFlowHistoryWithConfig(configurationStore.data.first())
            }

            is SessionIntent.CreateLoopDraft -> guarded {
                val config = configurationStore.data.first()
                syncFlowHistoryWithConfig(config)
                val activeConfig = config.configuration(config.activeConfigurationId)
                if (activeConfig != null &&
                    activeConfig.id == intent.configurationId &&
                    intent.loop.id.isNotBlank() &&
                    TaskLoopGrouping.validRounds(intent.loop.rounds, 1) &&
                    activeFlowDrafts.none { it.id == intent.loop.id } &&
                    activeConfig.tasks.none { it.loop?.id == intent.loop.id }
                ) {
                    activeFlowDrafts = activeFlowDrafts + intent.loop
                    syncFlowHistoryWithConfig(config)
                }
            }

            is SessionIntent.UpdateLoopDraft -> guarded {
                val config = configurationStore.data.first()
                syncFlowHistoryWithConfig(config)
                if (config.activeConfigurationId == intent.configurationId) {
                    val idx = activeFlowDrafts.indexOfFirst { it.id == intent.loop.id }
                    if (idx >= 0) {
                        activeFlowDrafts = when {
                            intent.loop.rounds <= 1 -> activeFlowDrafts.filterIndexed { i, _ -> i != idx }
                            TaskLoopGrouping.validRounds(intent.loop.rounds, 1) ->
                                activeFlowDrafts.mapIndexed { i, item -> if (i == idx) intent.loop else item }
                            else -> activeFlowDrafts
                        }
                        syncFlowHistoryWithConfig(config)
                    }
                }
            }

            SessionIntent.UndoFlowEdit -> guarded { applyFlowHistoryMove(redo = false) }
            SessionIntent.RedoFlowEdit -> guarded { applyFlowHistoryMove(redo = true) }

            is SessionIntent.RenameConfiguration,
            is SessionIntent.UpdateConfiguration,
            is SessionIntent.SetGlobalOption,
            is SessionIntent.SetResourceOption,
            is SessionIntent.SetControllerOption,
            is SessionIntent.SelectResource,
            is SessionIntent.SelectController,
            -> guarded { configMutationHandler.handle(intent) }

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
                startPrecheckHelper.handleSetRunMode(intent.mode)
            }

            is SessionIntent.ConfirmForegroundModeWarning -> guarded {
                startPrecheckHelper.confirmForegroundModeWarning(intent.suppressFutureWarnings)
            }

            SessionIntent.DismissForegroundModeWarning ->
                startPrecheckHelper.dismissForegroundModeWarning()

            SessionIntent.ConfirmForegroundSwitchMigrate -> guarded {
                startPrecheckHelper.confirmForegroundSwitchMigrate()
            }

            SessionIntent.ConfirmForegroundSwitchKeepOnly -> guarded {
                startPrecheckHelper.confirmForegroundSwitchKeepOnly()
            }

            SessionIntent.DismissForegroundSwitchDialog ->
                startPrecheckHelper.dismissForegroundSwitchDialog()

            SessionIntent.MigrateToPrimaryForManualPlay -> guarded {
                startPrecheckHelper.launchMigrateToPrimaryForManualPlay()
            }

            is SessionIntent.ConsumeScreenCaptureStart ->
                startPrecheckHelper.consumeScreenCaptureStart(intent.requestId)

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

            is SessionIntent.SetBlackScreensaverAutoEnabled ->
                appSettings.setBlackScreensaverAutoEnabled(intent.enabled)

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

            is SessionIntent.SetDisableLivePreview ->
                appSettings.setDisableLivePreview(intent.disabled)

            is SessionIntent.SetExperimentalTasksEnabled -> guarded {
                appSettings.setExperimentalTasksEnabled(intent.enabled)
            }

            is SessionIntent.SetShutdownOnTaskEnd ->
                appSettings.setShutdownOnTaskEnd(intent.mode)

            is SessionIntent.AcknowledgeExperimentalTask -> {
                val name = intent.taskName.trim()
                if (name.isNotEmpty()) {
                    acknowledgedExperimentalTasks.value = acknowledgedExperimentalTasks.value + name
                }
            }

            SessionIntent.ShowOverlay -> startPrecheckHelper.openControlOverlay()
            SessionIntent.ApplyForegroundResolution -> startPrecheckHelper.applyForegroundResolution()
            SessionIntent.ResetForegroundResolution -> startPrecheckHelper.resetForegroundResolution()
            SessionIntent.ShowScreenSaver -> emitEffect(SessionEffect.ShowScreenSaver)
            SessionIntent.ShowBlackScreensaver -> emitEffect(SessionEffect.ShowBlackScreensaver)
            SessionIntent.CaptureVirtualDisplay -> startPrecheckHelper.captureVirtualDisplay()
            SessionIntent.CloseTargetApp ->
                if (locked()) emitEffect(SessionEffect.ConfirmCloseTargetApp) else startPrecheckHelper.launchCloseTargetApp()
            SessionIntent.CloseTargetAppConfirmed -> startPrecheckHelper.launchCloseTargetApp()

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

            is SessionIntent.Start -> startPrecheckHelper.launchStart(intent)
            is SessionIntent.EnableAdbInputAndStart -> startPrecheckHelper.launchEnableAdbInputAndStart(intent)
            is SessionIntent.ConfirmDeviceConfigWarning ->
                startPrecheckHelper.confirmDeviceConfigWarning(intent.suppressFutureWarnings)
            SessionIntent.DismissDeviceConfigWarning -> startPrecheckHelper.dismissDeviceConfigWarning()
            SessionIntent.Stop -> startPrecheckHelper.stop()

            // 不走 guarded：预览与配置写入无关，运行中反而更需要它；但实验性关闭实时预览时拒挂 Surface
            is SessionIntent.AttachPreviewSurface -> {
                if (!appSettings.disableLivePreview.value) {
                    previewPort.attachSurface(intent.surface)
                }
            }
            SessionIntent.DetachPreviewSurface -> {
                previewTouchDispatcher.clearActiveContacts()
                previewPort.detachSurface()
            }
            is SessionIntent.SetPreviewHeld -> previewPort.setHeld(intent.held)
            is SessionIntent.SetPreviewPipMode -> previewPort.setMinIntervalMs(
                if (intent.inPip) PreviewPort.PIP_MIN_INTERVAL_MS else PreviewPort.DEFAULT_MIN_INTERVAL_MS,
            )

            is SessionIntent.PreviewTouch -> previewTouchDispatcher.enqueue(intent)

            // 提权一律不走 guarded：它不改 UserConfiguration，运行中断了连也得能重授
            SessionIntent.RequestRemoteAccess -> startPrecheckHelper.requestRemoteAccess()
            SessionIntent.TogglePrivilegedService -> startPrecheckHelper.togglePrivilegedService()
            SessionIntent.SkipShizukuCheck -> startPrecheckHelper.skipShizukuCheck()
            SessionIntent.InstallShizuku -> emitEffect(SessionEffect.InstallShizuku)
            SessionIntent.OpenShizuku -> emitEffect(SessionEffect.OpenShizuku)
            is SessionIntent.RequestSystemPermission ->
                startPrecheckHelper.requestSystemPermission(intent.permission)

            SessionIntent.RefreshPermissions -> permissionGateway.refresh()

            SessionIntent.ClearRunLog -> recorder.clear()
        }
    }

    /** Screen 禁用之外的第二层写锁：写入前再读 RunnerState */
    private suspend fun guarded(block: suspend () -> Unit) {
        // 起跑在循环外：检查与挂载那段 phase 还没 busy，计划却已按当时的配置冻好，这时写进去界面就和在跑的对不上
        if (locked() || startPrecheckHelper.isStartInProgress) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_locked_while_running)))
            return
        }
        block()
    }

    private fun locked(): Boolean = runnerPort.state.value.phase.isBusy

    /** 仅在串行 intents 协程内调用：按激活配置同步/重置 50 步撤销栈并清理已有成员的空循环草稿。 */
    private fun syncFlowHistoryWithConfig(config: UserConfiguration) {
        val active = config.configuration(config.activeConfigurationId)
        if (active == null) {
            flowHistoryScopeId = null
            activeFlowDrafts = emptyList()
            flowHistory.reset()
            publishFlowHistoryUi()
            return
        }
        if (flowHistoryScopeId != active.id) {
            flowHistoryScopeId = active.id
            activeFlowDrafts = emptyList()
            flowHistory.reset(FlowEditSnapshot(tasks = active.tasks, drafts = emptyList()))
            publishFlowHistoryUi()
            return
        }
        val activeLoopIds = active.tasks.mapNotNull { it.loop?.id }.toSet()
        activeFlowDrafts = activeFlowDrafts.filterNot { it.id in activeLoopIds }
        flowHistory.record(FlowEditSnapshot(tasks = active.tasks, drafts = activeFlowDrafts))
        publishFlowHistoryUi()
    }

    private suspend fun applyFlowHistoryMove(redo: Boolean) {
        val config = configurationStore.data.first()
        val activeId = config.activeConfigurationId ?: return
        if (flowHistoryScopeId != activeId) {
            syncFlowHistoryWithConfig(config)
            return
        }
        val target = flowHistory.move(redo) ?: return
        activeFlowDrafts = target.drafts
        configurationStore.update { current ->
            current.copy(
                configurations = current.configurations.map { rc ->
                    if (rc.id == activeId) rc.copy(tasks = target.tasks) else rc
                },
            )
        }
        publishFlowHistoryUi()
    }

    private fun publishFlowHistoryUi() {
        _flowHistoryUi.value = FlowHistoryUiState(
            canUndo = flowHistory.canUndo,
            canRedo = flowHistory.canRedo,
            drafts = activeFlowDrafts,
        )
    }

    private data class FlowHistoryUiState(
        val canUndo: Boolean = false,
        val canRedo: Boolean = false,
        val drafts: List<TaskLoopGroup> = emptyList(),
    )

    private suspend fun reloadForLocale() {
        if (!locked()) {
            projectRepository.reload()
            return
        }
        localeReloadPending.set(true)
        // 记账与这一轮落回 Idle 可能前后脚：收集器已经过去了的话，这里自己补
        if (!locked() && localeReloadPending.compareAndSet(true, false)) projectRepository.reload()
    }

    override fun onCleared() {
        previewPort.setMinIntervalMs(PreviewPort.DEFAULT_MIN_INTERVAL_MS)
        previewPort.setHeld(false)
        super.onCleared()
    }
}
