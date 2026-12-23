package com.aliothmoon.maafw.bot

import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.AppShutdownCoordinator
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.LocalizedTextRenderer
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.service.BridgeForegroundConfig
import com.aliothmoon.maafw.service.BridgeForegroundServiceDelegate
import com.aliothmoon.maafw.service.BridgeForegroundServiceHelper
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import org.koin.android.ext.android.inject
import timber.log.Timber
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/** 多 Bot 统一前台保活服务启停抽象：生产委托 [BotForegroundHost]，纯 JVM 单测注入替身。 */
interface BotForegroundBridge {
    fun startForeground(): Boolean
    fun stopForeground()
}

/** 聚合全部 5 大 Bot（QQ / WeChat / Telegram / Discord / KOOK）实时会话态的前台保活不可变快照。 */
@Immutable
data class BotForegroundHostState(
    val sessions: Map<String, BotSessionSnapshot> = emptyMap(),
    val fgsActive: Boolean = false,
    val fgsDegraded: Boolean = false,
) {
    private val orderedActive: List<BotSessionSnapshot>
        get() = BotPlatformIds.ALL_ORDERED.mapNotNull { id ->
            sessions[id]?.takeIf { it.isActiveOrConnecting }
        } + sessions.values.filter { snap ->
            snap.platformId !in BotPlatformIds.ALL_ORDERED && snap.isActiveOrConnecting
        }

    val activePlatformIds: List<String> get() = orderedActive.map { it.platformId }
    val onlinePlatformIds: List<String> get() = orderedActive.filter { it.state == BotSessionState.ONLINE }.map { it.platformId }
    val reconnectingPlatformIds: List<String> get() = orderedActive.filter { it.state == BotSessionState.RECONNECTING }.map { it.platformId }
    val connectingPlatformIds: List<String> get() = orderedActive.filter { it.state == BotSessionState.CONNECTING }.map { it.platformId }
    val shouldStayAlive: Boolean get() = activePlatformIds.isNotEmpty()
}

/** 多 Bot 前台保活通知栏本地化文案包（零 Context 依赖，便于纯 JVM 断言）。 */
data class BotForegroundLabels(
    val channelName: String = "Remote Bot Command Listeners",
    val channelDesc: String = "Keeps active remote bot listeners alive while explicitly enabled",
    val title: String = "Bot Command Listeners Active",
    val bodyOnlineFmt: String = "Online: %1\$s",
    val bodyReconnectingFmt: String = "Reconnecting: %1\$s",
    val bodyConnectingFmt: String = "Connecting: %1\$s",
    val bodyMixedFmt: String = "Online: %1\$s \u00B7 Syncing: %2\$s",
    val actionStop: String = "Stop All",
    val platformNames: Map<String, String> = mapOf(
        BotPlatformIds.QQ to "QQ Bot",
        BotPlatformIds.WECHAT to "WeChat",
        BotPlatformIds.TELEGRAM to "Telegram",
        BotPlatformIds.DISCORD to "Discord",
        BotPlatformIds.KOOK to "KOOK",
    ),
    private val renderText: ((UiText) -> String)? = null,
) {
    fun platformLabel(platformId: String): String = platformNames[platformId] ?: platformId

    fun formatOnline(names: String): String =
        renderText?.invoke(uiTextOf(R.string.bot_fgs_body_online_fmt, names))
            ?: safeFmt(bodyOnlineFmt, names)

    fun formatReconnecting(names: String): String =
        renderText?.invoke(uiTextOf(R.string.bot_fgs_body_reconnecting_fmt, names))
            ?: safeFmt(bodyReconnectingFmt, names)

    fun formatConnecting(names: String): String =
        renderText?.invoke(uiTextOf(R.string.bot_fgs_body_connecting_fmt, names))
            ?: safeFmt(bodyConnectingFmt, names)

    fun formatMixed(onlineNames: String, syncingNames: String): String =
        renderText?.invoke(uiTextOf(R.string.bot_fgs_body_mixed_fmt, onlineNames, syncingNames))
            ?: safeFmt(bodyMixedFmt, onlineNames, syncingNames)

    private fun safeFmt(pattern: String, vararg args: Any): String =
        runCatching { String.format(Locale.US, pattern, *args) }.getOrElse { args.joinToString(" ") }

    companion object {
        fun resolve(renderText: (UiText) -> String): BotForegroundLabels = BotForegroundLabels(
            channelName = renderText(uiTextOf(R.string.bot_fgs_channel_name)),
            channelDesc = renderText(uiTextOf(R.string.bot_fgs_channel_desc)),
            title = renderText(uiTextOf(R.string.bot_fgs_title)),
            actionStop = renderText(uiTextOf(R.string.bot_fgs_action_stop)),
            platformNames = mapOf(
                BotPlatformIds.QQ to renderText(uiTextOf(R.string.bot_platform_qq)),
                BotPlatformIds.WECHAT to renderText(uiTextOf(R.string.bot_platform_wechat)),
                BotPlatformIds.TELEGRAM to renderText(uiTextOf(R.string.bot_platform_telegram)),
                BotPlatformIds.DISCORD to renderText(uiTextOf(R.string.bot_platform_discord)),
                BotPlatformIds.KOOK to renderText(uiTextOf(R.string.bot_platform_kook)),
            ),
            renderText = renderText,
        )
    }
}

