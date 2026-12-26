package com.aliothmoon.maafw.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import android.os.SystemClock
import android.service.notification.StatusBarNotification
import android.widget.Toast
import androidx.core.app.NotificationCompat
import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.MainActivity
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.di.AppCoroutineScope
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.RunProgressSnapshot
import com.aliothmoon.maafw.notification.RunProgressSnapshots
import com.aliothmoon.maafw.notification.live.LiveBackend
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import com.aliothmoon.maafw.notification.live.LiveCapabilityProbe
import com.aliothmoon.maafw.notification.live.RunNotificationContent
import com.aliothmoon.maafw.notification.live.RunNotificationFactory
import com.aliothmoon.maafw.notification.live.XmsfNetworkGate
import com.aliothmoon.maafw.notification.stringRes
import com.aliothmoon.maafw.runner.FocusChannel
import com.aliothmoon.maafw.runner.FocusDispatcher
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.runner.focusPlainText
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.settings.AppSettingsManager
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import org.koin.android.ext.android.inject
import org.koin.core.qualifier.named
import timber.log.Timber
import java.util.concurrent.atomic.AtomicReference

/**
 * 执行期间把 app 进程钉成前台
 *
 * 不是为了显示进度——是为了活着：app 进程一死，特权进程的看门狗随即自杀并释放虚拟屏，
 * 表现成「任务跑一半自己停了」。实测 MIUI 的 ProcessManager 会对 Adj=905 的空进程
 * 直接 force-stop（`SwipeUpClean: force-stop <pkg> Adj=905`），前台服务是唯一挡得住的一层
 *
 * 同一条通知顺带当运行通知：进度来自 [RunnerState]，状态句来自 [RunLogRecorder.liveUpdateStatus]，
 * 按用户选的展示方式（超级岛 / 实时更新 / 标准通知栏）由 [RunNotificationFactory] 拼。
 * 超级岛要先经 [XmsfNetworkGate] 断开小米推送的联网再发，拿到闸门前按标准通知栏发，免得被云端鉴权撤岛
 *
 * 只提供 [start] 不提供外部 stop：`startForegroundService` 之后若 `stopService` 抢在
 * onCreate 之前到达，系统会因 startForeground 未调用直接杀进程。终态退出由本服务自己
 * 观察 [RunnerPort.state] 完成
 */
class RunForegroundService : Service() {

