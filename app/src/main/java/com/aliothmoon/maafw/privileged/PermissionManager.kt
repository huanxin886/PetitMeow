package com.aliothmoon.maafw.privileged
import com.aliothmoon.maafw.MaaDispatchers

import android.content.Context
import android.os.SystemClock
import com.aliothmoon.maafw.util.AbiCompatibility
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ProcessLifecycleOwner
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.settings.AppSettingsManager
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.drop
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.flow.flatMapLatest
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import com.aliothmoon.maafw.runner.XiaomiAdbInput
import timber.log.Timber
import kotlin.time.Duration.Companion.milliseconds

/**
 * 提权授权的唯一入口：状态汇总、发起授权、切后端
 *
 * 代授集合固定为 [PrivilegedGrant.ALL] 全集，不按运行模式挑：用不上的位代授是空操作，
 * 少授反而会在用户切模式时漏掉某一项
 *
 * [RemoteAccessPort] 只汇总两个后端的可用性，不感知持久化；
 * 后端存在哪、什么时候刷新、授权后要不要绑定，都由这一层决定
 *
 * 两个 Port 由构造注入而不是直接点名 object：进程级单例该在 Koin 里装配，
 * 而不是让每个调用点各自去 import 一个全局
 */
class PermissionManager(
    context: Context,
    private val appSettings: AppSettingsManager,
    private val servicePort: PrivilegedServicePort,
    private val accessPort: RemoteAccessPort,
) : PermissionGateway, DefaultLifecycleObserver {

    private val appContext = context.applicationContext
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)

    private val _isGranting = MutableStateFlow(false)
    override val isGranting: StateFlow<Boolean> = _isGranting.asStateFlow()

    override val state: StateFlow<RemoteAccessState> = accessPort.state

    override val serviceState: StateFlow<PrivilegedServiceState> = servicePort.serviceState

    /**
     * 看门狗状态：service 连上时 2s 轮询 RemoteService.watchdogState()，断开回 IDLE。
     * flatMapLatest 随连接态切换——断开即停轮询，避免空转
     *
     * 每轮现取服务面而不是扣住连上那一刻的 binder：binder 死了 serviceOrNull 即 null，
     * 轮询当场收摊，不必等连接态那条流转过来
     */
    @OptIn(ExperimentalCoroutinesApi::class)
    override val watchdogState: StateFlow<WatchdogState> = servicePort.serviceState
        .flatMapLatest { state ->
            if (state != PrivilegedServiceState.Connected) {
                flowOf(WatchdogState.IDLE)
            } else {
                flow {
                    while (true) {
                        val service = servicePort.serviceOrNull() ?: break
                        emit(
                            WatchdogState.fromAidl(
                                runCatching { service.watchdogState() }.getOrDefault(0),
                            ),
                        )
                        delay(2_000)
                    }
                    emit(WatchdogState.IDLE)
                }
            }
        }
        // 每 2s 一次 binder 往返：必须在 IO 上跑，Main.immediate 下特权进程一卡就 ANR
        .flowOn(MaaDispatchers.IO)
        .stateIn(scope, SharingStarted.Eagerly, WatchdogState.IDLE)

    private val serviceConnected: StateFlow<Boolean> = serviceState
        .map { it == PrivilegedServiceState.Connected }
        .stateIn(scope, SharingStarted.Eagerly, false)

    private val _systemPermissions = MutableStateFlow(readSystemPermissions())
    override val systemPermissions: StateFlow<SystemPermissionState> = _systemPermissions.asStateFlow()

    private val refreshTrigger = MutableStateFlow(0)
    @Volatile
    private var lastAutoRebindAtMs: Long = 0L
    @Volatile
    private var autoRebindStreak: Int = 0

    override val readiness: StateFlow<ShizukuReadiness> = combine(
        accessPort.state,
        appSettings.skipShizukuCheck,
        appSettings.shizukuLaunchPackage,
        refreshTrigger,
    ) { remoteState, skipCheck, launchPackage, _ ->
        resolveReadiness(remoteState, skipCheck, launchPackage)
    }.stateIn(
        scope = scope,
        started = SharingStarted.WhileSubscribed(5_000),
        initialValue = ShizukuReadiness(),
    )

    override val readinessIgnoringSkip: StateFlow<ShizukuReadiness> = combine(
        accessPort.state,
        appSettings.shizukuLaunchPackage,
        refreshTrigger,
    ) { remoteState, launchPackage, _ ->
        resolveReadiness(remoteState, skipCheck = false, launchPackage)
    }.stateIn(
        scope = scope,
        started = SharingStarted.WhileSubscribed(5_000),
        initialValue = ShizukuReadiness(),
    )

    override suspend fun resolveReadinessIgnoringSkip(): ShizukuReadiness =
        resolveReadiness(accessPort.refresh(), skipCheck = false, appSettings.shizukuLaunchPackage.value)

    init {
        ProcessLifecycleOwner.get().lifecycle.addObserver(this)
        // drop(1)：首值是启动时的当前后端，不该被当成"用户切了后端"而去解绑
        scope.launch {
            appSettings.startupBackend.drop(1).distinctUntilChanged().collect {
                // 绑定是按后端建的，换了后端不断开会连着错的特权进程
                servicePort.unbind()
                refresh()
            }
        }
        // 授权到手就把特权进程连上（无障碍模式在 App 进程内运行，不绑定特权进程）
        scope.launch {
            accessPort.state
                .map { it.configuredBackend to it.isGranted(it.configuredBackend) }
                .distinctUntilChanged()
                .filter { (backend, granted) -> backend != RemoteBackend.ACCESSIBILITY && granted }
                .collect { servicePort.bind() }
        }
        // 特权进程一上线就代授，省掉用户逐个点系统页；存活稳定后清零自动重连计数
        scope.launch {
            serviceConnected.filter { it }.collect {
                grantViaPrivileged(PrivilegedGrant.ALL)
                enableXiaomiAdbInputIfRoot()
                delay(10_000L)
                if (serviceState.value == PrivilegedServiceState.Connected) {
                    autoRebindStreak = 0
                }
            }
        }
        // 模拟器 adb / Shizuku 偶发抖动导致特权进程被动断开（Died）但 Shizuku 授权未变时，
        // distinctUntilChanged 不会再次触发 bind()；自动延迟自愈重连（带连续次数上限防崩溃死循环）。
        scope.launch {
            serviceState
                .filter { it == PrivilegedServiceState.Died }
                .collect {
                    if (AbiCompatibility.detectMissingX8664ForIoApp(appContext) != null) return@collect
                    if (autoRebindStreak >= MAX_AUTO_REBIND_STREAK) return@collect
                    delay(AUTO_REBIND_DELAY_MS)
                    if (serviceState.value != PrivilegedServiceState.Died) return@collect
                    val latest = accessPort.refresh()
                    val backend = latest.configuredBackend
                    if (backend != RemoteBackend.ACCESSIBILITY && latest.isGranted(backend)) {
                        autoRebindStreak += 1
                        lastAutoRebindAtMs = SystemClock.elapsedRealtime()
                        Timber.i("Privileged service died while %s still granted; auto-rebinding (#%d)", backend, autoRebindStreak)
                        runCatching { servicePort.bind() }
                            .onFailure { Timber.w(it, "Auto-rebind after Died failed") }
                    }
                }
        }
        // 无障碍可能被系统省电策略或用户中途关掉；Shizuku/Root 在线时定期补授，
        // 让用户永远不需要再去系统设置里手动开。已连上就跳过，正常路径下这里不会发任何 binder
        scope.launch {
            while (isActive) {
                delay(ACCESSIBILITY_REGRANT_INTERVAL_MS)
                if (accessPort.state.value.configuredBackend == RemoteBackend.ACCESSIBILITY) continue
                if (servicePort.serviceOrNull() == null) continue
                if (AccessibilityHelperService.isConnected.value) continue
                Timber.i("Accessibility service offline; re-granting via privileged backend")
                grantViaPrivileged(PrivilegedGrant.ACCESSIBILITY)
            }
        }
    }

    /**
     * 特权进程以 shell 跑，小米没开「USB 调试（安全设置）」时触控输入全被拦；Root 后端连上时直接开掉，
     * 定时任务也就不受影响。Shizuku 下 shell 写不了这几个属性，只能靠启动前提醒
     */
    private suspend fun enableXiaomiAdbInputIfRoot() {
        if (accessPort.state.value.configuredBackend != RemoteBackend.ROOT) return
        if (!XiaomiAdbInput.isRestricted()) return
        val enabled = MiuiAdbInputEnabler.enable()
        Timber.w("Xiaomi USB debugging (Security settings) is off and blocks shell input; enabled with root: %s", enabled)
    }

    /** 从 Shizuku 界面切回或模拟器后台恢复时主动刷新；若已授权却停留在 Died/Disconnected 则自动重连 */
    override fun onResume(owner: LifecycleOwner) {
        refresh()
        val cur = accessPort.state.value
        val backend = cur.configuredBackend
        val svc = serviceState.value
        val nowMs = SystemClock.elapsedRealtime()
        if (backend != RemoteBackend.ACCESSIBILITY &&
            cur.isGranted(backend) &&
            (svc == PrivilegedServiceState.Died || svc == PrivilegedServiceState.Disconnected) &&
            AbiCompatibility.detectMissingX8664ForIoApp(appContext) == null &&
            (nowMs - lastAutoRebindAtMs) >= RESUME_REBIND_COOLDOWN_MS
        ) {
            lastAutoRebindAtMs = nowMs
            Timber.i("onResume detected %s granted while service=%s; rebinding privileged service", backend, svc)
            runCatching { servicePort.bind() }
                .onFailure { Timber.w(it, "onResume rebind failed") }
        }
    }

    override fun refresh() {
        accessPort.refresh()
        _systemPermissions.value = readSystemPermissions()
        refreshTrigger.update { it + 1 }
    }

    /**
     * 权限卡上那行按钮的快路径：特权进程在线就地代授，不跳系统页
     *
     * 只认那一位授没授成——全集代授里别的位失败与这次点击无关
     */
    override suspend fun quickGrant(permission: SystemPermission): Boolean {
        val bit = permission.grantBit
        val granted = grantViaPrivileged(bit) ?: return false
        return granted and bit != 0
    }

    /**
     * 用特权身份给自己授权，返回特权进程报回的已授位；特权进程不在线返回 null
     *
     * 这是保活权限的主路径，首页那几个手点入口只是特权进程没起来时的兜底。
     * 走 shell/root 身份直接改 AppOps 与 deviceidle 白名单，用户看不到任何系统弹窗
     *
     * [requested] 上线那次是 [PrivilegedGrant.ALL] 全集（对齐 MaaMeow，不按运行模式挑），
     * [quickGrant] 传单个位
     */
    private suspend fun grantViaPrivileged(requested: Int): Int? {
        val granted = withContext(MaaDispatchers.IO) {
            runCatching {
                servicePort.serviceOrNull()?.grantPermissions(
                    appContext.packageName,
                    appContext.applicationInfo.uid,
                    requested,
                )
            }.onFailure { Timber.w(it, "Privileged permission grant failed") }.getOrNull()
        }
        Timber.i("Privileged grant result requested=%s granted=%s", requested, granted)
        // 无障碍是异步绑定的，代授返回成功不代表服务已经连上
        if (granted != null && granted and PrivilegedGrant.ACCESSIBILITY != 0) {
            withTimeoutOrNull(ACCESSIBILITY_BIND_TIMEOUT_MS.milliseconds) {
                AccessibilityHelperService.isConnected.first { it }
            } ?: Timber.w("Accessibility service did not connect within timeout after grant")
        }
        refresh()
        return granted
    }

    /** 这两项没有变更回调，只能在 onResume 与手动 refresh 时重读 */
    private fun readSystemPermissions() = SystemPermissionState(
        notification = SystemPermissionRequester.isGranted(appContext, SystemPermission.Notification),
        batteryWhitelist = SystemPermissionRequester.isGranted(
            appContext,
            SystemPermission.BatteryWhitelist,
        ),
        overlay = SystemPermissionRequester.isGranted(appContext, SystemPermission.Overlay),
        storage = SystemPermissionRequester.isGranted(appContext, SystemPermission.Storage),
        accessibility = SystemPermissionRequester.isGranted(appContext, SystemPermission.Accessibility),
    )

    override suspend fun requestRemoteAccess(): Boolean {
        val current = accessPort.refresh()
        if (current.isGranted(current.configuredBackend)) return true
        _isGranting.value = true
        return try {
            accessPort.request(current.configuredBackend)
        } finally {
            _isGranting.value = false
            refresh()
        }
    }

    /**
     * 手动拉起特权进程
     *
     * 自动路径（授权到手即 bind）覆盖不了两种情况：特权进程崩过一次，或用户在系统里
     * 撤掉又重新给了授权。那时状态卡在 Died/Disconnected，没有这个入口就只能重启 app
     */
    override suspend fun bindService(): ServiceBindResult {
        if (serviceState.value == PrivilegedServiceState.Connected) return ServiceBindResult.AlreadyConnected
        val current = accessPort.refresh()
        val backend = current.configuredBackend
        if (!current.isAvailable(backend)) return ServiceBindResult.BackendUnavailable(backend)
        if (!current.isGranted(backend) && !requestRemoteAccess()) {
            return ServiceBindResult.AuthRejected(backend)
        }
        return runCatching { servicePort.bind() }
            .fold(
                onSuccess = { ServiceBindResult.Started },
                onFailure = {
                    Timber.e(it, "Failed to bind privileged process manually")
                    ServiceBindResult.Failed(uiTextFromFramework(it.message))
                },
            )
    }

    override fun unbindService() = servicePort.unbind()

    override suspend fun setBackend(backend: RemoteBackend) {
        if (appSettings.startupBackend.value == backend) return
        appSettings.setStartupBackend(backend)
        // 无障碍后端仅支持前台主屏模式，切换时自动回退
        if (backend == RemoteBackend.ACCESSIBILITY) {
            appSettings.setRunMode(com.aliothmoon.maafw.domain.RunMode.FOREGROUND)
        }
    }

    override suspend fun skipShizukuCheck() {
        appSettings.setSkipShizukuCheck(true)
    }

    private suspend fun resolveReadiness(
        remoteState: RemoteAccessState,
        skipCheck: Boolean,
        launchPackage: String,
    ): ShizukuReadiness {
        val stage = when {
            // 已跳过就不再付 checkStatus 那次 IPC 的代价
            skipCheck -> ShizukuReadinessStage.Ready
            remoteState.configuredBackend != RemoteBackend.SHIZUKU -> ShizukuReadinessStage.Ready
            remoteState.shizukuGranted -> ShizukuReadinessStage.Ready
            remoteState.shizukuAvailable -> ShizukuReadinessStage.NeedAuth
            else -> when (
                withContext(MaaDispatchers.IO) {
                    ShizukuInstallHelper.checkStatus(appContext, launchPackage)
                }
            ) {
                // Sui 的服务已在，只差授权；它拉起的特权进程同样降到 shell，没有兼容性可告知
                ShizukuInstallHelper.Status.SuiAvailable -> ShizukuReadinessStage.NeedAuth
                ShizukuInstallHelper.Status.NotRunning -> ShizukuReadinessStage.NotRunning
                ShizukuInstallHelper.Status.Ready -> ShizukuReadinessStage.NeedAuth
                ShizukuInstallHelper.Status.NotInstalled -> ShizukuReadinessStage.NotInstalled
            }
        }
        return ShizukuReadiness(stage = stage, canSwitchToRoot = remoteState.rootAvailable)
    }

    private companion object {
        /** 系统绑定无障碍服务是异步的，3 秒等不到就当没连上，不卡住授权流程 */
        const val ACCESSIBILITY_BIND_TIMEOUT_MS = 3_000L

        /** 无障碍掉线后的补授间隔；已连上时直接跳过，不产生任何 binder 调用 */
        const val ACCESSIBILITY_REGRANT_INTERVAL_MS = 60_000L
        const val AUTO_REBIND_DELAY_MS = 1_500L
        const val RESUME_REBIND_COOLDOWN_MS = 3_000L
        const val MAX_AUTO_REBIND_STREAK = 2
    }
}