/**
 * 统一多 Bot 前台保活协调器（纯 Kotlin，可离线单测）。
 *
 * - 实时合并 QQ / WeChat / Telegram / Discord / KOOK 五大 [BotBridge.statusFlow]；
 * - 只要至少一个 Bot 处于活跃态（`CONNECTING`/`ONLINE`/`RECONNECTING`）即拉起 [BotForegroundHost]；
 * - 当全部 Bot 均停止或应用停机时自动撤除前台保活服务，绝不因关闭单一平台而误杀其他在线平台。
 */
class BotForegroundCoordinator(
    private val bridges: List<BotBridge>,
    private val foregroundBridge: BotForegroundBridge,
    private val appScope: CoroutineScope,
    private val settingsManager: NotificationSettingsManager? = null,
    private val onForegroundChangedHook: ((active: Boolean, degraded: Boolean) -> Unit)? = null,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val isAppShuttingDown: () -> Boolean = { AppShutdownCoordinator.isShuttingDown },
) {
    private val started = AtomicBoolean(false)
    private val runtimeStopped = AtomicBoolean(false)
    private val fgsStartedByHost = AtomicBoolean(false)

    @Volatile
    private var observeJob: Job? = null

    private val _state = MutableStateFlow(
        BotForegroundHostState(
            sessions = bridges.associate { it.platformId to it.statusFlow.value },
        ),
    )
    val state: StateFlow<BotForegroundHostState> = _state.asStateFlow()

    /** 幂等开始订阅全部 Bot 桥状态；默认全关时零 FGS 启动。 */
    fun start() {
        if (runtimeStopped.get() || isAppShuttingDown()) return
        if (!started.compareAndSet(false, true)) return
        if (bridges.isEmpty()) return
        observeJob = appScope.launch(ioDispatcher) {
            combine(bridges.map { it.statusFlow }) { snapshots ->
                snapshots.associateBy { it.platformId }
            }.collect { sessionMap ->
                reconcileSessions(sessionMap)
            }
        }
    }

    /** 立即按当前各桥状态同步一次（供受控场景与单测使用）。 */
    fun syncNow() {
        val currentMap = bridges.associate { it.platformId to it.statusFlow.value }
        reconcileSessions(currentMap)
    }

    private fun reconcileSessions(sessionMap: Map<String, BotSessionSnapshot>) {
        val stopping = runtimeStopped.get() || isAppShuttingDown()
        val hasActive = !stopping && sessionMap.values.any { it.isActiveOrConnecting }
        _state.update { current ->
            current.copy(
                sessions = sessionMap,
                fgsActive = if (!hasActive) false else current.fgsActive,
                fgsDegraded = if (!hasActive) false else current.fgsDegraded,
            )
        }
        if (hasActive) {
            if (fgsStartedByHost.compareAndSet(false, true)) {
                val ok = runCatching { foregroundBridge.startForeground() }.getOrDefault(false)
                if (!ok) {
                    fgsStartedByHost.set(false)
                    onForegroundServiceStateChanged(active = false, degraded = true)
                }
            }
        } else {
            if (fgsStartedByHost.compareAndSet(true, false)) {
                runCatching { foregroundBridge.stopForeground() }
            }
        }
    }

    /** 仅当所有活跃 Bot 均已退出时才停止 FGS（供单平台桥接停机回调调用，防止误杀其他在线平台）。 */
    fun requestStopIfIdle() {
        if (!shouldServiceStayAlive()) {
            fgsStartedByHost.set(false)
            runCatching { foregroundBridge.stopForeground() }
        }
    }

    /** 由 [BotForegroundHost] 回调，同步真实 FGS 保活/降级态并广播给关心该状态的桥接器。 */
    fun onForegroundServiceStateChanged(active: Boolean, degraded: Boolean) {
        if (!active) {
            fgsStartedByHost.set(false)
        }
        _state.update { current ->
            if (!current.shouldStayAlive && !active) {
                current.copy(fgsActive = false, fgsDegraded = false)
            } else {
                current.copy(fgsActive = active, fgsDegraded = degraded)
            }
        }
        onForegroundChangedHook?.invoke(active, degraded)
    }

    /** 前台保活服务是否仍应存活。 */
    fun shouldServiceStayAlive(snapshot: BotForegroundHostState = _state.value): Boolean =
        !runtimeStopped.get() && !isAppShuttingDown() && snapshot.shouldStayAlive

    /** 通知栏「停止监听」动作：持久化关闭全部 Bot 指令监听开关并断开活跃连接（保留订阅协程，同进程重开可立即恢复）。 */
    fun stopAllListenersByUser() {
        appScope.launch(ioDispatcher) {
            settingsManager?.let { mgr ->
                runCatching {
                    mgr.update { current ->
                        current.copy(
                            qqBotCommandListenerEnabled = "false",
                            wechatCommandListenerEnabled = "false",
                            telegramCommandListenerEnabled = "false",
                            discordCommandListenerEnabled = "false",
                            kookCommandListenerEnabled = "false",
                        )
                    }
                }.onFailure {
                    Timber.w(it, "BotForegroundCoordinator: failed to persist listener disable flags")
                }
            }
            bridges.forEach { bridge ->
                runCatching { bridge.disableByUser() }
            }
            fgsStartedByHost.set(false)
            _state.update { it.copy(fgsActive = false, fgsDegraded = false) }
            runCatching { foregroundBridge.stopForeground() }
        }
    }

    /** 应用停机清理：取消监听并立即停掉 FGS，绝不改写持久化开关。 */
    fun shutdownRuntime() {
        runtimeStopped.set(true)
        observeJob?.cancel()
        observeJob = null
        started.set(false)
        fgsStartedByHost.set(false)
        _state.update { it.copy(fgsActive = false, fgsDegraded = false) }
        runCatching { foregroundBridge.stopForeground() }
    }

    companion object {
        /** 动态聚合当前活跃 Bot 平台状态为简洁清晰的单行通知正文。 */
        fun formatNotificationBody(
            state: BotForegroundHostState,
            labels: BotForegroundLabels = BotForegroundLabels(),
        ): String {
            val online = state.onlinePlatformIds.map(labels::platformLabel)
            val reconnecting = state.reconnectingPlatformIds.map(labels::platformLabel)
            val connecting = state.connectingPlatformIds.map(labels::platformLabel)
            val syncing = reconnecting + connecting

            return when {
                online.isNotEmpty() && syncing.isNotEmpty() ->
                    labels.formatMixed(online.joinToString(" \u00B7 "), syncing.joinToString(" \u00B7 "))

                online.isNotEmpty() ->
                    labels.formatOnline(online.joinToString(" \u00B7 "))

                reconnecting.isNotEmpty() ->
                    labels.formatReconnecting(reconnecting.joinToString(" \u00B7 "))

                connecting.isNotEmpty() ->
                    labels.formatConnecting(connecting.joinToString(" \u00B7 "))

                else ->
                    labels.formatConnecting(labels.platformLabel(BotPlatformIds.QQ))
            }
        }
    }
}