    private val runnerPort: RunnerPort by inject()
    private val focusDispatcher: FocusDispatcher by inject()
    private val recorder: RunLogRecorder by inject()
    private val appSettings: AppSettingsManager by inject()
    private val liveProbe: LiveCapabilityProbe by inject()
    private val notificationFactory: RunNotificationFactory by inject()
    private val xmsfGate: XmsfNetworkGate by inject()
    private val appScope: CoroutineScope by inject(named<AppCoroutineScope>())

    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main)
    private var observeJob: Job? = null

    /** 通知刷新节流的上次落点；MaaFramework 的进度回调能一秒来好几条 */
    private var lastUpdateAt = 0L

    private var focusChannelReady = false
    private var focusNotificationSeq = 0

    /** startForeground 被系统拒绝后本实例已 stopSelf，排队中的 start 不再重试 */
    private var foregroundDenied = false

    /** 超级岛：断网闸门是否已拿到；拿到之前按标准通知栏发 */
    private val islandReady = MutableStateFlow(false)
    private var islandGateJob: Job? = null

    /** 超级岛：本轮是否已浮出过一次，之后的刷新不再浮 */
    private var islandFloated = false
    private var lastStartId: Int = 0

    private var safetyChannelReady = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        handleCreateInstance(this)
        notificationFactory.ensureChannels()
        // 必须先 startForeground 再判终态：慢一步就是 ForegroundServiceDidNotStartInTimeException
        val initial = runnerPort.state.value
        val handshake = hasPendingMediaProjectionHandshake()
        val keepAlive = shouldKeepForegroundServiceAlive(
            isShuttingDown = AppShutdownCoordinator.isShuttingDown,
            runnerBusy = initial.phase.isBusy,
            startupBackend = appSettings.startupBackend.value,
            hasActiveMediaProjection = ScreenCaptureSession.hasActiveProjection(),
            mediaProjectionHandshakeActive = handshake,
            needsMediaProjectionFgs = ScreenCaptureSession.needsMediaProjectionFgs(),
        )
        val forcePlain = AppShutdownCoordinator.isShuttingDown || !initial.phase.isBusy
        if (!startAsForeground(
                buildNotification(initial, recorder.liveUpdateStatus.value, recorder.authoritativeSnapshot.value, forcePlain = forcePlain),
                explicitMediaProjectionRequest = handshake,
            )
        ) return
        if (!keepAlive) {
            stopNow()
            return
        }
        observe()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        lastStartId = startId
        if (foregroundDenied) return START_NOT_STICKY
        val explicitMp = intent?.getBooleanExtra(EXTRA_REQUIRE_MEDIA_PROJECTION, false) == true
        if (explicitMp && ScreenCaptureSession.needsMediaProjectionFgs()) {
            pendingMediaProjectionStartUntilMs =
                SystemClock.elapsedRealtime() + MEDIA_PROJECTION_HANDSHAKE_GRACE_MS
        }
        // 系统可能只走 onStartCommand；FGS 提升要在这里再保一次，哪怕是终态/残余认领也不能省掉 startForeground
        val snapshot = runnerPort.state.value
        val handshake = explicitMp || hasPendingMediaProjectionHandshake()
        val keepAlive = shouldKeepForegroundServiceAlive(
            isShuttingDown = AppShutdownCoordinator.isShuttingDown,
            runnerBusy = snapshot.phase.isBusy,
            startupBackend = appSettings.startupBackend.value,
            hasActiveMediaProjection = ScreenCaptureSession.hasActiveProjection(),
            mediaProjectionHandshakeActive = handshake,
            needsMediaProjectionFgs = ScreenCaptureSession.needsMediaProjectionFgs(),
        )
        val forcePlain = AppShutdownCoordinator.isShuttingDown || !snapshot.phase.isBusy
        if (!startAsForeground(
                buildNotification(snapshot, recorder.liveUpdateStatus.value, recorder.authoritativeSnapshot.value, forcePlain = forcePlain),
                explicitMediaProjectionRequest = handshake,
            )
        ) {
            return START_NOT_STICKY
        }
        if (!keepAlive) {
            stopNow()
        } else {
            observe()
        }
        return START_NOT_STICKY
    }

    override fun onTaskRemoved(rootIntent: Intent?) {
        if (AppShutdownCoordinator.isProgrammaticCollapseActive) {
            Timber.i("RunForegroundService: ignoring onTaskRemoved during programmatic collapse")
            super.onTaskRemoved(rootIntent)
            return
        }
        Timber.i("RunForegroundService: task removed, initiating graceful shutdown")
        AppShutdownCoordinator.shutdownForTaskRemoved("run_fgs_task_removed")
        stopNow()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        // 先停本实例自有协程与闸门引用计数，免得撤完又发一条
        observeJob?.cancel()
        observeJob = null
        serviceScope.cancel()
        releaseIslandGate()
        // 重绑交错时旧实例的延迟 onDestroy 绝不可清除新实例的全局活跃态、急停监听与共享通知栏 ID
        handleDestroyInstance(this) {
            detachSafetyGuards()
            clearProgressNotification()
        }
        super.onDestroy()
    }

    private fun observe() {
        syncEmergencyStopGuard(appSettings.volumeKeyEmergencyStop.value)
        if (observeJob?.isActive == true) return
        observeJob = serviceScope.launch {
            launch { observeProgress() }
            launch { observeFocusNotifications() }
            launch { observeVolumeKeyEmergencyStop() }
        }
    }

    /** 实时跟随音量键急停设置：关闭时立即卸载监听让无障碍服务撤回按键拦截，开启时立刻重挂。 */
    private suspend fun observeVolumeKeyEmergencyStop() {
        appSettings.volumeKeyEmergencyStop.collect { enabled ->
            syncEmergencyStopGuard(enabled)
        }
    }

    private fun syncEmergencyStopGuard(enabled: Boolean) {
        if (activeInstance.get() !== this) return
        if (enabled) {
            attachSafetyGuards()
        } else {
            detachSafetyGuards()
        }
    }

    private fun attachSafetyGuards() {
        // 运行期间启用音量上下键 300ms 组合急停（优先级高于面板切换）
        AccessibilityHelperService.setEmergencyStopListener {
            if (!appSettings.volumeKeyEmergencyStop.value) return@setEmergencyStopListener
            if (!runnerPort.state.value.phase.isBusy) return@setEmergencyStopListener
            Timber.w("RunForegroundService: volume combo emergency stop triggered")
            AccessibilityHelperService.cancelActiveGestures()
            val text = getString(R.string.emergency_stop_triggered)
            Toast.makeText(applicationContext, text, Toast.LENGTH_SHORT).show()
            postSafetyNotification(
                id = EMERGENCY_NOTIFICATION_ID,
                title = getString(R.string.emergency_stop_title),
                body = text,
            )
            appScope.launch { runnerPort.stop() }
        }
    }

    private fun detachSafetyGuards() {
        AccessibilityHelperService.setEmergencyStopListener(null)
    }

    private fun postSafetyNotification(id: Int, title: String, body: String) {
        if (!safetyChannelReady) {
            val channel = NotificationChannel(
                SAFETY_CHANNEL_ID,
                getString(R.string.notification_channel_safety),
                NotificationManager.IMPORTANCE_HIGH,
            ).apply { description = getString(R.string.notification_channel_safety_desc) }
            notificationManager.createNotificationChannel(channel)
            safetyChannelReady = true
        }
        val notification = NotificationCompat.Builder(this, SAFETY_CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setContentText(body)
            .setStyle(NotificationCompat.BigTextStyle().bigText(body))
            .setContentIntent(contentIntent())
            .setAutoCancel(true)
            .setPriority(NotificationCompat.PRIORITY_HIGH)
            .build()
        runCatching { notificationManager.notify(id, notification) }
            .onFailure { Timber.w(it, "Failed to post safety notification") }
    }

    private suspend fun observeProgress() {
        var lastPostedPhase: RunnerPhase? = null
        // 展示方式、样式、权威快照 revision、闸门以及无障碍投影存活态均作为输入：投影回收或切后端立刻退出待机 FGS
        combine(
            combine(
                runnerPort.state,
                recorder.liveUpdateStatus,
                recorder.authoritativeSnapshot,
            ) { state, status, authSnapshot -> Triple(state, status, authSnapshot) },
            appSettings.liveBackend,
            islandReady,
            notificationFactory.styleChanges,
            combine(
                appSettings.startupBackend,
                ScreenCaptureSession.hasActiveProjection,
            ) { backend, hasActiveProjection -> backend to hasActiveProjection },
        ) { runTriple, _, _, _, backendProjection -> runTriple to backendProjection }
            .collectLatest { (runTriple, backendProjection) ->
                val (state, status, authSnapshot) = runTriple
                val (backend, hasActiveProjection) = backendProjection
                if (state.phase.isBusy || hasActiveProjection) {
                    clearPendingMediaProjectionHandshake()
                }
                if (!state.phase.isBusy) {
                    lastPostedPhase = null
                    val remainingHandshakeMs =
                        (pendingMediaProjectionStartUntilMs - SystemClock.elapsedRealtime()).coerceAtLeast(0L)
                    if (remainingHandshakeMs > 0L && ScreenCaptureSession.needsMediaProjectionFgs()) {
                        // 无障碍启动握手窗内等待 RoutingRunnerPort 状态流异步同步，避免抢先 stopNow 导致 2000ms 超时
                        delay(remainingHandshakeMs)
                        val keepAfterHandshake = shouldKeepForegroundServiceAlive(
                            isShuttingDown = AppShutdownCoordinator.isShuttingDown,
                            runnerBusy = runnerPort.state.value.phase.isBusy,
                            startupBackend = appSettings.startupBackend.value,
                            hasActiveMediaProjection = ScreenCaptureSession.hasActiveProjection(),
                        )
                        if (!keepAfterHandshake) {
                            stopNow()
                        }
                        return@collectLatest
                    }
                    if (shouldKeepForegroundServiceAlive(
                            isShuttingDown = AppShutdownCoordinator.isShuttingDown,
                            runnerBusy = false,
                            startupBackend = backend,
                            hasActiveMediaProjection = hasActiveProjection,
                        )
                    ) {
                        // Android 14+ 停止 mediaProjection FGS 会被系统立即吊销投影令牌：
                        // 无障碍持有活跃投影期间维持低噪标准通知待机保活（卸载急停与超级岛闸门），系统回收/切后端即刻退出。
                        detachSafetyGuards()
                        releaseIslandGate()
                        notify(buildNotification(state, status, authSnapshot, forcePlain = true))
                        return@collectLatest
                    }
                    stopNow()
                    return@collectLatest
                }
                syncEmergencyStopGuard(appSettings.volumeKeyEmergencyStop.value)
                val now = SystemClock.elapsedRealtime()
                val wait = MIN_UPDATE_INTERVAL_MS - (now - lastUpdateAt)
                if (wait > 0 && state.phase == lastPostedPhase) delay(wait)
                if (!runnerPort.state.value.phase.isBusy) {
                    lastPostedPhase = null
                    if (!shouldKeepForegroundServiceAlive(
                            isShuttingDown = AppShutdownCoordinator.isShuttingDown,
                            runnerBusy = false,
                            startupBackend = appSettings.startupBackend.value,
                            hasActiveMediaProjection = ScreenCaptureSession.hasActiveProjection(),
                        )
                    ) {
                        stopNow()
                    }
                    return@collectLatest
                }
                lastUpdateAt = SystemClock.elapsedRealtime()
                lastPostedPhase = state.phase
                notify(buildNotification(state, status, authSnapshot))
            }
    }

    /**
     * PI 声明 `display: notification` 的模板消息走系统通知
     *
     * 接在这里而不是 UI 层：那一档的用意就是「应用在后台时也收得到」，
     * 而 SessionEffect 要 Activity 在场才消费得掉。本服务在整轮执行期都活着，正好覆盖
     *
     * 收的是 [FocusDispatcher] 补完之后的正文，不是原始事件——`$key`、文件路径、
     * `{name}` 这些形态得先补完，否则推给用户的是没处理过的模板
     *
     * 通知正文是纯文本面，Markdown 与 HTML 记号要先剥掉
     */
    private suspend fun observeFocusNotifications() {
        focusDispatcher.resolved.collect { focus ->
            if (FocusChannel.Notification !in focus.channels) return@collect
            // 只有一张图的模板剥完记号什么都不剩，不发空通知
            val text = focusPlainText(focus.content).ifEmpty { return@collect }
            ensureFocusChannel()
            val notification = NotificationCompat.Builder(this, FOCUS_CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_notification)
                .setContentTitle(getString(R.string.notification_focus_title))
                .setContentText(text)
                // 模板正文可以很长，折叠成一行就没意义了
                .setStyle(NotificationCompat.BigTextStyle().bigText(text))
                .setContentIntent(contentIntent())
                .setAutoCancel(true)
                .setCategory(NotificationCompat.CATEGORY_STATUS)
                .build()
            // 逐条独立 id：这些是各自成立的消息，后一条不该顶掉前一条
            runCatching { notificationManager.notify(nextFocusNotificationId(), notification) }
                .onFailure { Timber.w(it, "Failed to post focus notification") }
        }
    }

    /** 用完才建：不带 notification 模板的 PI 不该在系统设置里多出一个空频道 */
    private fun ensureFocusChannel() {
        if (focusChannelReady) return
        val channel = NotificationChannel(
            FOCUS_CHANNEL_ID,
            getString(R.string.notification_channel_focus),
            // 与常驻通知相反，这一档是 PI 作者明确要求推给用户的，得出声
            NotificationManager.IMPORTANCE_DEFAULT,
        ).apply { description = getString(R.string.notification_channel_focus_desc) }
        notificationManager.createNotificationChannel(channel)
        focusChannelReady = true
    }

    private fun nextFocusNotificationId(): Int =
        FOCUS_NOTIFICATION_ID_BASE + (focusNotificationSeq++ % FOCUS_NOTIFICATION_ID_SLOTS)

    private fun stopNow() {
        observeJob?.cancel()
        observeJob = null
        if (activeInstance.get() === this) {
            clearPendingMediaProjectionHandshake()
            detachSafetyGuards()
            isMediaProjectionActive = false
            clearProgressNotification()
        }
        releaseIslandGate()
        if (lastStartId > 0) stopSelfResult(lastStartId) else stopSelf()
    }

    private fun clearProgressNotification() {
        runCatching { stopForeground(STOP_FOREGROUND_REMOVE) }
        runCatching { notificationManager.cancel(NOTIFICATION_ID) }
            .onFailure { Timber.w(it, "Failed to cancel run notification") }
    }

    /**
     * 这一帧实际用哪种方式发：选的是超级岛但闸门还没拿到，先按标准通知栏发并去拿闸门；
     * 中途换走了超级岛就把闸门还掉
     */
    private fun effectiveBackend(): LiveBackend {
        val backend = liveProbe.snapshot().backend
        if (backend != LiveBackend.HYPER_ISLAND) {
            releaseIslandGate()
            return backend
        }
        if (islandReady.value) return backend
        if (islandGateJob == null) {
            // 闸门要跑特权进程里的 shell，不能占主线程
            islandGateJob = serviceScope.launch(Dispatchers.IO) {
                xmsfGate.acquire()
                islandReady.value = true
            }
        }
        return LiveBackend.PLAIN
    }

    /**
     * 还闸门；拿闸门的协程还在路上就等它拿完再还，否则晚到的 acquire 会让 xmsf 一直断着
     *
     * 等待放到应用级作用域：服务的作用域此刻可能正在取消
     */
    private fun releaseIslandGate() {
        val job = islandGateJob ?: return
        islandGateJob = null
        islandReady.value = false
        islandFloated = false
        appScope.launch(Dispatchers.IO) {
            job.join()
            xmsfGate.release()
        }
    }

    /** 被拒时停服务，onDestroy 撤掉已发出的进度通知；任务本身仍在提权进程继续 */
    private fun startAsForeground(
        notification: Notification,
        explicitMediaProjectionRequest: Boolean = false,
    ): Boolean {
        val wantMediaProjection = shouldIncludeMediaProjectionFgs(
            startupBackend = appSettings.startupBackend.value,
            needsMediaProjectionFgs = ScreenCaptureSession.needsMediaProjectionFgs(),
            explicitMediaProjectionRequest = explicitMediaProjectionRequest,
        )
        try {
            SpecialUseFgsGate.startForeground(
                service = this,
                id = NOTIFICATION_ID,
                notification = notification,
                includeMediaProjection = wantMediaProjection,
            )
            handleMediaProjectionState(this, wantMediaProjection)
            return true
        } catch (e: RuntimeException) {
            // 预检放行但系统仍拒：appop 为 FOREGROUND 抛 SecurityException，12+ 后台重建抛
            // ForegroundServiceStartNotAllowedException（IllegalStateException）。AOSP 抛出前已清 fgRequired，
            // stopSelf 不会触发 ForegroundServiceDidNotStartInTimeException
            Timber.w(e, "RunForegroundService: startForeground denied, run without FGS")
            handleMediaProjectionState(this, false)
            foregroundDenied = true
            stopSelf()
            return false
        }
    }

    private fun buildNotification(
        state: RunnerState,
        statusText: String?,
        authoritativeSnapshot: AuthoritativeRunSnapshot? = recorder.authoritativeSnapshot.value,
        forcePlain: Boolean = false,
    ): Notification {
        val snapshot = resolveForegroundNotificationSnapshot(state, statusText, authoritativeSnapshot)
        val content = RunNotificationContent(
            title = getString(snapshot.title.stringRes),
            text = snapshot.contentText,
            progressLabel = snapshot.shortCriticalText,
            taskLabel = snapshot.taskLabel,
            statusLine = snapshot.statusLine,
            progress = snapshot.progress,
            indeterminate = snapshot.indeterminate,
            barColor = snapshot.barColor,
        )
        // 终态或认领残留时只发普通通知：不碰 xmsfGate 也不浮超级岛
        val backend = if (forcePlain) LiveBackend.PLAIN else effectiveBackend()
        val firstFloat = backend == LiveBackend.HYPER_ISLAND && !islandFloated
        if (firstFloat) islandFloated = true
        return notificationFactory.build(content, backend, NOTIFICATION_ID, firstFloat)
    }

    /** 通知权限被拒时 notify/cancel 会抛 SecurityException，不能让它掀翻 FGS 主线程 */
    private fun notify(notification: Notification) {
        runCatching { notificationManager.notify(NOTIFICATION_ID, notification) }
            .onFailure { Timber.w(it, "Failed to update run notification") }
    }

    private val notificationManager: NotificationManager
        get() = getSystemService(NOTIFICATION_SERVICE) as NotificationManager

    private fun contentIntent(): PendingIntent {
        val intent = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        return PendingIntent.getActivity(
            this,
            0,
            intent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
    }

    companion object {
        internal const val NOTIFICATION_ID = 1001
        private const val EMERGENCY_NOTIFICATION_ID = 1003
        private const val MIN_UPDATE_INTERVAL_MS = 1_000L

        private const val FOCUS_CHANNEL_ID = "run_focus"
        private const val SAFETY_CHANNEL_ID = "run_safety"
        private const val EXTRA_REQUIRE_MEDIA_PROJECTION = "extra_require_media_projection"
        internal const val MEDIA_PROJECTION_HANDSHAKE_GRACE_MS = 3_000L

        /** 当前 FGS 是否已按 FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION 激活（兼容 Android 14–16） */
        @Volatile
        var isMediaProjectionActive: Boolean = false
            private set

        @Volatile
        private var pendingMediaProjectionStartUntilMs: Long = 0L

        internal fun clearPendingMediaProjectionHandshake() {
            pendingMediaProjectionStartUntilMs = 0L
        }

        internal fun hasPendingMediaProjectionHandshake(
            nowElapsedMs: Long = SystemClock.elapsedRealtime(),
        ): Boolean = pendingMediaProjectionStartUntilMs > nowElapsedMs

        private val activeInstance = AtomicReference<RunForegroundService?>(null)

        internal val serviceActive: Boolean
            get() = activeInstance.get() != null

        internal fun handleCreateInstance(service: RunForegroundService) {
            activeInstance.set(service)
        }

        internal fun handleMediaProjectionState(service: RunForegroundService, active: Boolean) {
            if (activeInstance.get() === service) {
                isMediaProjectionActive = active
            }
        }

        internal fun handleDestroyInstance(
            service: RunForegroundService,
            onCurrentCleanup: () -> Unit,
        ): Boolean {
            val isCurrent = activeInstance.compareAndSet(service, null)
            if (isCurrent) {
                isMediaProjectionActive = false
                onCurrentCleanup()
            }
            return isCurrent
        }

        /** 与 [NOTIFICATION_ID] 隔开一段，循环取用；一轮里堆几十条通知本身就是 PI 配错了 */
        private const val FOCUS_NOTIFICATION_ID_BASE = 1100
        private const val FOCUS_NOTIFICATION_ID_SLOTS = 20

        private fun reclaimAction(context: Context): String =
            "${context.packageName}.action.RECLAIM_ORPHAN_FGS"

        internal fun hasOrphanForegroundNotification(
            notifications: Array<StatusBarNotification>?,
        ): Boolean = notifications.orEmpty().any { sbn ->
            sbn.id == NOTIFICATION_ID &&
                (sbn.notification.flags and Notification.FLAG_FOREGROUND_SERVICE) != 0
        }

        /** App 撤不掉带 FGS 标记的残留进度通知，只能在空闲回前台时 startForeground 认领后再撤 */
        fun reclaimOrphanForegroundIfNeeded(context: Context, phase: RunnerPhase) {
            if (phase.isBusy || serviceActive || AppShutdownCoordinator.isShuttingDown || SpecialUseFgsGate.isDenied(context)) return
            val manager = context.getSystemService(NOTIFICATION_SERVICE) as? NotificationManager ?: return
            val hasOrphan = runCatching {
                hasOrphanForegroundNotification(manager.activeNotifications)
            }.getOrDefault(false)
            if (!hasOrphan) return
            Timber.w("RunForegroundService: orphan FGS progress notification detected, reclaiming")
            val intent = Intent(context, RunForegroundService::class.java).setAction(reclaimAction(context))
            runCatching { context.startForegroundService(intent) }
                .onFailure { Timber.w(it, "RunForegroundService: orphan FGS reclaim start failed") }
        }

        fun start(context: Context, requireMediaProjection: Boolean = false) {
            if (AppShutdownCoordinator.isShuttingDown) {
                Timber.i("RunForegroundService: skipping FGS start during app shutdown")
                return
            }
            if (SpecialUseFgsGate.isDenied(context)) {
                Timber.w("RunForegroundService: specialUse appop denied, skip FGS start")
                return
            }
            if (requireMediaProjection) {
                pendingMediaProjectionStartUntilMs =
                    SystemClock.elapsedRealtime() + MEDIA_PROJECTION_HANDSHAKE_GRACE_MS
            }
            val intent = Intent(context, RunForegroundService::class.java).apply {
                if (requireMediaProjection) {
                    putExtra(EXTRA_REQUIRE_MEDIA_PROJECTION, true)
                }
            }
            runCatching {
                context.startForegroundService(intent)
            }.onFailure {
                if (requireMediaProjection) {
                    clearPendingMediaProjectionHandshake()
                }
                Timber.w(it, "Failed to start foreground service")
            }
        }

        /** 仅由 [AppShutdownCoordinator] 在进程退出前兜底撤除运行前台服务。 */
        fun stop(context: Context) {
            runCatching {
                context.stopService(Intent(context, RunForegroundService::class.java))
            }.onFailure { Timber.w(it, "Failed to stop foreground service") }
        }
    }
}

/**
 * 判定 [RunForegroundService] 启动/刷新时是否应声明 `FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION`：
 * 只要 [ScreenCaptureSession.needsMediaProjectionFgs] 为真，且当前配置为无障碍后端或由无障碍执行器显式发起启动握手，
 * 即必须包含 `mediaProjection` 类型，防止 `startupBackend` 瞬时差异导致 2000ms 就绪超时。
 */
internal fun shouldIncludeMediaProjectionFgs(
    startupBackend: RemoteBackend,
    needsMediaProjectionFgs: Boolean,
    explicitMediaProjectionRequest: Boolean,
): Boolean = needsMediaProjectionFgs &&
    (startupBackend == RemoteBackend.ACCESSIBILITY || explicitMediaProjectionRequest)

/**
 * 判定 [RunForegroundService] 是否应继续保持前台存活：
 * - 应用停机时一律退出；
 * - 任务运行中保持存活；
 * - 无障碍启动握手窗内且已具备录屏授权时短暂保活，防止状态流异步同步前误杀 FGS；
 * - 无障碍模式且持有活跃 `MediaProjection` 实例时保持低噪待机，防止 Android 14+ 因撤除 FGS 立即吊销单次投影令牌。
 */
internal fun shouldKeepForegroundServiceAlive(
    isShuttingDown: Boolean,
    runnerBusy: Boolean,
    startupBackend: RemoteBackend,
    hasActiveMediaProjection: Boolean,
    mediaProjectionHandshakeActive: Boolean = false,
    needsMediaProjectionFgs: Boolean = hasActiveMediaProjection,
): Boolean {
    if (isShuttingDown) return false
    if (runnerBusy) return true
    if (mediaProjectionHandshakeActive && needsMediaProjectionFgs) return true
    return startupBackend == RemoteBackend.ACCESSIBILITY && hasActiveMediaProjection
}

/**
 * 运行通知统一消费 [AuthoritativeRunSnapshot] 同 revision 投影；仅当权威快照尚未绑定本轮 executionId 时
 * 回退 [RunProgressSnapshots.from] 避免启动首帧空白。
 */
internal fun resolveForegroundNotificationSnapshot(
    state: RunnerState,
    statusText: String?,
    authoritative: AuthoritativeRunSnapshot?,
): RunProgressSnapshot {
    val activeExecId = state.activeExecution?.executionId
    if (authoritative != null && !authoritative.executionId.isNullOrBlank() &&
        (activeExecId == null || authoritative.executionId == activeExecId)
    ) {
        return RunProgressSnapshots.fromAuthoritative(authoritative, statusText)
    }
    return RunProgressSnapshots.from(state.phase, state.activeExecution, statusText)
}
