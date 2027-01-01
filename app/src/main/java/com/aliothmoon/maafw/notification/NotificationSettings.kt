package com.aliothmoon.maafw.notification

import com.aliothmoon.preferences.PrefKey
import com.aliothmoon.preferences.PrefSchema

/**
 * 外部推送的全部配置，单独一个 Preferences DataStore
 *
 * 不并进 `AppSettings`：这里是几十个字段的凭据表，随渠道增删而变；混进去会让每加一个
 * 渠道就动一次 app 全局设置的 schema。也不进 `UserConfiguration`——那是运行配置的聚合根，
 * schemaVersion 不符即整体重置，用户填的 token 不该跟着丢
 *
 * 字段一律 String（与 [com.aliothmoon.maafw.settings.AppSettings] 同一取舍）：
 * `@PrefSchema` 按字段类型选 preferencesKey，布尔以 "true"/"false" 文本落盘，
 * 改默认值不会让老数据变成非法值
 *
 * **敏感凭据落盘加密**：渠道密钥、Token、密码与自定义 Webhook URL/Headers 经
 * [com.aliothmoon.maafw.security.CredentialCipher]（Android Keystore AES-256-GCM）加密后落盘；
 * QQ Bot 与微信 ClawBot 令牌另行隔离于独立加密 SharedPreferences；导出配置时仍须排除全部凭据。
 */
