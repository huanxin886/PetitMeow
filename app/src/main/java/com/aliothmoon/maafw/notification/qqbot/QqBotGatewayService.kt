package com.aliothmoon.maafw.notification.qqbot

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import androidx.core.app.NotificationCompat
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.bot.BotForegroundCoordinator
import com.aliothmoon.maafw.bot.BotForegroundHost
import com.aliothmoon.maafw.bot.BotForegroundLabels
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.service.SpecialUseFgsGate
import org.koin.android.ext.android.inject
import timber.log.Timber

/**
 * 历史 `QqBotGatewayService` 向后兼容转发壳：
 * 实际前台保活托管与多 Bot 状态聚合已统一演进至 [BotForegroundHost]。
 *
 * 为严格遵守 Android 12+ `startForegroundService()` 5 秒契约，[onStartCommand] 先使用独立临时槽位
 * 履行 `startForeground`，按条件转发至 [BotForegroundHost] 后再优雅 `stopForeground(STOP_FOREGROUND_REMOVE)` + `stopSelf`。
 */
class QqBotGatewayService : Service() {

    private val coordinator: BotForegroundCoordinator by inject()
    private val textRenderer: LocalizedTextRenderer by inject()

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val labels = BotForegroundLabels.resolve(textRenderer::render)
        val manager = getSystemService(NOTIFICATION_SERVICE) as? NotificationManager
        if (manager != null) {
            runCatching {
                manager.createNotificationChannel(
                    NotificationChannel(CHANNEL_ID, labels.channelName, NotificationManager.IMPORTANCE_LOW).apply {
                        description = labels.channelDesc
                        setShowBadge(false)
                    },
                )
            }.onFailure { Timber.w(it, "QqBotGatewayService: createNotificationChannel failed") }
        }
        val placeholder = runCatching {
            NotificationCompat.Builder(this, CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_notification)
                .setContentTitle(labels.title)
                .setContentText(BotForegroundCoordinator.formatNotificationBody(coordinator.state.value, labels))
                .setSilent(true)
                .setOngoing(true)
                .setCategory(NotificationCompat.CATEGORY_SERVICE)
                .build()
        }.onFailure { Timber.w(it, "QqBotGatewayService: build placeholder notification failed") }.getOrNull()

        val enteredForeground = if (placeholder != null) {
            try {
                SpecialUseFgsGate.startForeground(
                    service = this,
                    id = LEGACY_FORWARD_NOTIFICATION_ID,
                    notification = placeholder,
                    includeMediaProjection = false,
                )
                true
            } catch (e: RuntimeException) {
                Timber.w(e, "QqBotGatewayService: placeholder startForeground denied")
                false
            }
        } else {
            false
        }

        try {
            when (intent?.action) {
                ACTION_STOP_GATEWAY -> BotForegroundHost.stop(this)
                else -> {
                    if (coordinator.shouldServiceStayAlive()) {
                        BotForegroundHost.start(this)
                    }
                }
            }
        } finally {
            if (enteredForeground) {
                runCatching { stopForeground(STOP_FOREGROUND_REMOVE) }
            }
            stopSelf(startId)
        }
        return START_NOT_STICKY
    }

    companion object {
        const val ACTION_STOP_GATEWAY: String = "com.aliothmoon.maafw.qqbot.ACTION_STOP_GATEWAY"
        const val NOTIFICATION_ID: Int = BotForegroundHost.NOTIFICATION_ID
        private const val CHANNEL_ID: String = "bot_foreground_host"

        /** 独立临时转发通知槽位（与 `BotForegroundHost` 的 1202 隔离，避免转发瞬间互相摘除）。 */
        private const val LEGACY_FORWARD_NOTIFICATION_ID: Int = 1203

        fun start(context: Context): Boolean = BotForegroundHost.start(context)

        fun stop(context: Context) {
            BotForegroundHost.stop(context)
        }
    }
}

/**
 * [QqBotGatewayForegroundBridge] 的 Android 生产实现：
 * 委托统一多 Bot 前台保活服务 [BotForegroundHost]，停机时通过 [coordinatorProvider] 仅在所有 Bot 均空闲时撤除 FGS，
 * 防止关闭 QQ Bot 时误杀正在运行的 Telegram / Discord / KOOK / WeChat 保活服务。
 */
class AndroidQqBotGatewayForegroundBridge(
    context: Context,
    private val coordinatorProvider: (() -> BotForegroundCoordinator)? = null,
) : QqBotGatewayForegroundBridge {
    private val appContext = context.applicationContext

    override fun startForeground(): Boolean = BotForegroundHost.start(appContext)

    override fun stopForeground() {
        val coordinator = coordinatorProvider?.invoke()
        if (coordinator != null) {
            coordinator.requestStopIfIdle()
        } else {
            BotForegroundHost.stop(appContext)
        }
    }
}
