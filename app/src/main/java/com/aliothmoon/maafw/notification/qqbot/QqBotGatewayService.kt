package com.aliothmoon.maafw.notification.qqbot

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import androidx.core.app.NotificationCompat
import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.MainActivity
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.service.SpecialUseFgsGate
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import org.koin.android.ext.android.inject
import timber.log.Timber

/**
 * QQ 官方 Bot 私聊指令监听专用轻量前台保活服务（`foregroundServiceType="specialUse"`）。
 *
 * 与 `RunForegroundService`（1001..1120）及 `McpControlBridgeService`（1201）严格隔离，
 * 使用独立通知 ID `1202`；仅在用户显式启用私聊指令监听开关时启动，关闭或 App 退出时立即撤除。
 * 所有文案经 [LocalizedTextRenderer] 解析，遵守 `UiTextBoundaryTest` 与多语言切换一致性。
 */
class QqBotGatewayService : Service() {

    private val gatewayManager: QqBotGatewayManager by inject()
    private val textRenderer: LocalizedTextRenderer by inject()

    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main)
    private var observeJob: Job? = null
    private var channelReady = false
    private var foregroundDenied = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureChannel()
        val initial = gatewayManager.state.value
        // 必须先调用 startForeground 再判终态，规避 ForegroundServiceDidNotStartInTimeException
        if (!startAsForeground(buildNotification(initial))) return
        if (!gatewayManager.shouldServiceStayAlive()) {
            stopNow()
            return
        }
        observeState()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP_GATEWAY) {
            Timber.i("QqBotGatewayService: stop action clicked from notification")
            gatewayManager.disableListenerByUser()
            stopNow()
            return START_NOT_STICKY
        }
        if (foregroundDenied) return START_NOT_STICKY

        val snapshot = gatewayManager.state.value
        if (!startAsForeground(buildNotification(snapshot))) {
            return START_NOT_STICKY
        }
        if (!gatewayManager.shouldServiceStayAlive()) {
            stopNow()
        } else {
            observeState()
        }
        return START_NOT_STICKY
    }

    override fun onTaskRemoved(rootIntent: Intent?) {
        if (AppShutdownCoordinator.isProgrammaticCollapseActive) {
            Timber.i("QqBotGatewayService: ignoring onTaskRemoved during programmatic collapse")
            super.onTaskRemoved(rootIntent)
            return
        }
        Timber.i("QqBotGatewayService: task removed, initiating graceful shutdown")
        AppShutdownCoordinator.shutdownForTaskRemoved("qqbot_fgs_task_removed")
        stopNow()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        observeJob = null
        serviceScope.cancel()
        if (!foregroundDenied) {
            gatewayManager.onForegroundServiceStateChanged(active = false, degraded = false)
        }
        super.onDestroy()
    }

    private fun observeState() {
        if (observeJob?.isActive == true) return
        observeJob = serviceScope.launch {
            gatewayManager.state.collectLatest { state ->
                if (!gatewayManager.shouldServiceStayAlive()) {
                    stopNow()
                    return@collectLatest
                }
                val notification = buildNotification(state)
                runCatching { notificationManager.notify(NOTIFICATION_ID, notification) }
                    .onFailure { Timber.w(it, "QqBotGatewayService: notify update failed") }
            }
        }
    }

    private fun startAsForeground(notification: Notification): Boolean {
        return try {
            SpecialUseFgsGate.startForeground(
                service = this,
                id = NOTIFICATION_ID,
                notification = notification,
                includeMediaProjection = false,
            )
            gatewayManager.onForegroundServiceStateChanged(active = true, degraded = false)
            true
        } catch (e: RuntimeException) {
            Timber.w(e, "QqBotGatewayService: startForeground denied, degrading to foreground-only")
            foregroundDenied = true
            gatewayManager.onForegroundServiceStateChanged(active = false, degraded = true)
            stopSelf()
            false
        }
    }

    private fun stopNow() {
        runCatching { stopForeground(STOP_FOREGROUND_REMOVE) }
        stopSelf()
    }

    private fun ensureChannel() {
        if (channelReady) return
        val channel = NotificationChannel(
            CHANNEL_ID,
            textRenderer.render(uiTextOf(R.string.qqbot_fgs_channel_name)),
            NotificationManager.IMPORTANCE_LOW,
        ).apply {
            description = textRenderer.render(uiTextOf(R.string.qqbot_fgs_channel_desc))
            setShowBadge(false)
        }
        notificationManager.createNotificationChannel(channel)
        channelReady = true
    }

    private fun buildNotification(state: QqBotGatewayState): Notification {
        val bodyText = when (state.phase) {
            QqBotGatewayPhase.CONNECTED -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_connected))
            QqBotGatewayPhase.RECONNECTING -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_reconnecting))
            else -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_connecting))
        }
        val stopIntent = Intent(this, QqBotGatewayService::class.java).apply {
            action = ACTION_STOP_GATEWAY
        }
        val stopPendingIntent = PendingIntent.getService(
            this,
            REQUEST_CODE_STOP,
            stopIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val openIntent = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val openPendingIntent = PendingIntent.getActivity(
            this,
            REQUEST_CODE_OPEN,
            openIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )

        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(textRenderer.render(uiTextOf(R.string.qqbot_fgs_title)))
            .setContentText(bodyText)
            .setContentIntent(openPendingIntent)
            .setOngoing(true)
            .setSilent(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .addAction(
                0,
                textRenderer.render(uiTextOf(R.string.qqbot_fgs_action_stop)),
                stopPendingIntent,
            )
            .build()
    }

    private val notificationManager: NotificationManager
        get() = getSystemService(NOTIFICATION_SERVICE) as NotificationManager

    companion object {
        const val ACTION_STOP_GATEWAY: String = "com.aliothmoon.maafw.qqbot.ACTION_STOP_GATEWAY"
        private const val CHANNEL_ID: String = "qqbot_gateway"

        /** 与 `RunForegroundService`（1001..1120）及 `McpControlBridgeService`（1201）严格隔开。 */
        const val NOTIFICATION_ID: Int = 1202
        private const val REQUEST_CODE_OPEN: Int = 12020
        private const val REQUEST_CODE_STOP: Int = 12021

        fun start(context: Context): Boolean {
            if (AppShutdownCoordinator.isShuttingDown) {
                Timber.i("QqBotGatewayService: skipping FGS start during app shutdown")
                return false
            }
            if (SpecialUseFgsGate.isDenied(context)) {
                Timber.w("QqBotGatewayService: specialUse appop denied, skip FGS")
                return false
            }
            return runCatching {
                context.startForegroundService(
                    Intent(context, QqBotGatewayService::class.java),
                )
                true
            }.onFailure { err ->
                Timber.w(err, "QqBotGatewayService: startForegroundService rejected")
            }.getOrDefault(false)
        }

        fun stop(context: Context) {
            runCatching {
                context.stopService(Intent(context, QqBotGatewayService::class.java))
            }.onFailure { err ->
                Timber.w(err, "QqBotGatewayService: stopService failed")
            }
        }
    }
}

/** [QqBotGatewayForegroundBridge] 的 Android 生产实现。 */
class AndroidQqBotGatewayForegroundBridge(context: Context) : QqBotGatewayForegroundBridge {
    private val appContext = context.applicationContext

    override fun startForeground(): Boolean = QqBotGatewayService.start(appContext)

    override fun stopForeground() {
        QqBotGatewayService.stop(appContext)
    }
}
