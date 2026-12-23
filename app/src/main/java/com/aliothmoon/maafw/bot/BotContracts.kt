package com.aliothmoon.maafw.bot

import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.i18n.UiText
import kotlinx.coroutines.flow.StateFlow

/** 统一 Bot 平台标识常量（与外部推送渠道 ID 保持严格一致）。 */
object BotPlatformIds {
    const val QQ: String = "QQBot"
    const val WECHAT: String = "WeChatClawBot"
    const val TELEGRAM: String = "Telegram"
    const val DISCORD: String = "Discord"
    const val KOOK: String = "KOOK"

    val ALL_ORDERED: List<String> = listOf(QQ, WECHAT, TELEGRAM, DISCORD, KOOK)
}

/** Bot 入站长连接传输模式。 */
enum class BotTransportMode {
    WEBSOCKET,
    LONG_POLLING,
}

/** Bot 平台交互与投递能力声明。 */
@Immutable
data class BotCapabilities(
    val transportMode: BotTransportMode,
    val supportsButtons: Boolean = false,
    val supportsProactivePush: Boolean = true,
    val supportsPassiveReply: Boolean = true,
)

/**
 * 统一 Bot 会话 8 态生命周期模型（QQ / WeChat / Telegram / Discord / KOOK 共用）。
 *
 * 与前端状态芯片、前台保活聚合服务共享同一权威枚举，消除各平台自定义枚举漂移。
 */
enum class BotSessionState {
    /** 开关未开启或应用已进入停机清理。 */
    DISABLED,

    /** 开关已开启，但缺少必需的 AppID / Token / Endpoint 等配置。 */
    MISSING_CONFIG,

    /** 正在发起首次握手、网关鉴权或长轮询建连。 */
    CONNECTING,

    /** 会话在线，正常接收并分发入站指令。 */
    ONLINE,

    /** 遇到瞬态网络/网关波动，正在执行指数退避重连。 */
    RECONNECTING,

    /** 自动推送/渠道被用户临时暂停，仍保留凭据等待恢复。 */
    PAUSED,

    /** 远端平台撤销/吊销绑定或凭据（如 HTTP 401/403、微信 REVOKED），需用户重新绑定。 */
    REVOKED,

    /** 遭遇不可恢复协议错误、封禁或本地凭据落盘故障而停止重连。 */
    ERROR,
    ;

    val isOnline: Boolean
        get() = this == ONLINE

    val isActiveOrConnecting: Boolean
        get() = this == CONNECTING || this == ONLINE || this == RECONNECTING
}

/**
 * 跨平台统一不可变 Bot 会话状态快照（绝不含任何密钥、Token 或明文用户凭据）。
 */
@Immutable
data class BotSessionSnapshot(
    val platformId: String,
    val state: BotSessionState = BotSessionState.DISABLED,
    val lastError: UiText? = null,
    val errorCode: String? = null,
    val closeCode: Int? = null,
    val receivedCommands: Long = 0L,
    val fgsActive: Boolean = false,
    val fgsDegraded: Boolean = false,
    val updatedAtMs: Long = 0L,
) {
    val isOnline: Boolean get() = state.isOnline
    val isActiveOrConnecting: Boolean get() = state.isActiveOrConnecting
}

/**
 * 统一 Bot 桥接契约（QQ / WeChat / Telegram / Discord / KOOK 全部实现）。
 *
 * - 严守零静默联网红线：[start] 仅注册配置与状态订阅，在用户未显式开启监听前不得产生网络请求；
 * - [stop] 必须立即取消协程、释放连接且绝不篡改用户持久化开关；
 * - [reconnect] 允许用户或上层协调器显式触发新一轮重连。
 */
interface BotBridge {
    val platformId: String
    val capabilities: BotCapabilities
    val statusFlow: StateFlow<BotSessionSnapshot>

    fun start()
    fun stop()
    fun reconnect()

    /**
     * 用户主动暂停/关闭监听（如通知栏「全部停止」快捷按钮）：
     * 仅断开当前活跃连接与状态，**保留配置订阅协程且不进入永久进程停机态**，
     * 以便同进程内用户再次打开开关时可无感恢复。
     */
    fun disableByUser() = stop()
}
