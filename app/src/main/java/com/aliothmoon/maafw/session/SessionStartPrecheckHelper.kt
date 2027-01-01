package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.isPrivileged
import com.aliothmoon.maafw.i18n.uiTextFormatted
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.AuthAndPiErrorCodes
import com.aliothmoon.maafw.privileged.DISPLAY_CALL_TIMEOUT_MS
import com.aliothmoon.maafw.privileged.DisplaySizeGateway
import com.aliothmoon.maafw.privileged.DisplaySizeResult
import com.aliothmoon.maafw.privileged.PermissionGateway
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessFailure
import com.aliothmoon.maafw.privileged.ServiceBindResult
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.privileged.ShizukuReadinessStage
import com.aliothmoon.maafw.privileged.SystemPermission
import com.aliothmoon.maafw.privileged.callWithTimeout
import com.aliothmoon.maafw.privileged.remoteAccessMessage
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ConfirmToken
import com.aliothmoon.maafw.runner.DeviceConfigProbe
import com.aliothmoon.maafw.runner.DisplayHazardPrecheck
import com.aliothmoon.maafw.runner.PreviewPort
import com.aliothmoon.maafw.runner.RunLaunchResult
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.TaskRange
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.ui.i18n.diagnosticsSummaryUiText
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicLong
import kotlin.time.Duration.Companion.seconds

/**
 * 承接启动前置检查、设备配置四档预警、前台/虚拟屏切换与热迁移、悬浮窗与分辨率控制、
 * 远程授权引导、虚拟屏手动截帧、强停目标应用及运行停止编排。
 *
 * 所有异步协程绑定调用方传入的 [scope]（即 `viewModelScope`），随 ViewModel 生命周期自动取消。
 */
