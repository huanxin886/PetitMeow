package com.aliothmoon.maafw.privileged

import android.app.AlarmManager
import android.content.Context
import android.os.Build
import android.os.SystemClock
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ProcessLifecycleOwner
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.util.ColorOsPermissionMonitor
import com.aliothmoon.maafw.util.AbiCompatibility
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.drop
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.flatMapLatest
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import kotlin.time.Duration.Companion.milliseconds

/**
 * 提权授权的唯一入口：状态汇总、发起授权、切后端（AUTH-01）。
 *
 * 代授集合固定为 [PrivilegedGrant.ALL] 全集，不按运行模式挑：用不上的位代授是空操作，
 * 少授反而会在用户切模式时漏掉某一项。
 *
 * [RemoteAccessPort] 只汇总后端可用性与授权，不感知持久化；
 * 后端存在哪、什么时候刷新、授权后要不要绑定，以及并发点击去重与单次绑定守卫，都由这一层统一协调。
 */
class PermissionManager internal constructor(
    context: Context,
    private val appSettings: AppSettingsManager,
    private val servicePort: PrivilegedServicePort,
    private val accessPort: RemoteAccessPort,
    coroutineScope: CoroutineScope,
    observeProcessLifecycle: Boolean,
    private val clockMs: () -> Long,
    private val readSystemPermissionsFn: () -> SystemPermissionState,
    private val abiBlockedFn: () -> Boolean,
    private val autoConnect: AutoConnectGate = AutoConnectGate().apply { open() },
) : PermissionGateway, DefaultLifecycleObserver {

    constructor(
        context: Context,
        appSettings: AppSettingsManager,
        servicePort: PrivilegedServicePort,
        accessPort: RemoteAccessPort,
        autoConnect: AutoConnectGate = AutoConnectGate().apply { open() },
    ) : this(
        context = context,
        appSettings = appSettings,
        servicePort = servicePort,
        accessPort = accessPort,
        coroutineScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate),
        observeProcessLifecycle = true,
        clockMs = { SystemClock.elapsedRealtime() },
        readSystemPermissionsFn = { readSystemPermissionsFrom(context.applicationContext) },
        abiBlockedFn = { AbiCompatibility.detectMissingX8664ForIoApp(context.applicationContext) != null },
        autoConnect = autoConnect,
    )

    private val appContext = context.applicationContext
    private val scope = coroutineScope

    private val _isGranting = MutableStateFlow(false)
    override val isGranting: StateFlow<Boolean> = _isGranting.asStateFlow()

    override val state: StateFlow<RemoteAccessState> = accessPort.state

    override val serviceState: StateFlow<PrivilegedServiceState> = servicePort.serviceState

    /**
     * 看门狗状态：service 连上时 2s 轮询 RemoteService.watchdogState()，断开回 IDLE。
     * flatMapLatest 随连接态切换——断开即停轮询，避免空转。
     *
     * 每轮现取服务面而不是扣住连上那一刻的 binder：binder 死了 serviceOrNull 即 null，
     * 轮询当场收摊，不必等连接态那条流转过来。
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

    private val _systemPermissions = MutableStateFlow(readSystemPermissionsFn())
    override val systemPermissions: StateFlow<SystemPermissionState> = _systemPermissions.asStateFlow()

    private val refreshTrigger = MutableStateFlow(0)

    // 单飞授权锁：保证并发重复点击合并为同一 attempt，且仅在活跃请求真正结束后才复位 isGranting
    private val grantLock = Any()
    private var inFlightGrant: CompletableDeferred<Boolean>? = null
    private var inFlightAttemptId: String? = null
    private var pendingRecoveryAttemptId: String? = null
    private var pendingRecoveryBackend: RemoteBackend? = null

    // 单次绑定守卫：消除「accessPort.state 收集器」与「onResume 前台复查 / 迟到回调」之间的双 bind() 竞态
    private val bindDispatchLock = Any()
    private var bindDispatchedForCurrentGrant: Boolean = false
    private var lastDispatchedBackend: RemoteBackend? = null

    @Volatile
    private var lastAutoRebindAtMs: Long = 0L

    @Volatile
    private var autoRebindStreak: Int = 0

    @Volatile
    private var accessibilityRegrantAttempts: Int = 0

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
        if (observeProcessLifecycle) {
            ProcessLifecycleOwner.get().lifecycle.addObserver(this)
        }
        // drop(1)：首值是启动时的当前后端，不该被当成"用户切了后端"而去解绑
        scope.launch {
            appSettings.startupBackend.drop(1).distinctUntilChanged().collect { backend ->
                if (backend != RemoteBackend.ACCESSIBILITY) {
                    // 离开无障碍后端时彻底释放待机保活的 MediaProjection，使 RunForegroundService 同步退出
                    ScreenCaptureSession.stopCapture(clearConsent = true)
                }
                resetBindDispatchGuard()
                // 绑定是按后端建的，换了后端不断开会连着错的特权进程
                servicePort.unbind()
                refresh()
            }
        }
        // 云手机 Root 保权开关切换后，仅在当前使用 ROOT 后端时重建特权进程使其以新 uid 模式启动
        scope.launch {
            appSettings.preserveRootPrivilege.drop(1).distinctUntilChanged().collect {
                if (appSettings.startupBackend.value == RemoteBackend.ROOT) {
                    resetBindDispatchGuard()
                    servicePort.unbind()
                    refresh()
                }
            }
        }
        // 实验性虚拟屏防降帧焦点增强开关变更后，特权后端重建进程使新 flagTier 立即生效（零 AIDL 变更）
        scope.launch {
            appSettings.virtualDisplayFocusBoost.drop(1).distinctUntilChanged().collect {
                if (appSettings.startupBackend.value != RemoteBackend.ACCESSIBILITY) {
                    resetBindDispatchGuard()
                    servicePort.unbind()
                    refresh()
                }
            }
        }
        // 授权状态变化：撤权/换后端时重置绑定守卫；获权时等自动连接闸门打开再经统一单次守卫触发绑定，
        // 避免巡检 Job 冷启动白白拉起特权进程，也避免与 onResume 重复 bind
        scope.launch {
            autoConnect.isOpen.first { it }
            accessPort.state
                .map { it.configuredBackend to it.isGranted(it.configuredBackend) }
                .distinctUntilChanged()
                .collect { (backend, granted) ->
                    if (!granted || backend == RemoteBackend.ACCESSIBILITY) {
                        resetBindDispatchGuard(onlyIfBackendChangedTo = if (!granted) null else backend)
                    } else {
                        dispatchBindOnce(backend = backend, reason = "auth_state_granted")
                    }
                }
        }
        // 特权进程一上线就代授，省掉用户逐个点系统页；存活稳定后清零自动重连计数（collectLatest 防止重连被旧 10s 休眠阻塞）
        scope.launch {
            serviceConnected.filter { it }.collectLatest {
                accessibilityRegrantAttempts = 0
                grantViaPrivileged(PrivilegedGrant.ALL)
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
                    resetBindDispatchGuard()
                    if (abiBlockedFn()) return@collect
                    if (autoRebindStreak >= MAX_AUTO_REBIND_STREAK) return@collect
                    delay(AUTO_REBIND_DELAY_MS)
                    if (serviceState.value != PrivilegedServiceState.Died) return@collect
                    val latest = accessPort.refresh()
                    val backend = latest.configuredBackend
                    if (backend != RemoteBackend.ACCESSIBILITY && latest.isGranted(backend)) {
                        autoRebindStreak += 1
                        lastAutoRebindAtMs = clockMs()
                        Timber.i("Privileged service died while %s still granted; auto-rebinding (#%d)", backend, autoRebindStreak)
                        dispatchBindOnce(backend = backend, reason = "died_auto_rebind")
                    }
                }
        }
        // 无障碍可能被系统省电策略中途关掉；Shizuku/Root 在线时最多静默补授 2 次（带退避），
        // 避免无上限每 60 秒反复删写 ENABLED_ACCESSIBILITY_SERVICES 触发系统/HyperOS 频繁弹窗骚扰。
        scope.launch {
            while (isActive) {
                val intervalMs = if (accessibilityRegrantAttempts == 0) {
                    ACCESSIBILITY_REGRANT_INTERVAL_MS
                } else {
                    ACCESSIBILITY_REGRANT_BACKOFF_MS
                }
                delay(intervalMs)
                if (accessPort.state.value.configuredBackend == RemoteBackend.ACCESSIBILITY) continue
                if (servicePort.serviceOrNull() == null) continue
                if (AccessibilityHelperService.isConnected.value) {
                    accessibilityRegrantAttempts = 0
                    continue
                }
                if (accessibilityRegrantAttempts >= MAX_ACCESSIBILITY_REGRANT_ATTEMPTS) continue
                accessibilityRegrantAttempts += 1
                Timber.i(
                    "Accessibility service offline; silent re-grant attempt #%d via privileged backend",
                    accessibilityRegrantAttempts,
                )
                grantViaPrivileged(PrivilegedGrant.ACCESSIBILITY)
                if (AccessibilityHelperService.isConnected.value) {
                    accessibilityRegrantAttempts = 0
                }
            }
        }
    }

    /**
     * 上游 ef25bedc：不再于特权连接时静默改写 persist.security.adbinput 并杀安全中心，
     * 改为仅在用户于启动前确认弹窗主动点击「用 Root 开启」时触发。
     */
    override suspend fun enableXiaomiAdbInput(): Boolean {
        if (accessPort.state.value.configuredBackend != RemoteBackend.ROOT) return false
        val enabled = MiuiAdbInputEnabler.enable()
        Timber.w("Xiaomi USB debugging (Security settings) enable requested with root: %s", enabled)
        return enabled
    }

    override fun onStart(owner: LifecycleOwner) {
        autoConnect.open()
    }

    /**
     * 从 Shizuku 界面切回或后台恢复时主动复查授权与连接态（AUTH-01）。
     * 若先前授权回调丢失但前台复查已获权：保留恢复事件，并与 state 流收集器共享单次绑定守卫，确保仅绑定一次。
     */
    override fun onResume(owner: LifecycleOwner) {
        val prevState = accessPort.state.value
        val prevBackend = prevState.configuredBackend
        val wasGranted = prevState.isGranted(prevBackend)

        val cur = accessPort.refresh()
        _systemPermissions.value = readSystemPermissionsFn()
        refreshTrigger.update { it + 1 }

        val backend = cur.configuredBackend
        val nowGranted = cur.isGranted(backend)
        val svc = serviceState.value
        val (trackedAttemptId, hadPendingRecovery) = synchronized(grantLock) {
            val activeOrPending = inFlightAttemptId ?: pendingRecoveryAttemptId
            val pendingMatches = (inFlightAttemptId != null) ||
                (pendingRecoveryAttemptId != null && (pendingRecoveryBackend == null || pendingRecoveryBackend == backend))
            activeOrPending to pendingMatches
        }

        val recheckEvent = ServiceBootLogger.record(
            source = "auth",
            stage = "auth",
            event = "auth_foreground_recheck",
            attemptId = trackedAttemptId,
            outcome = if (nowGranted) "SUCCEEDED" else "FAILED",
            evidence = mapOf(
                "backend" to backend.name,
                "wasGranted" to wasGranted.toString(),
                "nowGranted" to nowGranted.toString(),
                "available" to cur.isAvailable(backend).toString(),
                "serviceState" to svc.name,
            ),
        )

        if (backend == RemoteBackend.ACCESSIBILITY || !nowGranted) {
            return
        }

        if (!wasGranted || hadPendingRecovery) {
            val previousAttemptId = synchronized(grantLock) {
                val prev = pendingRecoveryAttemptId ?: inFlightAttemptId
                pendingRecoveryAttemptId = null
                pendingRecoveryBackend = null
                prev
            }
            val recoveryAttemptId = previousAttemptId ?: ServiceBootLogger.nextAttemptId("auth")
            val recoveryEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_recovered",
                attemptId = recoveryAttemptId,
                outcome = "RECOVERED",
                errorCode = if (previousAttemptId != null) AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT else null,
                causeEventId = recheckEvent.eventId,
                evidence = buildMap {
                    put("backend", backend.name)
                    put("recoveryTrigger", "foreground_recheck")
                    put("wasGranted", wasGranted.toString())
                    if (previousAttemptId != null) put("previousAttemptId", previousAttemptId)
                },
                critical = true,
            )
            ServiceBootLogger.publishAuthAttempt(
                AuthAttemptResult(
                    attemptId = recoveryAttemptId,
                    backend = backend,
                    granted = true,
                    outcome = AuthAttemptOutcome.RECOVERED_ON_FOREGROUND,
                    errorCode = if (previousAttemptId != null) AuthAndPiErrorCodes.AUTH_CALLBACK_TIMEOUT else null,
                    recovered = true,
                    eventId = recoveryEvent.eventId,
                ),
            )
            if (!abiBlockedFn()) {
                dispatchBindOnce(
                    backend = backend,
                    reason = "foreground_recheck_recovery",
                    attemptId = recoveryAttemptId,
                )
            }
            return
        }

        val nowMs = clockMs()
        if ((svc == PrivilegedServiceState.Died || svc == PrivilegedServiceState.Disconnected) &&
            !abiBlockedFn() &&
            (nowMs - lastAutoRebindAtMs) >= RESUME_REBIND_COOLDOWN_MS
        ) {
            Timber.i("onResume detected %s granted while service=%s; rebinding privileged service", backend, svc)
            dispatchBindOnce(backend = backend, reason = "foreground_resume_rebind")
        }
    }

    override fun refresh() {
        accessPort.refresh()
        _systemPermissions.value = readSystemPermissionsFn()
        refreshTrigger.update { it + 1 }
    }

    /**
     * 权限卡上那行按钮的快路径：特权进程在线就地代授，不跳系统页。
     * 仅当特权进程回报该位成功且刷新后的系统权限实测生效时返回 true；
     * 特权未就绪或代授未真生效时返回 false，由调用方安全回退至系统权限页。
     */
    override suspend fun quickGrant(permission: SystemPermission): Boolean {
        if (permission == SystemPermission.Accessibility) {
            accessibilityRegrantAttempts = 0
        }
        val bit = permission.grantBit
        val granted = grantViaPrivileged(bit) ?: return false
        return (granted and bit != 0) && _systemPermissions.value.isGranted(permission)
    }

    /**
     * 用特权身份给自己授权，返回特权进程报回的已授位；特权进程不在线返回 null。
     */
    private suspend fun grantViaPrivileged(requested: Int): Int? {
        logColorOsPermissionMonitorStatus()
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

    /** ColorOS 权限监控开启时会拦截 shell 授权限与 AppOps，代授前仅记本地英文诊断日志便于排查 */
    private suspend fun logColorOsPermissionMonitorStatus() {
        val monitor = ColorOsPermissionMonitorProbe.detect(
            backend = accessPort.state.value.configuredBackend,
        )
        if (monitor.source == ColorOsPermissionMonitor.Source.NON_COLOROS) return
        if (monitor.isRestricted) {
            Timber.w(
                "ColorOS permission monitor is enabled; shell permission grant and AppOps may be blocked (source=%s, prop=%s)",
                monitor.source,
                monitor.rawProp,
            )
        } else {
            Timber.i(
                "ColorOS permission monitor check passed (source=%s, prop=%s)",
                monitor.source,
                monitor.rawProp,
            )
        }
    }

    override suspend fun requestRemoteAccess(): Boolean {
        val current = accessPort.refresh()
        val backend = current.configuredBackend
        if (current.isGranted(backend)) {
            synchronized(grantLock) {
                pendingRecoveryAttemptId = null
                pendingRecoveryBackend = null
            }
            return true
        }

        val existingDeferred: CompletableDeferred<Boolean>?
        val existingAttemptId: String?
        val myDeferred: CompletableDeferred<Boolean>?
        val myAttemptId: String?
        synchronized(grantLock) {
            val active = inFlightGrant
            if (active != null && !active.isCompleted) {
                existingDeferred = active
                existingAttemptId = inFlightAttemptId
                myDeferred = null
                myAttemptId = null
            } else {
                val created = CompletableDeferred<Boolean>()
                val attemptId = ServiceBootLogger.nextAttemptId("auth")
                inFlightGrant = created
                inFlightAttemptId = attemptId
                existingDeferred = null
                existingAttemptId = null
                myDeferred = created
                myAttemptId = attemptId
                _isGranting.value = true
            }
        }

        if (existingDeferred != null) {
            ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_deduped",
                attemptId = existingAttemptId,
                outcome = "SKIPPED",
                evidence = mapOf(
                    "backend" to backend.name,
                    "layer" to "permission_manager",
                ),
            )
            return existingDeferred.await()
        }

        val activeDeferred = myDeferred!!
        val attemptId = myAttemptId!!
        var grantedResult = false
        try {
            val detailedResult: AuthAttemptResult? = if (accessPort === RemoteAccessCoordinator) {
                RemoteAccessCoordinator.requestDetailed(backend, attemptId = attemptId)
            } else {
                val ok = accessPort.request(backend)
                val refreshed = accessPort.refresh()
                val effectiveOk = ok && refreshed.isGranted(backend)
                val errCode = when {
                    effectiveOk -> null
                    !refreshed.isAvailable(backend) && backend == RemoteBackend.SHIZUKU ->
                        AuthAndPiErrorCodes.AUTH_BINDER_PENDING
                    !refreshed.isAvailable(backend) -> AuthAndPiErrorCodes.AUTH_BACKEND_UNAVAILABLE
                    else -> AuthAndPiErrorCodes.AUTH_DENIED
                }
                val endEvent = ServiceBootLogger.record(
                    source = "auth",
                    stage = "auth",
                    event = "auth_ended",
                    attemptId = attemptId,
                    outcome = if (effectiveOk) "SUCCEEDED" else "FAILED",
                    errorCode = errCode,
                    evidence = mapOf("backend" to backend.name),
                    critical = true,
                )
                AuthAttemptResult(
                    attemptId = attemptId,
                    backend = backend,
                    granted = effectiveOk,
                    outcome = when {
                        effectiveOk -> AuthAttemptOutcome.GRANTED
                        errCode == AuthAndPiErrorCodes.AUTH_BINDER_PENDING -> AuthAttemptOutcome.BINDER_PENDING
                        errCode == AuthAndPiErrorCodes.AUTH_BACKEND_UNAVAILABLE -> AuthAttemptOutcome.BACKEND_UNAVAILABLE
                        else -> AuthAttemptOutcome.DENIED
                    },
                    errorCode = errCode,
                    eventId = endEvent.eventId,
                ).also(ServiceBootLogger::publishAuthAttempt)
            }

            grantedResult = detailedResult?.granted == true
            val effectiveAttemptId = detailedResult?.attemptId ?: attemptId
            synchronized(grantLock) {
                if (grantedResult) {
                    pendingRecoveryAttemptId = null
                    pendingRecoveryBackend = null
                } else {
                    pendingRecoveryAttemptId = effectiveAttemptId
                    pendingRecoveryBackend = backend
                }
            }
            activeDeferred.complete(grantedResult)
            return grantedResult
        } catch (e: CancellationException) {
            activeDeferred.complete(false)
            throw e
        } catch (e: Throwable) {
            Timber.e(e, "requestRemoteAccess failed unexpectedly")
            val errEvent = ServiceBootLogger.record(
                source = "auth",
                stage = "auth",
                event = "auth_ended",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                evidence = mapOf(
                    "backend" to backend.name,
                    "exception" to e.javaClass.simpleName,
                ),
                critical = true,
            )
            ServiceBootLogger.publishAuthAttempt(
                AuthAttemptResult(
                    attemptId = attemptId,
                    backend = backend,
                    granted = false,
                    outcome = AuthAttemptOutcome.REQUEST_ERROR,
                    errorCode = AuthAndPiErrorCodes.AUTH_REQUEST_ERROR,
                    eventId = errEvent.eventId,
                ),
            )
            synchronized(grantLock) {
                pendingRecoveryAttemptId = attemptId
                pendingRecoveryBackend = backend
            }
            activeDeferred.complete(false)
            return false
        } finally {
            synchronized(grantLock) {
                if (inFlightGrant === activeDeferred) {
                    inFlightGrant = null
                    inFlightAttemptId = null
                    _isGranting.value = false
                }
            }
            refresh()
        }
    }

    /**
     * 手动拉起特权进程。
     *
     * 自动路径（授权到手即 bind）覆盖不了两种情况：特权进程崩过一次，或用户在系统里
     * 撤掉又重新给了授权。那时状态卡在 Died/Disconnected，没有这个入口就只能重启 app。
     */
    override suspend fun bindService(): ServiceBindResult {
        if (serviceState.value == PrivilegedServiceState.Connected) return ServiceBindResult.AlreadyConnected
        val current = accessPort.refresh()
        val backend = current.configuredBackend
        if (!current.isAvailable(backend)) return ServiceBindResult.BackendUnavailable(backend)
        if (!current.isGranted(backend) && !requestRemoteAccess()) {
            return ServiceBindResult.AuthRejected(backend)
        }
        return runCatching {
            val dispatched = dispatchBindOnce(backend = backend, reason = "manual_bind", force = true)
            if (!dispatched && serviceState.value == PrivilegedServiceState.Connected) {
                return ServiceBindResult.AlreadyConnected
            }
        }.fold(
            onSuccess = { ServiceBindResult.Started },
            onFailure = {
                Timber.e(it, "Failed to bind privileged process manually")
                ServiceBindResult.Failed(uiTextFromFramework(it.message))
            },
        )
    }

    override fun unbindService() {
        resetBindDispatchGuard()
        servicePort.unbind()
    }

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

    private fun dispatchBindOnce(
        backend: RemoteBackend,
        reason: String,
        attemptId: String? = null,
        force: Boolean = false,
    ): Boolean {
        if (backend == RemoteBackend.ACCESSIBILITY) return false

        val skipCause: String? = synchronized(bindDispatchLock) {
            val svc = serviceState.value
            when {
                svc == PrivilegedServiceState.Connected || svc == PrivilegedServiceState.Connecting ->
                    "service_${svc.name.lowercase()}"
                bindDispatchedForCurrentGrant &&
                    lastDispatchedBackend == backend &&
                    reason != "manual_bind" &&
                    reason != "died_auto_rebind" ->
                    "already_dispatched_for_grant"
                else -> {
                    bindDispatchedForCurrentGrant = true
                    lastDispatchedBackend = backend
                    lastAutoRebindAtMs = clockMs()
                    null
                }
            }
        }

        if (skipCause != null) {
            ServiceBootLogger.record(
                source = "service_bind",
                stage = "service_bind",
                event = "bind_skipped",
                attemptId = attemptId,
                outcome = "SKIPPED",
                evidence = mapOf(
                    "backend" to backend.name,
                    "reason" to reason,
                    "skipCause" to skipCause,
                ),
            )
            return false
        }

        ServiceBootLogger.record(
            source = "service_bind",
            stage = "service_bind",
            event = "bind_requested",
            attemptId = attemptId,
            outcome = "STARTED",
            evidence = mapOf(
                "backend" to backend.name,
                "reason" to reason,
            ),
            critical = true,
        )
        return try {
            servicePort.bind(force = force)
            true
        } catch (e: Throwable) {
            resetBindDispatchGuard()
            ServiceBootLogger.record(
                source = "service_bind",
                stage = "service_bind",
                event = "bind_dispatch_failed",
                attemptId = attemptId,
                outcome = "FAILED",
                errorCode = AuthAndPiErrorCodes.SERVICE_BIND_ERROR,
                evidence = mapOf(
                    "backend" to backend.name,
                    "reason" to reason,
                    "exception" to e.javaClass.simpleName,
                ),
                critical = true,
            )
            throw e
        }
    }

    private fun resetBindDispatchGuard(onlyIfBackendChangedTo: RemoteBackend? = null) {
        synchronized(bindDispatchLock) {
            if (onlyIfBackendChangedTo == null || lastDispatchedBackend != onlyIfBackendChangedTo) {
                bindDispatchedForCurrentGrant = false
                lastDispatchedBackend = null
            }
        }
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

        /** 无障碍掉线后的首次补授间隔；已连上时直接跳过，不产生任何 binder 调用 */
        const val ACCESSIBILITY_REGRANT_INTERVAL_MS = 60_000L
        /** 首次补授未连上时的退避间隔，避免每分钟重复刺激系统无障碍弹窗 */
        const val ACCESSIBILITY_REGRANT_BACKOFF_MS = 180_000L
        /** 连续静默补授无障碍的上限，超限后暂停后台轮询直至特权重连或手动触发 */
        const val MAX_ACCESSIBILITY_REGRANT_ATTEMPTS = 2
        const val AUTO_REBIND_DELAY_MS = 1_500L
        const val RESUME_REBIND_COOLDOWN_MS = 3_000L
        const val MAX_AUTO_REBIND_STREAK = 2

        /** 这些没有变更回调，只能在 onResume 与手动 refresh 时重读 */
        fun readSystemPermissionsFrom(appContext: Context) = SystemPermissionState(
            notification = SystemPermissionRequester.isGranted(appContext, SystemPermission.Notification),
            batteryWhitelist = SystemPermissionRequester.isGranted(
                appContext,
                SystemPermission.BatteryWhitelist,
            ),
            overlay = SystemPermissionRequester.isGranted(appContext, SystemPermission.Overlay),
            storage = SystemPermissionRequester.isGranted(appContext, SystemPermission.Storage),
            accessibility = SystemPermissionRequester.isGranted(appContext, SystemPermission.Accessibility),
            exactAlarm = Build.VERSION.SDK_INT < Build.VERSION_CODES.S ||
                appContext.getSystemService(AlarmManager::class.java)?.canScheduleExactAlarms() == true,
        )
    }
}
