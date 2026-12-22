package com.aliothmoon.maafw.mcp

import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.service.BridgeForegroundConfig
import com.aliothmoon.maafw.service.BridgeForegroundServiceDelegate
import com.aliothmoon.maafw.service.BridgeForegroundServiceHelper
import org.koin.android.ext.android.inject

/**
 * 外部 MCP 控制桥专用轻量前台保活服务（`foregroundServiceType="specialUse"`）。
 *
 * 与 `RunForegroundService` 解耦：后者在自动化任务空闲时会自动 `stopNow()`，
 * 而 MCP 调试常发生在任务空闲期（ADB / 局域网客户端远程查询配置或采图），
 * 需独立 FGS 防止退到后台被系统 ProcessManager（如 MIUI Adj=905）回收。
 * 若系统拒绝启动 FGS（Android 14+ 后台限制或 appop 拒绝），立即降级通知
 * [McpServerManager] 在前台进程内继续运行，绝不崩溃。
 */
class McpControlBridgeService : Service() {

    private val serverManager: McpServerManager by inject()
    private val settingsStore: McpSettingsStore by inject()

    private val delegate by lazy {
        BridgeForegroundServiceDelegate(
            service = this,
            config = CONFIG,
            stateFlow = serverManager.runtimeState,
            shouldStayAlive = { state ->
                !AppShutdownCoordinator.isShuttingDown && (state.running || settingsStore.current().enabled)
            },
            onStopAction = { serverManager.emergencyStop() },
            onForegroundStateChanged = { active, degraded ->
                serverManager.onForegroundServiceStateChanged(active = active, degraded = degraded)
            },
            channelName = { getString(R.string.mcp_notification_channel_name) },
            channelDescription = { getString(R.string.mcp_notification_channel_desc) },
            notificationTitle = { getString(R.string.mcp_notification_title) },
            notificationBody = { state ->
                if (state.lanOptIn) {
                    getString(R.string.mcp_notification_body_lan, state.port)
                } else {
                    getString(R.string.mcp_notification_body_loopback, state.port)
                }
            },
            stopActionLabel = { getString(R.string.mcp_notification_action_stop) },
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
        const val ACTION_STOP_MCP: String = "com.aliothmoon.maafw.mcp.ACTION_STOP_MCP"
        private const val SERVICE_TAG = "McpControlBridgeService"

        /** 与 `RunForegroundService`（1001..1120）隔开，避免通知 ID 覆盖。 */
        private val CONFIG = BridgeForegroundConfig(
            serviceTag = SERVICE_TAG,
            taskRemovedReason = "mcp_fgs_task_removed",
            channelId = "mcp_control_bridge",
            notificationId = 1201,
            requestCodeOpen = 12010,
            requestCodeStop = 12011,
            stopAction = ACTION_STOP_MCP,
        )

        /**
         * 尝试启动保活前台服务；返回 `true` 表示请求已投递，`false` 表示被策略拒绝需降级。
         */
        fun start(context: Context): Boolean =
            BridgeForegroundServiceHelper.start(context, McpControlBridgeService::class.java, SERVICE_TAG)

        fun stop(context: Context) {
            BridgeForegroundServiceHelper.stop(context, McpControlBridgeService::class.java, SERVICE_TAG)
        }
    }
}

/** [McpForegroundBridge] 的 Android 实现。 */
class AndroidMcpForegroundBridge(context: Context) : McpForegroundBridge {
    private val appContext = context.applicationContext

    override fun startForeground(): Boolean = McpControlBridgeService.start(appContext)

    override fun stopForeground() {
        McpControlBridgeService.stop(appContext)
    }
}