internal class SessionStartPrecheckHelper(
    private val scope: CoroutineScope,
    private val projectRepository: ProjectRepository,
    private val configurationStore: UserConfigurationStore,
    private val runnerPort: RunnerPort,
    private val runLauncher: RunLauncher,
    private val previewPort: PreviewPort,
    private val permissionGateway: PermissionGateway,
    private val servicePort: PrivilegedServicePort,
    private val displaySize: DisplaySizeGateway,
    private val appSettings: AppSettingsGateway,
    private val deviceConfigProbe: DeviceConfigProbe,
    private val effectiveRunMode: (RunMode, RemoteBackend) -> RunMode,
    private val emitEffect: (SessionEffect) -> Unit,
) {
    /**
     * 首页「请求权限」在 Shizuku 没装 / 没起时置位：照样弹引导，点过「跳过检查」也弹（照上游 359f49f8）。
     * 置位期间引导跟着不看跳过的那份就绪状态走，用户去启动了 Shizuku 回来，弹窗自己往下一步走
     */
    private val _shizukuGuideForced = MutableStateFlow(false)
    val shizukuGuideForced: StateFlow<Boolean> = _shizukuGuideForced.asStateFlow()

    /** 从后台切换为前台时的分辨率风险警告弹窗状态 */
    private val _pendingForegroundModeWarning = MutableStateFlow(false)
    val pendingForegroundModeWarning: StateFlow<Boolean> =
        _pendingForegroundModeWarning.asStateFlow()

    /** 关后台开关检测到虚拟屏游戏存活时的二选一确认框状态 */
    private val _pendingForegroundSwitchDialog = MutableStateFlow<ForegroundSwitchDialogState?>(null)
    val pendingForegroundSwitchDialog: StateFlow<ForegroundSwitchDialogState?> =
        _pendingForegroundSwitchDialog.asStateFlow()

    /** 无障碍一键前台起跑缺录屏授权时的续跑请求状态 */
    private val _pendingScreenCaptureStart = MutableStateFlow<PendingScreenCaptureStart?>(null)
    val pendingScreenCaptureStart: StateFlow<PendingScreenCaptureStart?> =
        _pendingScreenCaptureStart.asStateFlow()
    private val screenCaptureRequestSeq = AtomicLong(0L)

    /** 启动任务前检测到 UNUSABLE / MAY_HAVE_ISSUES 时的拦截提示态 */
    private val _pendingDeviceConfigWarning = MutableStateFlow<DeviceConfigWarningUiState?>(null)
    val pendingDeviceConfigWarning: StateFlow<DeviceConfigWarningUiState?> =
        _pendingDeviceConfigWarning.asStateFlow()

    private var closeTargetJob: Job? = null
    private var migrateJob: Job? = null
    private var startJob: Job? = null

    val isStartInProgress: Boolean
        get() = startJob?.isActive == true

    fun dismissForegroundModeWarning() {
        _pendingForegroundModeWarning.value = false
    }

    fun dismissForegroundSwitchDialog() {
        _pendingForegroundSwitchDialog.value = null
    }

    fun consumeScreenCaptureStart(requestId: Long) {
        if (_pendingScreenCaptureStart.value?.requestId == requestId) {
            _pendingScreenCaptureStart.value = null
        }
    }

    fun dismissDeviceConfigWarning() {
        _pendingDeviceConfigWarning.value = null
    }

    suspend fun skipShizukuCheck() {
        // 强制弹出来的那次关掉只是收起：用户早就点过跳过，不必再写一遍
        if (_shizukuGuideForced.value) {
            _shizukuGuideForced.value = false
        } else {
            permissionGateway.skipShizukuCheck()
        }
    }

    /**
     * 先停虚拟屏再强停目标应用：存活虚拟屏上强杀唯一 Activity 会触发 Shell Transition 5s 超时，
     * 阻塞主屏上滑手势；先拆屏直接移除任务区再强停残留进程。
     *
     * 只用现成连接：一颗次级按钮，不值得为它弹授权请求；
     * 收尾卡住时要等到判卡（15s 起），不能占着 intent 循环；连点只跑一次
     */
    fun launchCloseTargetApp() {
        if (closeTargetJob?.isActive == true) return
        closeTargetJob = scope.launch { closeTargetApp() }
    }

    private suspend fun closeTargetApp() {
        val service = servicePort.serviceOrNull() ?: return
        try {
            servicePort.callOrRestart(service, "stopVirtualDisplay", DISPLAY_CALL_TIMEOUT_MS) { it.stopVirtualDisplay() }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            // 卡死已重启特权进程、进程已死，两种情况屏都随进程没了
            Timber.w(e, "stopVirtualDisplay failed")
        }
        val stopped = servicePort.callWithTimeout(CLOSE_TARGET_TIMEOUT) { it.stopTargetApp() }
        if (stopped != true) Timber.w("stopTargetApp did not succeed (%s)", stopped)
    }

    suspend fun captureVirtualDisplay() {
        if (currentEffectiveRunMode() != RunMode.BACKGROUND) {
            emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_screenshot_failed)))
            return
        }

        val dir = File(AppPaths.LOG_DIR, AppFiles.MANUAL_SCREENSHOT_DIR)
        val stamp = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date())
        val target = File(dir, "manual_$stamp.png")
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
     * 先试特权代授，不成再把用户送去系统权限页
     *
     * 两条路都得留：代授要特权进程在线，而无障碍这类项被系统页撤掉之后
     * 只靠上线那次全集代授补不回来
     */
    suspend fun requestSystemPermission(permission: SystemPermission) {
        if (permissionGateway.quickGrant(permission)) return
        emitEffect(SessionEffect.RequestSystemPermission(permission))
    }

    /**
     * 断开会 destroy 特权进程，在跑的那一轮随之结束，Runner 见到 Disconnected 自己收回
     * 运行中不拦：跑飞了的时候用户就该能一脚踹开这条连接
     */
    suspend fun togglePrivilegedService() {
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
        val userConfig = try {
            configurationStore.data.first()
        } catch (e: CancellationException) {
            throw e
        } catch (_: Throwable) {
            null
        }
        return GameServerPackageResolver.resolveActiveTargetPackage(
            watchdogPackage = watchdogPkg,
            userConfig = userConfig,
        )
    }

    /**
     * 切换运行模式（零误杀 + 分辨率风险守卫）：
     * - 切回 BACKGROUND 仅落盘并关闭相关弹窗，不触碰主屏、绝不弹窗；
     * - 无障碍后端恒为 FOREGROUND，忽略无效切后台请求；
     * - 从当前有效 BACKGROUND 切为 FOREGROUND 且未抑制提醒时，先弹出分辨率风险警告；
     * - 确认警告（或已抑制）后继续 [proceedSwitchToForeground]：若虚拟屏有存活游戏再弹二选一迁移框。
     */
    suspend fun handleSetRunMode(requestedMode: RunMode) {
        val backend = permissionGateway.state.value.configuredBackend
        val resolvedMode = effectiveRunMode(requestedMode, backend)
        if (requestedMode == RunMode.BACKGROUND && resolvedMode == RunMode.FOREGROUND) {
            _pendingForegroundModeWarning.value = false
            _pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.FOREGROUND)
            return
        }
        if (resolvedMode == RunMode.BACKGROUND) {
            _pendingForegroundModeWarning.value = false
            _pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.BACKGROUND)
            return
        }
        if (currentEffectiveRunMode() == RunMode.BACKGROUND && !appSettings.suppressForegroundModeWarning.value) {
            _pendingForegroundSwitchDialog.value = null
            _pendingForegroundModeWarning.value = true
            return
        }
        _pendingForegroundModeWarning.value = false
        proceedSwitchToForeground(backend)
    }

    /**
     * 确认关闭后台模式分辨率警告弹窗：若勾选「永不提示」先落盘抑制标记，再继续既有切前台与存活游戏检测流程。
     */
    suspend fun confirmForegroundModeWarning(suppressFutureWarnings: Boolean) {
        if (!_pendingForegroundModeWarning.value) return
        _pendingForegroundModeWarning.value = false
        if (suppressFutureWarnings) {
            appSettings.setSuppressForegroundModeWarning(true)
        }
        proceedSwitchToForeground(permissionGateway.state.value.configuredBackend)
    }

    private suspend fun proceedSwitchToForeground(backend: RemoteBackend) {
        if (!backend.isPrivileged || servicePort.serviceOrNull() == null) {
            _pendingForegroundSwitchDialog.value = null
            appSettings.setRunMode(RunMode.FOREGROUND)
            return
        }
        val targetPkg = resolveTargetGamePackage()
        if (previewPort.isTargetAliveOnVirtualDisplay(targetPkg)) {
            _pendingForegroundSwitchDialog.value = ForegroundSwitchDialogState(targetPackage = targetPkg)
            return
        }
        _pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        previewPort.setVirtualDisplayModePrimary()
    }

    suspend fun confirmForegroundSwitchMigrate() {
        val dialog = _pendingForegroundSwitchDialog.value
        _pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        launchMigrateToPrimary(preferredPackage = dialog?.targetPackage)
    }

    suspend fun confirmForegroundSwitchKeepOnly() {
        _pendingForegroundSwitchDialog.value = null
        appSettings.setRunMode(RunMode.FOREGROUND)
        emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_switch_kept_only_notice)))
    }

    fun launchMigrateToPrimaryForManualPlay() {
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
        migrateJob = scope.launch {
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
    suspend fun openControlOverlay() {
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

    suspend fun applyForegroundResolution() {
        report(displaySize.applyFit16x9())
    }

    suspend fun resetForegroundResolution() {
        report(displaySize.reset())
    }

    private fun report(result: DisplaySizeResult) {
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
    fun launchStart(intent: SessionIntent.Start) {
        if (startJob?.isActive == true) return
        startJob = scope.launch {
            start(
                surface = intent.surface,
                acknowledged = intent.acknowledged,
                range = intent.range,
                bypassDeviceConfigWarning = intent.bypassDeviceConfigWarning,
            )
        }
    }

    fun launchEnableAdbInputAndStart(intent: SessionIntent.EnableAdbInputAndStart) {
        if (startJob?.isActive == true) return
        startJob = scope.launch {
            if (!permissionGateway.enableXiaomiAdbInput()) {
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.precheck_enable_adb_input_failed)))
                return@launch
            }
            start(
                surface = TaskSurface.InApp,
                acknowledged = intent.acknowledged,
                range = intent.range,
                bypassDeviceConfigWarning = true,
            )
        }
    }

    suspend fun confirmDeviceConfigWarning(suppressFutureWarnings: Boolean) {
        val pending = _pendingDeviceConfigWarning.value ?: return
        _pendingDeviceConfigWarning.value = null
        if (suppressFutureWarnings) {
            appSettings.setSuppressDeviceConfigWarning(true)
        }
        launchStart(
            SessionIntent.Start(
                surface = pending.surface,
                acknowledged = pending.acknowledged,
                range = pending.range,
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
        range: TaskRange?,
        bypassDeviceConfigWarning: Boolean = false,
    ) {
        // 启动前硬件与运行环境风险拦截：仅对手动 UI 入口生效（天然豁免定时调度与本地 MCP）；
        // 排在悬浮窗拉起与主屏迁移之前，用户点取消时零副作用。
        val projectReady = projectRepository.state.value is ProjectState.Ready
        val runnerBusy = runnerPort.state.value.phase.isBusy
        if (projectReady && !runnerBusy && !bypassDeviceConfigWarning && !appSettings.suppressDeviceConfigWarning.value) {
            val report = withContext(MaaDispatchers.IO) {
                try {
                    deviceConfigProbe.inspect()
                } catch (e: CancellationException) {
                    throw e
                } catch (t: Throwable) {
                    Timber.w(t, "pre-start device config probe failed")
                    null
                }
            }
            if (report != null && report.requiresPreStartWarning) {
                _pendingDeviceConfigWarning.value = DeviceConfigWarningUiState(
                    report = report,
                    surface = surface,
                    acknowledged = acknowledged,
                    range = range,
                )
                return
            }
        }

        val effectiveMode = currentEffectiveRunMode()
        val backend = permissionGateway.state.value.configuredBackend
        if (effectiveMode == RunMode.FOREGROUND) {
            if (surface == TaskSurface.InApp) {
                permissionGateway.refresh()
                val canQuickGrantOverlay = backend.isPrivileged &&
                    permissionGateway.serviceState.value == PrivilegedServiceState.Connected
                if (!ensureOverlayPermission(canQuickGrant = canQuickGrantOverlay)) return
            } else if (backend == RemoteBackend.ACCESSIBILITY) {
                permissionGateway.refresh()
            }

            if (backend == RemoteBackend.ACCESSIBILITY) {
                val access = permissionGateway.state.value
                if (!access.accessibilityAvailable) {
                    emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_backend_accessibility_not_enabled)))
                    if (surface == TaskSurface.InApp) {
                        emitEffect(SessionEffect.RequestSystemPermission(SystemPermission.Accessibility))
                    }
                    return
                }
                if (!access.accessibilityGranted) {
                    if (surface == TaskSurface.InApp) {
                        _pendingScreenCaptureStart.value = PendingScreenCaptureStart(
                            requestId = screenCaptureRequestSeq.incrementAndGet(),
                            acknowledged = acknowledged,
                            range = range,
                            bypassDeviceConfigWarning = true,
                        )
                    }
                    emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.foreground_screen_capture_required)))
                    return
                }
            }

            if (surface == TaskSurface.InApp) {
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
        when (val result = runLauncher.launch(trigger, acknowledged, range = range)) {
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

            is RunLaunchResult.NeedsConfirmation -> {
                val canEnableAdbInput = result.token == DisplayHazardPrecheck.ADB_INPUT &&
                    permissionGateway.state.value.configuredBackend == RemoteBackend.ROOT
                emitEffect(
                    SessionEffect.ConfirmStart(
                        prompt = result.prompt,
                        acknowledged = acknowledged + result.token,
                        range = range,
                        canEnableAdbInput = canEnableAdbInput,
                    ),
                )
            }
        }
    }

    /**
     * 差授权就直接请求；Shizuku 没装 / 没起时请求只会白返回 false、界面毫无反应，改弹引导。
     * Root 各家管理器不同，引导不了，照旧直接请求
     */
    suspend fun requestRemoteAccess() {
        val backend = permissionGateway.state.value.configuredBackend
        if (backend == RemoteBackend.SHIZUKU) {
            val stage = permissionGateway.resolveReadinessIgnoringSkip().stage
            if (stage == ShizukuReadinessStage.NotInstalled || stage == ShizukuReadinessStage.NotRunning) {
                _shizukuGuideForced.value = true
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
        _shizukuGuideForced.value = false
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

    suspend fun stop() {
        when (val command = runnerPort.stop()) {
            is RunnerCommandResult.Accepted -> Unit
            is RunnerCommandResult.Rejected ->
                emitEffect(SessionEffect.ShowMessage(uiTextOf(R.string.msg_cannot_stop, command.reason)))
        }
    }

    private fun currentEffectiveRunMode(): RunMode =
        effectiveRunMode(appSettings.runMode.value, permissionGateway.state.value.configuredBackend)

    private companion object {
        // 整帧 PNG 编码在特权进程里做，高分辨率下要几百毫秒
        val CAPTURE_TIMEOUT = 5.seconds
        val CLOSE_TARGET_TIMEOUT = 5.seconds
        val WATCHDOG_PKG_TIMEOUT = 2.seconds
        const val MANUAL_SCREENSHOT_KEEP = 20
    }
}
