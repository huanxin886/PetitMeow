package com.aliothmoon.maafw.notification

import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.bot.BotSessionSnapshot
import com.aliothmoon.maafw.domain.EventNotificationLevel
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.live.LiveBackend
import com.aliothmoon.maafw.notification.live.LiveCapability
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayState
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionSnapshot
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig

/**
 * 通知设置页的聚合态
 *
 * [settings] 整份带着走而不是拆成几十个字段：这一页就是那份 data class 的编辑面，
 * 拆开只会让每加一个渠道都要动三处
 */
@Immutable
data class NotificationUiState(
    val settings: NotificationSettings = NotificationSettings(),
    val enabledProviders: Set<String> = emptySet(),
    /** 暂停自动推送但保留凭据与测试发送能力的渠道 id 集合 */
    val pausedAutoProviders: Set<String> = emptySet(),
    val eventLevel: EventNotificationLevel = EventNotificationLevel.DEFAULT,
    /** 运行通知：本机能力与实际生效的方式；首次读出来之前为 null */
    val live: LiveCapability? = null,
    /** 运行通知：用户选的方式；null 是没选过 */
    val livePreference: LiveBackend? = null,
    /** QQ 官方 Bot 是否已保存加密 AppSecret（绝不向 UI 暴露明文密钥） */
    val qqBotHasSecret: Boolean = false,
    /** QQ 官方 Bot 私聊指令 WebSocket 网关实时状态 */
    val qqBotGatewayState: QqBotGatewayState = QqBotGatewayState(),
    /** Telegram / Discord / KOOK 是否已保存 Keystore 加密 Bot Token（绝不向 UI 回显明文） */
    val telegramHasSecret: Boolean = false,
    val discordHasSecret: Boolean = false,
    val kookHasSecret: Boolean = false,
    /** Telegram 双向远程指令监听实时运行态 */
    val telegramListenerRunning: Boolean = false,
    /** Discord 双向远程指令监听实时运行态 */
    val discordListenerRunning: Boolean = false,
    /** KOOK 双向远程指令监听实时运行态 */
    val kookListenerRunning: Boolean = false,
    /** Phase U4：五大 Bot 统一 8 态会话快照映射（`platformId -> BotSessionSnapshot`） */
    val botSessions: Map<String, BotSessionSnapshot> = emptyMap(),
    /** 微信 ClawBot 脱敏会话快照（#1098 E4） */
    val wechatSession: WeChatSessionSnapshot = WeChatSessionSnapshot(),
    /** 星订单整点提醒实时运行态（#632） */
    val starOrderState: StarOrderReminderState = StarOrderReminderState(),
    /** Phase U3：已解析的统一通知策略配置快照 */
    val unifiedPolicy: UnifiedNotificationPolicyConfig = UnifiedNotificationPolicyConfig(),
    /** Phase U3：来自 PI 工程目录的本地化任务展示名映射（`taskId -> displayLabel`） */
    val taskCatalogLabels: Map<String, String> = emptyMap(),
)

sealed interface NotificationIntent {
    /** 改推送配置的任意字段；transform 在当前值上做 copy */
    data class UpdateSettings(val transform: NotificationSettings.() -> NotificationSettings) :
        NotificationIntent

    /** Phase U3：原子更新统一通知策略（任务过滤/节流/免打扰/模板）并同步落盘镜像字段 */
    data class UpdateUnifiedPolicy(
        val transform: (UnifiedNotificationPolicyConfig) -> UnifiedNotificationPolicyConfig,
    ) : NotificationIntent

    data class ToggleProvider(val id: String, val enabled: Boolean) : NotificationIntent

    /** 独立开关单个已启用渠道是否参与自动推送（不影响凭据保存与手动测试） */
    data class ToggleProviderAutoPush(val id: String, val autoPushEnabled: Boolean) : NotificationIntent

    data class SetEventLevel(val level: EventNotificationLevel) : NotificationIntent

    /** 走系统通知那条链发一条样例，验的是通知权限与档位 */
    data class SendInternalTest(val title: String, val body: String) : NotificationIntent

    /** 投给全部已启用渠道，逐条回结果 */
    data class SendExternalTest(val title: String, val body: String) : NotificationIntent

    data class SetLiveBackend(val backend: LiveBackend) : NotificationIntent

    /** 从系统设置回来时重读：焦点通知、实时更新、通知权限都可能刚改过 */
    data object RefreshLiveCapability : NotificationIntent

    /** 按当前生效的方式发一条假进度 */
    data class SendLiveTest(val title: String, val body: String) : NotificationIntent

    /** 保存并加密 QQ Bot AppSecret（绝不落明文 DataStore） */
    data class SaveQqBotSecret(val secret: String) : NotificationIntent

    /** 清除已保存的 QQ Bot 加密 AppSecret 并清理内存 Token */
    data object ClearQqBotSecret : NotificationIntent

    /** 手动触发 QQ Bot 网关重连 */
    data object RetryQqBotGateway : NotificationIntent

    /** 保存并加密微信 ClawBot Bot Token（#681/#1098） */
    data class SaveWeChatToken(val token: String) : NotificationIntent

    /** 清除已保存的微信 ClawBot 加密凭据并退出换绑/错误态 */
    data object ClearWeChatToken : NotificationIntent

    /** 进入微信 ClawBot 换绑流程 */
    data object BeginWeChatRebind : NotificationIntent

    /** 取消微信 ClawBot 换绑流程 */
    data object CancelWeChatRebind : NotificationIntent

    /** Phase U4：保存并加密 Telegram / Discord / KOOK Bot Token 至 Keystore 加密库 */
    data class SaveBotToken(val platformId: String, val token: String) : NotificationIntent

    /** Phase U4：清除已保存的 Telegram / Discord / KOOK 加密 Bot Token */
    data class ClearBotToken(val platformId: String) : NotificationIntent

    /** Phase U4：手动触发指定平台 Bot 桥接重连 */
    data class ReconnectBot(val platformId: String) : NotificationIntent
}

sealed interface NotificationEffect {
    data class ShowMessage(val message: UiText) : NotificationEffect
}

/**
 * 定时没跑起来时发哪一档：多半没人看着界面，只能靠通知
 *
 * 用户自己在倒计时里取消的不发，调用方直接不来
 */
enum class ScheduleNotice {
    /** 已有一轮在跑之类，量大且多在预期内：只发系统通知，不外推 */
    SKIPPED,

    /** 按「出错」开关外推 */
    FAILED,

    /** 后端没就绪拦下的失败：顶替「Shizuku 未运行」那条提前提醒，同带打开 Shizuku 的按钮 */
    BACKEND_DOWN,
}
