package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.privileged.ShizukuInstallHelper
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.preferences.PrefKey
import com.aliothmoon.preferences.PrefSchema

/**
 * app 级设置，与 `UserConfiguration` 分开存
 *
 * `UserConfiguration` 是运行配置的聚合根，走 schemaVersion 信封 + 版本不符即重置；
 * 提权后端这类设置不该跟着运行配置一起被重置，所以另起一个 Preferences DataStore
 *
 * 字段默认声明成 String：`@PrefSchema` 生成的 key 按字段类型选 preferencesKey，
 * 枚举与多数布尔以文本落盘，改默认值不会让老数据变成非法值（见 [AppSettingsManager] 的解析）；
 * 仅内部一次性迁移完成标记或明确无需兼容旧文本键值的新增本机非便携实验开关允许直接使用原生 Boolean。
 */
@PrefSchema
data class AppSettings(
    /** [com.aliothmoon.maafw.domain.RemoteBackend] 的 name */
    @PrefKey(default = "SHIZUKU")
    val startupBackend: String = "SHIZUKU",

    /** 用户在引导弹窗上点过「不再提醒」 */
    @PrefKey(default = "false")
    val skipShizukuCheck: String = "false",

    /** Shizuku 管理器的包名；有 ROM 内置了自己的分发，允许指到别处 */
    @PrefKey(default = ShizukuInstallHelper.SHIZUKU_PACKAGE)
    val shizukuLaunchPackage: String = ShizukuInstallHelper.SHIZUKU_PACKAGE,

    /** 首页是否显示「打开 Shizuku」快捷入口 */
    @PrefKey(default = "true")
    val shizukuShortcutEnabled: String = "true",

    /** [com.aliothmoon.maafw.domain.RunMode] 的 name */
    @PrefKey(default = "BACKGROUND")
    val runMode: String = "BACKGROUND",

    /** [com.aliothmoon.maafw.domain.OverlayControlMode] 的 name；仅前台模式生效 */
    @PrefKey(default = "FLOAT_BALL")
    val overlayControlMode: String = "FLOAT_BALL",

    /** 后台模式运行期是否自动盖上屏保；默认关，盖住整块屏幕这种事要用户先点头 */
    @PrefKey(default = "false")
    val screenSaverEnabled: String = "false",

    /** 任务运行期间同时按下音量 + / - 组合键紧急停止任务；默认开启，需启用无障碍服务 */
    @PrefKey(default = "true")
    val volumeKeyEmergencyStop: String = "true",

    /** 运行期间自动启用内置漆黑屏保（纯黑 OLED 遮罩保持亮屏，绝不切断硬件电源）；默认关闭 */
    @PrefKey(default = "false")
    val blackScreensaverAutoEnabled: String = "false",

    /**
     * 跑完自动强停目标应用的**全局**开关；开了就一律关，含手动 Start 那轮
     *
     * 与 `ScheduleStrategy.closeAppAfterTask` 并存，本项优先（见 [com.aliothmoon.maafw.runner.CloseTargetAppHook]）：
     * 规则级那条只管自己那次触发，全局这条管每一轮
     */
    @PrefKey(default = "false")
    val closeAppAfterTask: String = "false",

    /** 实验性设置：任务自动结束后倒计时关机总开关（默认关闭，不进 PORTABLE_SETTINGS） */
    @PrefKey(default = "false")
    val shutdownAfterTaskEnabled: String = "false",

    /** [com.aliothmoon.maafw.domain.ShutdownOnTaskEnd] 的 name；实验性开关关着时不生效，不进配置导出 */
    @PrefKey(default = "OFF")
    val shutdownOnTaskEnd: String = "OFF",

    /** 预览上是否画出注入的触点；默认开，关掉即不再向特权进程注册触点回调 */
    @PrefKey(default = "true")
    val touchPreviewEnabled: String = "true",

    /**
     * 后台模式虚拟屏选的 [com.aliothmoon.maafw.runner.ResolutionPreset.id]；空 = 预设列表的第一项
     *
     * 取代旧的 `resolutionPreference`（存 720P/1080P 枚举名），换了键不做迁移：
     * 旧值只是两档里选了哪档，丢了也只是回到默认档
     */
    @PrefKey(default = "")
    val resolutionPreset: String = "",

    /** [com.aliothmoon.maafw.domain.VirtualDisplayBackend] 的 name；仅 Android 14+ 后台模式有效，默认 AUTO（优先 Legacy） */
    @PrefKey(default = "AUTO")
    val virtualDisplayBackend: String = "AUTO",

    /** 后台虚拟屏分辨率策略：follow_resource（跟随资源建议）或 manual（手动固定，切资源不覆盖） */
    @PrefKey(default = "follow_resource")
    val resolutionPolicy: String = "follow_resource",

    /** 最近一次验证通过的后台虚拟屏分辨率 ID（WIDTHxHEIGHT@DPI），用于一键恢复 */
    @PrefKey(default = "")
    val lastVerifiedResolutionPreset: String = "",

    /** 调试模式：开启后给特权进程传 isDebug，记录 MaaFramework 详细日志 */
    @PrefKey(default = "false")
    val debugMode: String = "false",

    /** 运行日志三级显示掩码（Debug / Info / Warn）；空串表示升级前旧配置，首次读取继承 debugMode */
    @PrefKey(default = "")
    val runLogLevels: String = "",

    /**
     * 节点出错时把现场截图存到运行日志（logDir/on_error）
     *
     * 默认开：一张出错瞬间的图比事后复现便宜。对应 MaaGlobalOption_SaveOnError；
     * 框架核心默认 false，此项是唯一的开启途径，关了就永远不存
     */
    @PrefKey(default = "true")
    val saveOnError: String = "true",

    /** [com.aliothmoon.maafw.theme.ThemeStyle] 的 name；DEFAULT 为经典暖石蓝，ARC 为 Arc 精密视界，CUSTOM 为自定义 */
    @PrefKey(default = "DEFAULT")
    val themeStyle: String = "DEFAULT",

    /** [com.aliothmoon.maafw.theme.CustomThemeConfig] 序列化文本；仅在 themeStyle == CUSTOM 时生效 */
    @PrefKey(default = "")
    val customThemeConfig: String = "",

    /** 页面缩放：`auto` 按屏幕推荐，或 80–110 的百分比；见 [com.aliothmoon.maafw.theme.UiScale] */
    @PrefKey(default = "auto")
    val uiScale: String = "auto",

    /** 自定义背景开关；图片本身在 filesDir/backgrounds，见 [com.aliothmoon.maafw.wallpaper.WallpaperStore] */
    @PrefKey(default = "false")
    val wallpaperEnabled: String = "false",

    /** 每次换图写一个新值，图片文件名不变，靠它触发重新解码 */
    @PrefKey(default = "")
    val wallpaperToken: String = "",

    /** 以下三项都是 0–100 的百分比 */
    @PrefKey(default = "80")
    val wallpaperImageAlpha: String = "80",

    @PrefKey(default = "25")
    val wallpaperScrim: String = "25",

    @PrefKey(default = "0")
    val wallpaperBlur: String = "0",

    /**
     * [com.aliothmoon.maafw.domain.EventNotificationLevel] 的 name
     *
     * 只管「跑完了 / 出错了」这类事件通知，前台服务常驻通知与 PI 的 focus 通知不受它影响——
     * 前者是保活的载体，关掉整个执行就失去保护
     */
    @PrefKey(default = "DEFAULT")
    val eventNotificationLevel: String = "DEFAULT",

    /**
     * 运行通知的展示方式：[com.aliothmoon.maafw.notification.live.LiveBackend] 的 name；
     * 空串是没选过，按超级岛 > 实时更新 > 标准通知栏取第一档可用的
     */
    @PrefKey(default = "")
    val liveBackend: String = "",

    /** 运行通知样式，取值与语义见 [com.aliothmoon.maafw.notification.live.LiveStyle] */
    @PrefKey(default = "BOTH")
    val liveChipContent: String = "BOTH",

    @PrefKey(default = "DEFAULT")
    val liveColorScheme: String = "DEFAULT",

    /** `#RRGGBB`，只在 CUSTOM 配色下生效 */
    @PrefKey(default = "")
    val liveCustomColor: String = "",

    @PrefKey(default = "DEFAULT")
    val liveTrackerIcon: String = "DEFAULT",

    /** 自定义图标在 filesDir 里的绝对路径，只在 CUSTOM 图标下生效；设备本地，不随配置导出 */
    @PrefKey(default = "")
    val liveCustomTrackerPath: String = "",

    /**
     * 定时触发时的解锁方式：swipe / gesture / pin（见 [com.aliothmoon.maafw.domain.UnlockCredential]）
     *
     * 没有总开关：定时到点总要亮屏解锁（对齐 MaaMeow）。空串是「还没选过」，按「无密码」处理；
     * 老版本开过 PIN 解锁的用户由 WakeUnlockTypeMigration 迁成 pin，升级后不用重选
     */
    @PrefKey(default = "")
    val wakeUnlockType: String = "",

    /**
     * 解锁用的纯数字 PIN，**明文存在本 DataStore 里**
     *
     * 没上 Keystore 加密：解锁必须在特权进程里拿到明文才能注入按键，加密只是把明文
     * 挪到进程内存里晚出现一会儿，挡不住能读到 app 私有目录的攻击者。取舍写在
     * docs/scheduled-triggers.md；导出配置时必须清空这一项
     */
    @PrefKey(default = "")
    val wakeCredential: String = "",

    /** 单轮超过 [runDurationLimitMinutes] 就自动停；见 [com.aliothmoon.maafw.runner.RunDurationLimitHook] */
    @PrefKey(default = "false")
    val runDurationLimitEnabled: String = "false",

    @PrefKey(default = "${RunDurationLimit.DEFAULT_MINUTES}")
    val runDurationLimitMinutes: String = RunDurationLimit.DEFAULT_MINUTES.toString(),

    /** 单任务失败时是否继续执行队列后续任务（默认关闭，保持严格中断语义；开启后可支持关闭游戏→启动游戏自恢复链） */
    @PrefKey(default = "false")
    val continueOnTaskFailure: String = "false",

    /** 开启失败继续后的连续失败熔断上限（1..10，默认 3） */
    @PrefKey(default = "${QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES}")
    val maxConsecutiveTaskFailures: String = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES.toString(),

    /**
     * 后台虚拟屏触控失效或游戏异常重启时，是否执行 L4 受控重启与可重入任务续跑（默认关闭，用户手动管理）。
     * 属于本机运行恢复策略，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val autoRelaunchOnInputFailure: String = "false",

    /** L4 受控重启单次运行最大次数（1..5，默认 1）；属于本机恢复策略，严禁加入 PORTABLE_SETTINGS。 */
    @PrefKey(default = "${AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS}")
    val autoRelaunchMaxAttempts: String = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS.toString(),

    /**
     * 非手动停止导致的任务意外失败时，是否也尝试 L4 受控重启恢复（默认关闭，用户手动管理，仅安全可重入任务生效）。
     * 属于本机运行恢复策略，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val autoRelaunchOnUnexpectedTaskFailure: String = "false",

    /**
     * L4 重启进服并让业务任务恢复正常运行满 60 秒或顺利完成后，是否自动重置已用重启次数（默认关闭）。
     * 属于本机运行恢复策略，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val autoRelaunchResetAttemptsOnRecovery: String = "false",

    /**
     * 执行启动游戏前，若目标游戏已在后台虚拟屏主世界就绪，是否经 2 秒轻量探针短路跳过重复 StartApp（默认开启）。
     * 属于本机启动优化策略，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "true")
    val skipStartAppWhenInWorld: String = "true",

    /** 可选匿名崩溃与失败诊断遥测主开关；默认关闭，开启需经知情同意弹窗 */
    @PrefKey(default = "false")
    val telemetryEnabled: String = "false",

    /**
     * 二级优化采集开关（「帮助我们优化……」）：严格受主遥测开关门控且默认关闭；
     * 仅在用户显式同意后启用运行期 6 类脱敏涂黑截图打包上传及失败单图附带，由 [AppSettingsManager] 直接持久化读写。
     */
    @PrefKey(default = "false")
    val telemetryAttachScreenshots: String = "false",

    /**
     * 遥测知情同意所对应的隐私政策版本号（对齐上游 PR #1926 [TELEMETRY_POLICY_VERSION] = `"1.0"`）；
     * 空串表示尚未确认当前版本隐私政策，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "")
    val telemetryPolicyVersion: String = "",

    /**
     * 遥测隐私政策知情同意的确认毫秒时间戳（默认 `"0"`，须 `> 0` 才视为有效确认）；
     * 严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "0")
    val telemetryConfirmedAtMs: String = "0",

    /** 启动时自动检查更新；默认关闭，仅用户手动点击检查更新时联网 */
    @PrefKey(default = "false")
    val autoCheckUpdate: String = "false",

    /** 启动自检发现新版本后的自动下载策略，取值见 [com.aliothmoon.maafw.update.AutoDownloadPolicy]，兼容旧版布尔值 */
    @PrefKey(default = "OFF")
    val autoDownloadUpdate: String = "OFF",

    /** [UpdateChannel] 的 name */
    @PrefKey(default = "STABLE")
    val updateChannel: String = "STABLE",

    /** [com.aliothmoon.maafw.update.UpdateSource] 的 name；检查与下载都只走这一个源 */
    @PrefKey(default = "GITHUB")
    val updateSource: String = "GITHUB",

    /** 后台模式运行中回桌面自动进画中画；只缩预览画面，小窗内无法操作 */
    @PrefKey(default = "true")
    val pipOnHome: String = "true",

    /** Mirror酱 CDK；只在更新源为 Mirror酱 时有意义，下载解析时带上 */
    @PrefKey(default = "")
    val mirrorchyanCdk: String = "",

    /** 可选 GitHub Personal Access Token（经 CredentialCipher 加密落盘）；用于提高 GitHub API 限流额度，留空则匿名请求，绝不进 PORTABLE_SETTINGS */
    @PrefKey(default = "")
    val githubToken: String = "",

    /** 定时的应用黑名单：逗号分隔的包名，见 [com.aliothmoon.maafw.runner.AppBlacklist] */
    @PrefKey(default = "")
    val scheduleAppBlacklist: String = "",

    /** 42°C 降频 / 45°C 暂停的智能温控与风控硬熔断守卫开关 */
    @PrefKey(default = "true")
    val thermalGuardEnabled: String = "true",

    /** 开发者模式：开启后在设置页底部显示 51 槽手动校准覆写、资源包热替换与本地 MCP 调试 */
    @PrefKey(default = "false")
    val developerModeEnabled: String = "false",

    /**
     * 本地 ORT 视觉推理线程数预算：`"0"` 表示自动取本机 <=50% 真实 CPU 核数硬上限，
     * 正整数表示手动档位（读/写均按本机硬上限钳位）。属于硬件策略，严禁加入 PORTABLE_SETTINGS。
     */
    @PrefKey(default = "0")
    val aiInferenceThreads: String = "0",

    /**
     * 本地视觉推理计算后端（`PETIT_INFERENCE_EP`）：
     * `"auto"`（默认：极速模型优先 NCNN，经典模型走防自旋 ORT CPU）/ `"ncnn"`（显式优先 NCNN 极速）/ `"cpu"`（纯 ORT CPU）；
     * 历史已下线配置 `"nnapi"` / `"xnnpack"` 加载时平滑规整为 `"auto"`。属于本机硬件策略，严禁加入 PORTABLE_SETTINGS。
     */
    @PrefKey(default = "auto")
    val aiInferenceEp: String = "auto",

    /**
     * ARM64 异构中核能效亲和性开关（`PETIT_CPU_AFFINITY`，默认开启，严禁加入 PORTABLE_SETTINGS）。
     * 开启后将推理线程优先绑定中核，避免抢占超大核升温或滑入小核引起慢尾抖动。
     */
    @PrefKey(default = "true")
    val aiCpuAffinity: Boolean = true,

    /**
     * NCNN 移动端极速模型计算精度开关（`PETIT_NCNN_FP16`，默认开启，严禁加入 PORTABLE_SETTINGS）。
     * 开启时优先使用 ARM64 FP16 NEON（探针失败自动降级 FP32-safe）；关闭时固定走 FP32 兼容模式。
     */
    @PrefKey(default = "true")
    val aiNcnnFp16: Boolean = true,

    /**
     * 保守并存灰度开关：手机极速模型（`PETIT_EXPERIMENTAL_MOBILE_MODELS`，严格默认关闭）。
     * 开启后优先使用手游专用轻量模型（优先 NCNN 加速，异常自动回退经典模型）；
     * 属于本机硬件策略，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val experimentalMobileModels: Boolean = false,

    /** `coastal_seg` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionCoastalSeg: String = "auto",

    /** `fish_det` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionFishDet: String = "auto",

    /** `reticle_cls` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionReticleCls: String = "auto",

    /** `inland_seg` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionInlandSeg: String = "auto",

    /** `beach_seg` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionBeachSeg: String = "auto",

    /** `beachcombing_det` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionBeachcombingDet: String = "auto",

    /** `beachcombing_det_crop` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionBeachcombingDetCrop: String = "auto",

    /** `chop_tile_seg` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionChopTileSeg: String = "auto",

    /** `chop_viewgen_seg` 模型精度偏好（`"auto"` / `"fp32"` / `"fp16"` / `"int8"`），随包内实存变体自动回退 */
    @PrefKey(default = "auto")
    val aiPrecisionChopViewgenSeg: String = "auto",

    /**
     * 启动前低配/风险设备警告「永不提示」标记；默认关闭（每次风险启动均提醒）。
     * 与当前本机硬件强绑定，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val suppressDeviceConfigWarning: String = "false",

    /**
     * 执行「批量兑换礼包码」前是否自动联网同步在线兑换码；默认关闭（零静默联网）。
     * 属于网络隐私偏好，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val redeemAutoSyncBeforeRun: String = "false",

    /**
     * 兑换码已兑记录当前选中的账号哈希桶（仅允许 `default` 或 `acct_<16hex>`，绝不存裸 UID）。
     * 属于账号隔离状态，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "default")
    val redeemSelectedAccountHash: String = "default",

    /**
     * 云手机 Root 保权触控兼容开关：开启后仅 ROOT 后端通过 `--preserve-root` 保留 uid=0 启动特权进程，
     * 规避云手机对 uid=2000 拦截 INJECT_EVENTS 权限；属于本机硬件/ROM 兼容项，严禁加入 PORTABLE_SETTINGS。
     */
    @PrefKey(default = "false")
    val preserveRootPrivilege: String = "false",

    /**
     * 实验性「虚拟屏防降帧焦点增强」开关（默认关闭）：
     * 针对 ColorOS / HyperOS 等 120Hz LTPO VRR 机型后台降分频锁 15 帧，开启后创建虚拟屏时尝试省略
     * `STEAL_TOP_FOCUS_DISABLED`、请求更高刷新率并在活跃期切焦点至虚拟屏（退屏/停机必归还主屏 Display #0）。
     * 属于本机 ROM 兼容项，严禁加入 PORTABLE_SETTINGS。
     */
    @PrefKey(default = "false")
    val virtualDisplayFocusBoost: String = "false",

    /**
     * 危险性设置：内置预览稳帧与光流补帧模式（[PreviewSmoothnessMode] 枚举名，默认严格 `OFF`）。
     * 与本机 GPU/驱动强绑定，仅 Shizuku / Root 特权后端生效，严禁加入 PORTABLE_SETTINGS 或 interface.json。
     */
    @PrefKey(default = "OFF")
    val previewSmoothnessMode: String = "OFF",

    /**
     * 启用多账号统计分账（对齐上游 #731，默认开启）。
     * 关闭后跳过 UID 识别建档，数据统一写入默认档案，并隐藏统计页与悬浮窗的账号切换。
     */
    @PrefKey(default = "true")
    val multiAccountStatsEnabled: String = "true",

    /** 实验性设置：鱼影暗夜 3x256 LUT 预处理总开关（默认关闭；严禁加入 PORTABLE_SETTINGS） */
    @PrefKey(default = "false")
    val fishDetLutEnabled: String = "false",

    /** 实验性设置：鱼影暗夜 LUT 预设模式（night_gamma / night_gamma_strong / wb_and_gamma / custom） */
    @PrefKey(default = "night_gamma")
    val fishDetLutMode: String = "night_gamma",

    /** 实验性设置：鱼影暗夜 LUT 暗度触发阈值百分比（12..60，对应 0.12..0.60） */
    @PrefKey(default = "28")
    val fishDetLutDarkLumaThresholdPct: String = "28",

    /** 实验性设置：鱼影暗夜 LUT 暗部 Gamma 下限百分比（50..100，对应 0.50..1.00） */
    @PrefKey(default = "78")
    val fishDetLutGammaMinPct: String = "78",

    /** 实验性设置：鱼影暗夜 LUT 灰世界白平衡开关（默认关闭） */
    @PrefKey(default = "false")
    val fishDetLutWbEnabled: String = "false",

    /** 实验性设置：鱼影暗夜 LUT 白平衡增益上限百分比（100..160，对应 1.00..1.60） */
    @PrefKey(default = "135")
    val fishDetLutGainMaxPct: String = "135",

    /** 实验性设置：鱼影暗夜 LUT 统计刷新间隔帧数（30 / 45 / 60） */
    @PrefKey(default = "45")
    val fishDetLutUpdateInterval: String = "45",

    /**
     * 实验性设置：允许直接启用实验性任务（跳过首次勾选风险确认弹窗；默认关闭，严禁加入 PORTABLE_SETTINGS）。
     * 关闭时老配置中已勾选的实验性任务依然可见、可运行、可取消勾选，绝不静默丢弃。
     */
    @PrefKey(default = "false")
    val experimentalTasksEnabled: String = "false",

    /** 启动时自动检查轻量热更新；默认关闭（零静默联网，严禁加入 PORTABLE_SETTINGS）。 */
    @PrefKey(default = "false")
    val autoCheckHotfix: String = "false",

    /** 启动时自动匿名只读拉取公开在线公告；默认开启（绝不上传设备或账号数据，严禁加入 PORTABLE_SETTINGS）。 */
    @PrefKey(default = "true")
    val autoFetchAnnouncements: String = "true",

    /** 实验性设置：关闭实时预览（任务页/全屏/画中画不挂接预览 Surface 与触点叠加，降低 CPU/GPU 与帧延迟；默认关闭，严禁加入 PORTABLE_SETTINGS）。 */
    @PrefKey(default = "false")
    val disableLivePreview: String = "false",

    /**
     * 关闭后台模式（切换至前台模式）分辨率风险警告「永不提示」标记；默认关闭。
     * 属于本机交互偏好，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val suppressForegroundModeWarning: String = "false",

    /**
     * 后台虚拟屏任务运行期自动显示轻量实时统计悬浮卡（严格默认关闭，仅 Shizuku/Root 虚拟屏生效，不进 PORTABLE_SETTINGS）。
     */
    @PrefKey(default = "false")
    val floatingLiveStatsCardEnabled: String = "false",

    /**
     * L0 首次启动 90 秒三步分流向导完成/跳过标记；默认 false，首次完成或跳过后置 true。
     * 属于本机引导状态，严禁加入 [AppSettingsManager] 的 `PORTABLE_SETTINGS` 导出白名单。
     */
    @PrefKey(default = "false")
    val firstRunWizardCompleted: Boolean = false,
) {
    /** 当前设置是否携带对 [TELEMETRY_POLICY_VERSION] 的有效隐私政策遥测同意（PR #1926）。 */
    fun hasValidTelemetryConsent(): Boolean =
        hasValidTelemetryConsent(
            policyVersion = telemetryPolicyVersion,
            confirmedAtMs = telemetryConfirmedAtMs,
        )

    /** 经版本化隐私政策同意门控后的有效主遥测开关状态（默认严格关闭）。 */
    fun isTelemetryEffectivelyEnabled(): Boolean =
        hasValidTelemetryConsent() && telemetryEnabled.toBoolean()

    companion object {
        /** 当前生效的遥测隐私政策版本（对齐上游 PR #1926 `TELEMETRY_POLICY_VERSION`）。 */
        const val TELEMETRY_POLICY_VERSION: String = "1.0"

        /** 校验版本化遥测同意：必须精确匹配当前版本 [TELEMETRY_POLICY_VERSION] 且确认时间戳为正整数毫秒。 */
        fun hasValidTelemetryConsent(policyVersion: String?, confirmedAtMs: Long): Boolean =
            policyVersion == TELEMETRY_POLICY_VERSION && confirmedAtMs > 0L

        /** 校验持久化文本形式的遥测隐私政策版本与确认时间戳。 */
        fun hasValidTelemetryConsent(policyVersion: String?, confirmedAtMs: String?): Boolean {
            val parsedMs = confirmedAtMs?.trim()?.toLongOrNull() ?: return false
            return hasValidTelemetryConsent(policyVersion = policyVersion, confirmedAtMs = parsedMs)
        }
    }
}
