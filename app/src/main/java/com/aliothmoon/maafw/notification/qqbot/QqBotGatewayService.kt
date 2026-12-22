package com.aliothmoon.maafw.notification.qqbot

import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.service.BridgeForegroundConfig
import com.aliothmoon.maafw.service.BridgeForegroundServiceDelegate
import com.aliothmoon.maafw.service.BridgeForegroundServiceHelper
import org.koin.android.ext.android.inject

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

    private val delegate by lazy {
        BridgeForegroundServiceDelegate(
            service = this,
            config = CONFIG,
            stateFlow = gatewayManager.state,
            shouldStayAlive = { gatewayManager.shouldServiceStayAlive() },
            onStopAction = { gatewayManager.disableListenerByUser() },
            onForegroundStateChanged = { active, degraded ->
                gatewayManager.onForegroundServiceStateChanged(active = active, degraded = degraded)
            },
            channelName = { textRenderer.render(uiTextOf(R.string.qqbot_fgs_channel_name)) },
            channelDescription = { textRenderer.render(uiTextOf(R.string.qqbot_fgs_channel_desc)) },
            notificationTitle = { textRenderer.render(uiTextOf(R.string.qqbot_fgs_title)) },
            notificationBody = { state ->
                when (state.phase) {
                    QqBotGatewayPhase.CONNECTED -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_connected))
                    QqBotGatewayPhase.RECONNECTING -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_reconnecting))
                    else -> textRenderer.render(uiTextOf(R.string.qqbot_fgs_body_connecting))
                }
            },
            stopActionLabel = { textRenderer.render(uiTextOf(R.string.qqbot_fgs_action_stop)) },
        )
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        delegate.onCreate()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int =
        delegate.onStartCommand(intent)

    override fun onTaskRemoved(rootIntent: Intent?) {
        delegate.onTaskRemoved()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        delegate.onDestroy()
        super.onDestroy()
    }

    companion object {
        const val ACTION_STOP_GATEWAY: String = "com.aliothmoon.maafw.qqbot.ACTION_STOP_GATEWAY"
        private const val SERVICE_TAG: String = "QqBotGatewayService"

        /** 与 `RunForegroundService`（1001..1120）及 `McpControlBridgeService`（1201）严格隔开。 */
        const val NOTIFICATION_ID: Int = 1202
        private val CONFIG = BridgeForegroundConfig(
            serviceTag = SERVICE_TAG,
            taskRemovedReason = "qqbot_fgs_task_removed",
            channelId = "qqbot_gateway",
            notificationId = NOTIFICATION_ID,
            requestCodeOpen = 12020,
            requestCodeStop = 12021,
            stopAction = ACTION_STOP_GATEWAY,
        )

        fun start(context: Context): Boolean =
            BridgeForegroundServiceHelper.start(context, QqBotGatewayService::class.java, SERVICE_TAG)

        fun stop(context: Context) {
            BridgeForegroundServiceHelper.stop(context, QqBotGatewayService::class.java, SERVICE_TAG)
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