/**
 * 统一多 Bot 远程指令监听前台保活服务（`foregroundServiceType="specialUse"`）。
 *
 * 演进自 `QqBotGatewayService`，动态聚合 QQ / WeChat / Telegram / Discord / KOOK 全部启用中的
 * Bot 指令监听器状态，共用独立通知槽位 ID `1202`（与 `RunForegroundService` 及 `McpControlBridgeService` 严格隔离）。
 */
class BotForegroundHost : Service() {

    private val coordinator: BotForegroundCoordinator by inject()
    private val textRenderer: LocalizedTextRenderer by inject()

    private val delegate by lazy {
        BridgeForegroundServiceDelegate(
            service = this,
            config = CONFIG,
            stateFlow = coordinator.state,
            shouldStayAlive = { state -> coordinator.shouldServiceStayAlive(state) },
            onStopAction = { coordinator.stopAllListenersByUser() },
            onForegroundStateChanged = { active, degraded ->
                coordinator.onForegroundServiceStateChanged(active = active, degraded = degraded)
            },
            channelName = { BotForegroundLabels.resolve(textRenderer::render).channelName },
            channelDescription = { BotForegroundLabels.resolve(textRenderer::render).channelDesc },
            notificationTitle = { BotForegroundLabels.resolve(textRenderer::render).title },
            notificationBody = { state ->
                val labels = BotForegroundLabels.resolve(textRenderer::render)
                BotForegroundCoordinator.formatNotificationBody(state, labels)
            },
            stopActionLabel = { BotForegroundLabels.resolve(textRenderer::render).actionStop },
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
        const val ACTION_STOP_ALL_BOTS: String = "com.aliothmoon.maafw.bot.ACTION_STOP_ALL_BOTS"
        private const val SERVICE_TAG: String = "BotForegroundHost"

        /** 与 `RunForegroundService`（1001..1120）及 `McpControlBridgeService`（1201）严格隔开。 */
        const val NOTIFICATION_ID: Int = 1202

        private val CONFIG = BridgeForegroundConfig(
            serviceTag = SERVICE_TAG,
            taskRemovedReason = "bot_foreground_host_task_removed",
            channelId = "bot_foreground_host",
            notificationId = NOTIFICATION_ID,
            requestCodeOpen = 12020,
            requestCodeStop = 12021,
            stopAction = ACTION_STOP_ALL_BOTS,
        )

        fun start(context: Context): Boolean =
            BridgeForegroundServiceHelper.start(context, BotForegroundHost::class.java, SERVICE_TAG)

        fun stop(context: Context) {
            BridgeForegroundServiceHelper.stop(context, BotForegroundHost::class.java, SERVICE_TAG)
        }
    }
}

/** [BotForegroundBridge] 的 Android 生产实现。 */
class AndroidBotForegroundBridge(context: Context) : BotForegroundBridge {
    private val appContext = context.applicationContext

    override fun startForeground(): Boolean = BotForegroundHost.start(appContext)

    override fun stopForeground() {
        BotForegroundHost.stop(appContext)
    }
}
