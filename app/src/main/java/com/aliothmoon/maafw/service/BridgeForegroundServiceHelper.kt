package com.aliothmoon.maafw.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import androidx.core.app.NotificationCompat
import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.MainActivity
import com.aliothmoon.maafw.R
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import timber.log.Timber

/** 轻量 `specialUse` 桥接前台服务静态标识与通知槽位配置。 */
data class BridgeForegroundConfig(
    val serviceTag: String,
    val taskRemovedReason: String,
    val channelId: String,
    val notificationId: Int,
    val requestCodeOpen: Int,
    val requestCodeStop: Int,
    val stopAction: String,
)

/**
 * 轻量 `specialUse` 前台保活服务生命周期托管器（供 `McpControlBridgeService` 与统一多 Bot `BotForegroundHost` 复用）。
 * 文案均以已渲染 [String] 回调注入，自身不调用 `getString(R.string.*)`，遵守 `UiTextBoundaryTest`。
 */
class BridgeForegroundServiceDelegate<S>(
    private val service: Service,
    private val config: BridgeForegroundConfig,
    private val stateFlow: StateFlow<S>,
    private val shouldStayAlive: (S) -> Boolean,
    private val onStopAction: () -> Unit,
    private val onForegroundStateChanged: (active: Boolean, degraded: Boolean) -> Unit,
    private val channelName: () -> String,
    private val channelDescription: () -> String,
    private val notificationTitle: () -> String,
    private val notificationBody: (S) -> String,
    private val stopActionLabel: () -> String,
) {
    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main)
    private var observeJob: Job? = null
    private var channelReady = false
    private var foregroundDenied = false

    private val notificationManager: NotificationManager?
        get() = service.getSystemService(Service.NOTIFICATION_SERVICE) as? NotificationManager

    fun onCreate() {
        ensureChannel()
        val initial = stateFlow.value
        val notification = buildNotificationSafely(initial) ?: return
        // 先调用 startForeground 再判终态，规避 ForegroundServiceDidNotStartInTimeException
        if (!startAsForeground(notification)) return
        if (!shouldStayAlive(initial)) {
            stopNow()
            return
        }
        observeState()
    }

    fun onStartCommand(intent: Intent?): Int {
        if (intent?.action == config.stopAction) {
            Timber.i("%s: stop action clicked from notification", config.serviceTag)
            onStopAction()
            stopNow()
            return Service.START_NOT_STICKY
        }
        if (foregroundDenied) return Service.START_NOT_STICKY
        ensureChannel()
        val snapshot = stateFlow.value
        val notification = buildNotificationSafely(snapshot) ?: return Service.START_NOT_STICKY
        if (!startAsForeground(notification)) return Service.START_NOT_STICKY
        if (!shouldStayAlive(snapshot)) stopNow() else observeState()
        return Service.START_NOT_STICKY
    }

    fun onTaskRemoved() {
        if (AppShutdownCoordinator.isProgrammaticCollapseActive) {
            Timber.i("%s: ignoring onTaskRemoved during programmatic collapse", config.serviceTag)
            return
        }
        Timber.i("%s: task removed, initiating graceful shutdown", config.serviceTag)
        AppShutdownCoordinator.shutdownForTaskRemoved(config.taskRemovedReason)
        stopNow()
    }

    fun onDestroy() {
        observeJob = null
        serviceScope.cancel()
        if (!foregroundDenied) onForegroundStateChanged(false, false)
    }

    private fun observeState() {
        if (observeJob?.isActive == true) return
        observeJob = serviceScope.launch {
            stateFlow.collectLatest { state ->
                if (!shouldStayAlive(state)) {
                    stopNow()
                    return@collectLatest
                }
                try {
                    notificationManager?.notify(config.notificationId, buildNotification(state))
                } catch (ce: CancellationException) {
                    throw ce
                } catch (e: Exception) {
                    Timber.w(e, "%s: notify update failed", config.serviceTag)
                }
            }
        }
    }

    private fun startAsForeground(notification: Notification): Boolean = try {
        SpecialUseFgsGate.startForeground(service, config.notificationId, notification, includeMediaProjection = false)
        onForegroundStateChanged(true, false)
        true
    } catch (e: RuntimeException) {
        Timber.w(e, "%s: startForeground denied, degrading to foreground-only", config.serviceTag)
        foregroundDenied = true
        onForegroundStateChanged(false, true)
        service.stopSelf()
        false
    }

    private fun stopNow() {
        try {
            service.stopForeground(Service.STOP_FOREGROUND_REMOVE)
        } catch (e: Exception) {
            Timber.w(e, "%s: stopForeground failed", config.serviceTag)
        }
        service.stopSelf()
    }

    private fun ensureChannel() {
        if (channelReady) return
        val manager = notificationManager ?: return
        try {
            val channel = NotificationChannel(config.channelId, channelName(), NotificationManager.IMPORTANCE_LOW).apply {
                description = channelDescription()
                setShowBadge(false)
            }
            manager.createNotificationChannel(channel)
            channelReady = true
        } catch (e: RuntimeException) {
            Timber.w(e, "%s: createNotificationChannel failed", config.serviceTag)
        }
    }

    private fun buildNotificationSafely(state: S): Notification? = try {
        buildNotification(state)
    } catch (e: RuntimeException) {
        Timber.w(e, "%s: buildNotification failed, degrading to foreground-only", config.serviceTag)
        foregroundDenied = true
        onForegroundStateChanged(false, true)
        service.stopSelf()
        null
    }

    private fun buildNotification(state: S): Notification {
        val flags = PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        val stopPi = PendingIntent.getService(
            service,
            config.requestCodeStop,
            Intent(service, service.javaClass).apply { action = config.stopAction },
            flags,
        )
        val openPi = PendingIntent.getActivity(
            service,
            config.requestCodeOpen,
            Intent(service, MainActivity::class.java).apply {
                this.flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
            },
            flags,
        )
        return NotificationCompat.Builder(service, config.channelId)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(notificationTitle())
            .setContentText(notificationBody(state))
            .setContentIntent(openPi)
            .setOngoing(true)
            .setSilent(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .addAction(0, stopActionLabel(), stopPi)
            .build()
    }
}

/** 轻量 `specialUse` 前台桥接服务启停公共助手。 */
object BridgeForegroundServiceHelper {

    fun start(context: Context, serviceClass: Class<out Service>, serviceTag: String): Boolean {
        if (AppShutdownCoordinator.isShuttingDown) {
            Timber.i("%s: skipping FGS start during app shutdown", serviceTag)
            return false
        }
        if (SpecialUseFgsGate.isDenied(context)) {
            Timber.w("%s: specialUse appop denied, skip FGS", serviceTag)
            return false
        }
        return try {
            context.startForegroundService(Intent(context, serviceClass))
            true
        } catch (e: Exception) {
            Timber.w(e, "%s: startForegroundService rejected", serviceTag)
            false
        }
    }

    fun stop(context: Context, serviceClass: Class<out Service>, serviceTag: String) {
        try {
            context.stopService(Intent(context, serviceClass))
        } catch (e: Exception) {
            Timber.w(e, "%s: stopService failed", serviceTag)
        }
    }
}