@PrefSchema(name = "NotificationSettings")
data class NotificationSettings(
    @PrefKey(default = "true") val sendOnComplete: String = "true",
    @PrefKey(default = "true") val sendOnError: String = "true",
    @PrefKey(default = "false") val sendOnServiceDied: String = "false",
    /** 手动点击停止任务时是否外推报告；默认关，保持既有行为不变 */
    @PrefKey(default = "false") val sendOnManualStop: String = "false",
    /** 报告附带本轮钓鱼统计六项小结（及可用时的合规收益估算） */
    @PrefKey(default = "true") val includeFishingSummary: String = "true",
    /** 简洁版式：只留状态、耗时与关键计数，省略逐项清单与长日志 */
    @PrefKey(default = "false") val compactReport: String = "false",
    /** 长挂机运行期间定时汇报进度开关 */
    @PrefKey(default = "false") val progressNotifyEnabled: String = "false",
    /** 定时进度汇报间隔（分钟，合法区间 1..1440，默认 30） */
    @PrefKey(default = "30") val progressNotifyIntervalMinutes: String = "30",
    /** 钓鱼 5 分钟无渔获异常提醒（按任务独立计时，默认关闭） */
    @PrefKey(default = "false") val noCatchNotifyEnabled: String = "false",
    /** 垂钓出璀璨鱼即时外推提醒（默认开启） */
    @PrefKey(default = "true") val radiantCatchNotifyEnabled: String = "true",
    /** 伐木任务定时进度播报开关 */
    @PrefKey(default = "false") val woodcuttingIntervalNotifyEnabled: String = "false",
    /** 伐木定时进度播报间隔（分钟，合法区间 1..1440，默认 30） */
    @PrefKey(default = "30") val woodcuttingIntervalMinutes: String = "30",
    /** 星海集市大桥垂钓定时进度播报开关 */
    @PrefKey(default = "false") val bazaarFishingIntervalNotifyEnabled: String = "false",
    /** 星海集市大桥垂钓定时进度播报间隔（分钟，合法区间 1..1440，默认 30） */
    @PrefKey(default = "30") val bazaarFishingIntervalMinutes: String = "30",
    @PrefKey(default = "false") val includeLogDetails: String = "false",
    /** 完成推送附带结束时的画面；默认关：屏上可能有账号信息 */
    @PrefKey(default = "false") val attachScreenshot: String = "false",
    /** 完成推送附带截图时自动涂黑右下角游戏 UID；默认开，保护群聊场景隐私，开启时脱敏失败 fail-closed 绝不外发原图 */
    @PrefKey(default = "true") val maskNotificationScreenshotUid: String = "true",

    /** 已启用渠道的 id，逗号分隔；顺序即发送顺序 */
    @PrefKey(default = "") val enabledProviders: String = "",
    /** 暂停自动推送的渠道 id，逗号分隔；保留凭据且仍可发送测试通知 */
    @PrefKey(default = "") val pausedAutoProviders: String = "",

    @PrefKey(default = "") val serverChanSendKey: String = "",
    @PrefKey(default = "") val discordBotToken: String = "",
    @PrefKey(default = "") val discordUserId: String = "",
    @PrefKey(default = "") val discordWebhookUrl: String = "",
    @PrefKey(default = "") val smtpServer: String = "",
    @PrefKey(default = "") val smtpPort: String = "",
    @PrefKey(default = "") val smtpUser: String = "",
    @PrefKey(default = "") val smtpPassword: String = "",
    /** true = 隐式 SSL/TLS（常见端口 465）；false = 强制 STARTTLS（常见端口 587），两者均强制校验证书主机名，禁止明文降级 */
    @PrefKey(default = "true") val smtpUseSsl: String = "true",
    @PrefKey(default = "false") val smtpRequireAuthentication: String = "false",
    @PrefKey(default = "") val smtpFrom: String = "",
    @PrefKey(default = "") val smtpTo: String = "",
    @PrefKey(default = "https://api.day.app") val barkServer: String = "https://api.day.app",
    @PrefKey(default = "") val barkSendKey: String = "",
    @PrefKey(default = "") val telegramBotToken: String = "",
    @PrefKey(default = "") val telegramChatId: String = "",
    @PrefKey(default = "") val telegramTopicId: String = "",
    /** Telegram 群组/Forum 远控管理员用户 ID 白名单（逗号分隔）；群组/Forum 未配置时默认 Fail-Closed，私聊留空兼容沿用 telegramChatId */
    @PrefKey(default = "") val telegramAdminUserId: String = "",
    @PrefKey(default = "") val dingTalkAccessToken: String = "",
    @PrefKey(default = "") val dingTalkSecret: String = "",
    @PrefKey(default = "") val kookBotToken: String = "",
    @PrefKey(default = "") val kookTargetId: String = "",
    @PrefKey(default = "false") val kookDirectMessage: String = "false",
    /** KOOK 远控管理员用户 ID 白名单（逗号分隔）；频道模式未配置时默认 Fail-Closed，私聊模式留空兼容沿用 kookTargetId */
    @PrefKey(default = "") val kookAdminUserId: String = "",
    @PrefKey(default = "") val qmsgServer: String = "",
    @PrefKey(default = "") val qmsgKey: String = "",
    @PrefKey(default = "") val qmsgUser: String = "",
    @PrefKey(default = "") val qmsgBot: String = "",
    @PrefKey(default = "") val qmsgV3Key: String = "",
    @PrefKey(default = "") val qmsgV3Group: String = "",
    @PrefKey(default = "") val gotifyServer: String = "",
    @PrefKey(default = "") val gotifyToken: String = "",
    @PrefKey(default = "") val customWebhookUrl: String = "",
    @PrefKey(default = "") val customWebhookHeaders: String = "",
    @PrefKey(default = "") val customWebhookBody: String = "",
    /** Custom Webhook 内网/CGNAT 显式授权开关（默认关闭；开启后仍硬拒云元数据与链路本地地址） */
    @PrefKey(default = "false") val customWebhookAllowLocalNetwork: String = "false",
    // QQ 官方 Bot 配置（AppSecret 走独立 Keystore 加密存储，不落明文 DataStore）
    @PrefKey(default = "") val qqBotAppId: String = "",
    @PrefKey(default = "") val qqBotOwnerOpenId: String = "",
    @PrefKey(default = "false") val qqBotSandbox: String = "false",
    /** "auto" | "plain" | "template" */
    @PrefKey(default = "auto") val qqBotMarkdownMode: String = "auto",
    @PrefKey(default = "") val qqBotMarkdownTemplateId: String = "",
    /** 私聊 WebSocket 指令监听总开关：默认关闭，严守零静默联网红线 */
    @PrefKey(default = "false") val qqBotCommandListenerEnabled: String = "false",
    /** Telegram Bot getUpdates 双向指令监听总开关：默认关闭，严守零静默联网红线 */
    @PrefKey(default = "false") val telegramCommandListenerEnabled: String = "false",
    /** Discord Bot Gateway v10 双向指令监听总开关：默认关闭，严守零静默联网红线 */
    @PrefKey(default = "false") val discordCommandListenerEnabled: String = "false",
    /** KOOK Bot WebSocket 双向指令监听总开关：默认关闭，严守零静默联网红线 */
    @PrefKey(default = "false") val kookCommandListenerEnabled: String = "false",
    /** 微信 ClawBot 双向指令监听总开关：默认关闭，严守零静默联网红线（Bot Token 走独立加密存储） */
    @PrefKey(default = "false") val wechatCommandListenerEnabled: String = "false",
    @PrefKey(default = "") val wechatApiBaseUrl: String = "",
    @PrefKey(default = "") val wechatOwnerUserId: String = "",
    /** 星订单整点提醒总开关（#632）：默认关闭，无需连接游戏控制器即可独立运行 */
    @PrefKey(default = "false") val starOrderReminderEnabled: String = "false",
    /** 星订单整点提醒本机静音开关（#632）：仅静音本机提示音，不影响外部推送 */
    @PrefKey(default = "false") val starOrderReminderMuted: String = "false",
    /** 星订单整点提醒同步外部通知开关（#632）：复用已启用自动推送渠道 */
    @PrefKey(default = "true") val starOrderExternalNotifyEnabled: String = "true",
    /** 星订单钓鱼巡逻间隙自动查单开关（#1268）：默认关闭，仅在鱼塘/海岸钓鱼巡逻空档查单 */
    @PrefKey(default = "false") val starOrderFishingAutoCheckEnabled: String = "false",
    /** 星订单最低基础报酬筛选门槛（#1268）：仅按基础报酬过滤（默认 600） */
    @PrefKey(default = "600") val starOrderMinBaseReward: String = "600",
    /** 星订单免打扰开关（#1268）：启用后在指定小时段静默 */
    @PrefKey(default = "false") val starOrderQuietEnabled: String = "false",
    /** 星订单多段免打扰时段（#1268）：逗号分隔的 `from-until` 小时段（支持跨午夜，如 `23-8,12-14`） */
    @PrefKey(default = "23-8") val starOrderQuietPeriods: String = "23-8",
    /** Phase U3：统一通知策略 JSON（任务白/黑名单、节流/合并、全局免打扰、单渠道覆写与模板配置） */
    @PrefKey(default = "") val unifiedPolicyJson: String = "",
    /** Phase U3：一轮任务启动时是否推送 RUN_STARTED 通知（默认关闭，兼容旧行为） */
    @PrefKey(default = "false") val sendOnStart: String = "false",
    /** Phase U3：看门狗/风控/过热告警是否同步外推（默认关闭，仅系统通知，兼容旧行为） */
    @PrefKey(default = "false") val externalAlertPushEnabled: String = "false",
    /** Phase U3：达到运行时长上限停机时是否同步外推（默认关闭，仅系统通知，兼容旧行为） */
    @PrefKey(default = "false") val externalTimeLimitPushEnabled: String = "false",
    /** Phase U3：统一通知品牌前缀（默认 PetitMeow，可由用户自定义） */
    @PrefKey(default = "PetitMeow") val brandPrefix: String = "PetitMeow",
    /** Phase U3：通用通知模板预设（default / compact / detailed / custom） */
    @PrefKey(default = "default") val templatePreset: String = "default",
    /** Phase U3：自定义标题模板（仅 preset=custom 时生效） */
    @PrefKey(default = "") val customTitleTemplate: String = "",
    /** Phase U3：自定义正文模板（仅 preset=custom 时生效） */
    @PrefKey(default = "") val customBodyTemplate: String = "",
)
