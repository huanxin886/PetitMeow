package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.RunLogVisibility
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateSource
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * ViewModel 侧看得见的那部分 app 设置；实现是 [AppSettingsManager]
 * 与 [com.aliothmoon.maafw.privileged.PermissionGateway] 同一路子：让 VM 测试能塞 fake，
 * 而不必把 DataStore 一起拖进来
 */
interface AppSettingsGateway {
    /** 首次读盘是否已落到各 StateFlow；启动早期同步读 `.value` 必须先等它置位 */
    val loaded: StateFlow<Boolean>

    val runMode: StateFlow<RunMode>
    suspend fun setRunMode(mode: RunMode)

    val overlayControlMode: StateFlow<OverlayControlMode>
    suspend fun setOverlayControlMode(mode: OverlayControlMode)

    val screenSaverEnabled: StateFlow<Boolean>
    suspend fun setScreenSaverEnabled(enabled: Boolean)

    /** 任务运行中同时按音量 + / - 紧急停止开关（默认开启，需无障碍服务） */
    val volumeKeyEmergencyStop: StateFlow<Boolean>
        get() = DEFAULT_VOLUME_KEY_EMERGENCY_STOP_FLOW
    suspend fun setVolumeKeyEmergencyStop(enabled: Boolean) = Unit

    /** 任务运行期自动启用内置漆黑屏保（纯黑遮罩保持亮屏，不触发硬件断电；默认关闭） */
    val blackScreensaverAutoEnabled: StateFlow<Boolean>
        get() = DEFAULT_BLACK_SCREENSAVER_AUTO_FLOW
    suspend fun setBlackScreensaverAutoEnabled(enabled: Boolean) = Unit

    /**
     * 原子重置全部持久化 app 设置为出厂默认并同步刷新内存 StateFlow；
     * 保留用户已购 Mirror酱 CDK，绝不触碰任何历史统计数据。
     */
    suspend fun resetAllDefaults() = Unit

    /** 全局的跑完关目标应用；规则级同名开关在 ScheduleStrategy 上，本项优先 */
    val closeAppAfterTask: StateFlow<Boolean>
    suspend fun setCloseAppAfterTask(enabled: Boolean)

    val touchPreviewEnabled: StateFlow<Boolean>
    suspend fun setTouchPreviewEnabled(enabled: Boolean)

    val resolutionPreset: StateFlow<ResolutionPreset>
    suspend fun setResolutionPreset(preset: ResolutionPreset)

    val virtualDisplayBackend: StateFlow<VirtualDisplayBackend>
    suspend fun setVirtualDisplayBackend(backend: VirtualDisplayBackend)

    val resolutionPolicy: StateFlow<DisplayResolutionPolicy>
        get() = DEFAULT_RESOLUTION_POLICY_FLOW
    suspend fun setResolutionPolicy(policy: DisplayResolutionPolicy) = Unit

    val lastVerifiedResolutionPreset: StateFlow<ResolutionPreset?>
        get() = DEFAULT_LAST_VERIFIED_RESOLUTION_FLOW
    suspend fun setLastVerifiedResolutionPreset(preset: ResolutionPreset?) = Unit

    val runLogVisibility: StateFlow<RunLogVisibility>
    suspend fun setRunLogLevel(level: LogSeverityFilter, enabled: Boolean)

    val debugMode: StateFlow<Boolean>
    suspend fun setDebugMode(enabled: Boolean)

    /** 节点出错时存现场图；每轮 setup 后现读传给特权进程 */
    val saveOnError: StateFlow<Boolean>
    suspend fun setSaveOnError(enabled: Boolean)

    val themeStyle: StateFlow<ThemeStyle>
    suspend fun setThemeStyle(style: ThemeStyle)

    val customThemeConfig: StateFlow<com.aliothmoon.maafw.theme.CustomThemeConfig>
        get() = DEFAULT_CUSTOM_THEME_FLOW
    suspend fun setCustomThemeConfig(config: com.aliothmoon.maafw.theme.CustomThemeConfig) = Unit

    /** 页面缩放的存储值：[com.aliothmoon.maafw.theme.UiScale.AUTO] 或 80–110 */
    val uiScale: StateFlow<Int>
    suspend fun setUiScale(scale: Int)

    // ── 定时任务解锁；逐条规则的那几项在 ScheduleStrategy 上，不在这 ──

    /** [com.aliothmoon.maafw.domain.UnlockCredential] 的 TYPE_* 之一，读出来的永远合法 */
    val wakeUnlockType: StateFlow<String>
    suspend fun setWakeUnlockType(type: String)

    /** 纯数字 PIN；非数字会被 setter 过滤掉 */
    val wakeCredential: StateFlow<String>
    suspend fun setWakeCredential(credential: String)

    val runDurationLimitEnabled: StateFlow<Boolean>
    suspend fun setRunDurationLimitEnabled(enabled: Boolean)

    val runDurationLimitMinutes: StateFlow<Int>
    suspend fun setRunDurationLimitMinutes(minutes: Int)

    /** PI 声明了受信任 telemetry 时才起作用；关闭时同步撤回二级优化采集开关 */
    val telemetryEnabled: StateFlow<Boolean>
    suspend fun setTelemetryEnabled(enabled: Boolean)

    /** 二级默认关闭优化开关（「帮助我们优化……」）：受主遥测开关门控，关闭后立即停采停传并清理待传队列 */
    val telemetryAttachScreenshots: StateFlow<Boolean>
    suspend fun setTelemetryAttachScreenshots(enabled: Boolean)

    /** 已确认的遥测隐私政策版本号（空串表示未确认；对齐 PR #1926） */
    val telemetryPolicyVersion: StateFlow<String>
        get() = DEFAULT_TELEMETRY_POLICY_VERSION_FLOW

    /** 已确认遥测隐私政策的毫秒时间戳（`0L` 表示未确认；对齐 PR #1926） */
    val telemetryConfirmedAtMs: StateFlow<Long>
        get() = DEFAULT_TELEMETRY_CONFIRMED_AT_FLOW

    /** 当前是否持有与 [AppSettings.TELEMETRY_POLICY_VERSION] 匹配的有效遥测同意记录 */
    fun hasValidTelemetryConsent(): Boolean =
        AppSettings.hasValidTelemetryConsent(telemetryPolicyVersion.value, telemetryConfirmedAtMs.value)

    /** 启动时自动检查更新；只控启动自检 */
    val autoCheckUpdate: StateFlow<Boolean>
    suspend fun setAutoCheckUpdate(enabled: Boolean)

    /** 启动自检发现新版本后的自动下载策略（关闭 / 仅 Wi-Fi / 始终） */
    val autoDownloadPolicy: StateFlow<AutoDownloadPolicy>
    suspend fun setAutoDownloadPolicy(policy: AutoDownloadPolicy)

    val updateChannel: StateFlow<UpdateChannel>
    suspend fun setUpdateChannel(channel: UpdateChannel)

    /** 检查与下载共用的更新源；默认 GitHub */
    val updateSource: StateFlow<UpdateSource>
    suspend fun setUpdateSource(source: UpdateSource)

    val pipOnHome: StateFlow<Boolean>
    suspend fun setPipOnHome(enabled: Boolean)

    /** 只在更新源为 Mirror酱 时有意义；匿名检查不携带它，下载解析时带上 */
    val mirrorchyanCdk: StateFlow<String>
    suspend fun setMirrorchyanCdk(cdk: String)

    /** 可选 GitHub Personal Access Token；仅向 https://api.github.com 请求附加认证头以提高限流额度，留空则匿名请求，绝不进配置导出 */
    val githubToken: StateFlow<String>
        get() = DEFAULT_GITHUB_TOKEN_FLOW
    suspend fun setGithubToken(token: String) = Unit

    /** 定时的应用黑名单（包名）；只对后台模式的定时触发生效 */
    val scheduleAppBlacklist: StateFlow<Set<String>>
    suspend fun setScheduleAppBlacklisted(packageName: String, blacklisted: Boolean)

    val thermalGuardEnabled: StateFlow<Boolean>
        get() = DEFAULT_THERMAL_GUARD_FLOW
    suspend fun setThermalGuardEnabled(enabled: Boolean) = Unit

    val developerModeEnabled: StateFlow<Boolean>
        get() = DEFAULT_DEV_MODE_FLOW
    suspend fun setDeveloperModeEnabled(enabled: Boolean) = Unit

    /** 本地视觉推理线程数预算；0 表示自动取 <=50% 真实 CPU 核数硬上限 */
    val aiInferenceThreads: StateFlow<Int>
        get() = DEFAULT_AI_INFERENCE_THREADS_FLOW
    suspend fun setAiInferenceThreads(threads: Int) = Unit

    /** 本地视觉推理计算后端（`PETIT_INFERENCE_EP`）；仅本机生效，绝不跨机导入导出 */
    val aiInferenceEp: StateFlow<InferenceEp>
        get() = DEFAULT_AI_INFERENCE_EP_FLOW
    suspend fun setAiInferenceEp(ep: InferenceEp) = Unit

    /** ARM64 中核能效亲和性开关（`PETIT_CPU_AFFINITY`，默认开启，绝不跨机导入导出） */
    val aiCpuAffinity: StateFlow<Boolean>
        get() = DEFAULT_AI_CPU_AFFINITY_FLOW
    suspend fun setAiCpuAffinity(enabled: Boolean) = Unit

    /** NCNN 计算精度开关（`PETIT_NCNN_FP16`，默认开启 FP16 优先，关闭则走 FP32 兼容，绝不跨机导入导出） */
    val aiNcnnFp16: StateFlow<Boolean>
        get() = DEFAULT_AI_NCNN_FP16_FLOW
    suspend fun setAiNcnnFp16(enabled: Boolean) = Unit

    /** 保守并存灰度开关：手机极速模型（`PETIT_EXPERIMENTAL_MOBILE_MODELS`，默认关闭，绝不跨机导入导出） */
    val experimentalMobileModels: StateFlow<Boolean>
        get() = DEFAULT_EXPERIMENTAL_MOBILE_MODELS_FLOW
    suspend fun setExperimentalMobileModels(enabled: Boolean) = Unit

    /** 各受管本地模型的持久化精度偏好（未命中实存变体时由扫描层与 C++ 自动回退） */
    val aiPrecisionCoastalSeg: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionFishDet: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionReticleCls: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionInlandSeg: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionBeachSeg: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionBeachcombingDet: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionBeachcombingDetCrop: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionChopTileSeg: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW
    val aiPrecisionChopViewgenSeg: StateFlow<ModelPrecision>
        get() = DEFAULT_AI_PRECISION_FLOW

    suspend fun setAiModelPrecision(modelId: String, precision: ModelPrecision) = Unit

    fun aiModelPrecisionsSnapshot(): Map<String, ModelPrecision> = mapOf(
        AiModelIds.COASTAL_SEG to aiPrecisionCoastalSeg.value,
        AiModelIds.FISH_DET to aiPrecisionFishDet.value,
        AiModelIds.RETICLE_CLS to aiPrecisionReticleCls.value,
        AiModelIds.INLAND_SEG to aiPrecisionInlandSeg.value,
        AiModelIds.BEACH_SEG to aiPrecisionBeachSeg.value,
        AiModelIds.BEACHCOMBING_DET to aiPrecisionBeachcombingDet.value,
        AiModelIds.BEACHCOMBING_DET_CROP to aiPrecisionBeachcombingDetCrop.value,
        AiModelIds.CHOP_TILE_SEG to aiPrecisionChopTileSeg.value,
        AiModelIds.CHOP_VIEWGEN_SEG to aiPrecisionChopViewgenSeg.value,
    )

    /** 启动前设备配置风险弹窗「永不提示」开关；仅本机生效，绝不跨机导入导出 */
    val suppressDeviceConfigWarning: StateFlow<Boolean>
        get() = DEFAULT_SUPPRESS_DEVICE_CONFIG_WARNING_FLOW
    suspend fun setSuppressDeviceConfigWarning(suppress: Boolean) = Unit

    /** 关闭后台模式分辨率风险弹窗「永不提示」开关；仅本机生效，绝不跨机导入导出 */
    val suppressForegroundModeWarning: StateFlow<Boolean>
        get() = DEFAULT_SUPPRESS_FOREGROUND_MODE_WARNING_FLOW
    suspend fun setSuppressForegroundModeWarning(suppress: Boolean) = Unit

    /** 运行兑换码任务前是否自动按需同步在线码；默认关闭（零静默联网），绝不跨机导入导出 */
    val redeemAutoSyncBeforeRun: StateFlow<Boolean>
        get() = DEFAULT_REDEEM_AUTO_SYNC_FLOW
    suspend fun setRedeemAutoSyncBeforeRun(enabled: Boolean) = Unit

    /** 兑换码记录当前选中的哈希账号桶（仅 `default` 或 `acct_<16hex>`），绝不跨机导入导出 */
    val redeemSelectedAccountHash: StateFlow<String>
        get() = DEFAULT_REDEEM_ACCOUNT_HASH_FLOW
    suspend fun setRedeemSelectedAccountHash(accountHash: String) = Unit

    /** 云手机 Root 保权触控兼容开关（默认关闭）；仅 ROOT 后端生效，绝不跨机导入导出 */
    val preserveRootPrivilege: StateFlow<Boolean>
        get() = DEFAULT_PRESERVE_ROOT_PRIVILEGE_FLOW
    suspend fun setPreserveRootPrivilege(enabled: Boolean) = Unit

    /** 实验性虚拟屏防降帧焦点增强开关（默认关闭）；仅特权后端生效，绝不跨机导入导出 */
    val virtualDisplayFocusBoost: StateFlow<Boolean>
        get() = DEFAULT_VD_FOCUS_BOOST_FLOW
    suspend fun setVirtualDisplayFocusBoost(enabled: Boolean) = Unit

    /** 危险性设置：内置预览稳帧与光流补帧模式（默认严格 OFF）；仅特权后端生效，绝不跨机导入导出 */
    val previewSmoothnessMode: StateFlow<PreviewSmoothnessMode>
        get() = DEFAULT_PREVIEW_SMOOTHNESS_FLOW
    suspend fun setPreviewSmoothnessMode(mode: PreviewSmoothnessMode) = Unit

    /** 启用多账号统计分账（默认开启，对齐上游 #731）。 */
    val multiAccountStatsEnabled: StateFlow<Boolean>
        get() = DEFAULT_MULTI_ACCOUNT_STATS_FLOW
    suspend fun setMultiAccountStatsEnabled(enabled: Boolean) = Unit

    /** 单任务失败后是否继续执行队列后续任务（默认关闭）。 */
    val continueOnTaskFailure: StateFlow<Boolean>
        get() = DEFAULT_CONTINUE_ON_TASK_FAILURE_FLOW
    suspend fun setContinueOnTaskFailure(enabled: Boolean) = Unit

    /** 失败继续模式下的连续失败熔断上限（1..10，默认 3）。 */
    val maxConsecutiveTaskFailures: StateFlow<Int>
        get() = DEFAULT_MAX_CONSECUTIVE_TASK_FAILURES_FLOW
    suspend fun setMaxConsecutiveTaskFailures(count: Int) = Unit

    /** 后台虚拟屏触控失效/游戏异常重启时 L4 自动受控重启开关（默认关闭，用户手动管理，严禁加入 PORTABLE_SETTINGS）。 */
    val autoRelaunchOnInputFailure: StateFlow<Boolean>
        get() = DEFAULT_AUTO_RELAUNCH_ON_INPUT_FAILURE_FLOW
    suspend fun setAutoRelaunchOnInputFailure(enabled: Boolean) = Unit

    /** 单次运行最大 L4 受控重启次数（1..5，默认 1，严禁加入 PORTABLE_SETTINGS）。 */
    val autoRelaunchMaxAttempts: StateFlow<Int>
        get() = DEFAULT_AUTO_RELAUNCH_MAX_ATTEMPTS_FLOW
    suspend fun setAutoRelaunchMaxAttempts(count: Int) = Unit

    /** 非手动停止导致的任务意外失败时尝试 L4 自动重启恢复开关（默认关闭，用户手动管理，严禁加入 PORTABLE_SETTINGS）。 */
    val autoRelaunchOnUnexpectedTaskFailure: StateFlow<Boolean>
        get() = DEFAULT_AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE_FLOW
    suspend fun setAutoRelaunchOnUnexpectedTaskFailure(enabled: Boolean) = Unit

    /** 任务恢复正常运行满 60 秒或完成后自动重置已用重启次数开关（默认关闭，严禁加入 PORTABLE_SETTINGS）。 */
    val autoRelaunchResetAttemptsOnRecovery: StateFlow<Boolean>
        get() = DEFAULT_AUTO_RELAUNCH_RESET_ON_RECOVERY_FLOW
    suspend fun setAutoRelaunchResetAttemptsOnRecovery(enabled: Boolean) = Unit

    /** 游戏已在后台虚拟屏主世界就绪时跳过重复 StartApp（默认开启，严禁加入 PORTABLE_SETTINGS）。 */
    val skipStartAppWhenInWorld: StateFlow<Boolean>
        get() = DEFAULT_SKIP_START_APP_WHEN_IN_WORLD_FLOW
    suspend fun setSkipStartAppWhenInWorld(enabled: Boolean) = Unit

    /** 实验性设置：鱼影暗夜 LUT 预处理（默认全关闭安全基线，严禁加入 PORTABLE_SETTINGS）。 */
    val fishDetLutEnabled: StateFlow<Boolean>
        get() = DEFAULT_FISH_DET_LUT_ENABLED_FLOW
    suspend fun setFishDetLutEnabled(enabled: Boolean) = Unit

    val fishDetLutMode: StateFlow<String>
        get() = DEFAULT_FISH_DET_LUT_MODE_FLOW
    suspend fun setFishDetLutMode(mode: String) = Unit

    val fishDetLutDarkLumaThresholdPct: StateFlow<Int>
        get() = DEFAULT_FISH_DET_LUT_DARK_LUMA_FLOW
    suspend fun setFishDetLutDarkLumaThresholdPct(pct: Int) = Unit

    val fishDetLutGammaMinPct: StateFlow<Int>
        get() = DEFAULT_FISH_DET_LUT_GAMMA_MIN_FLOW
    suspend fun setFishDetLutGammaMinPct(pct: Int) = Unit

    val fishDetLutWbEnabled: StateFlow<Boolean>
        get() = DEFAULT_FISH_DET_LUT_WB_ENABLED_FLOW
    suspend fun setFishDetLutWbEnabled(enabled: Boolean) = Unit

    val fishDetLutGainMaxPct: StateFlow<Int>
        get() = DEFAULT_FISH_DET_LUT_GAIN_MAX_FLOW
    suspend fun setFishDetLutGainMaxPct(pct: Int) = Unit

    val fishDetLutUpdateInterval: StateFlow<Int>
        get() = DEFAULT_FISH_DET_LUT_UPDATE_INTERVAL_FLOW
    suspend fun setFishDetLutUpdateInterval(interval: Int) = Unit

    /** 实验性设置：任务自动结束后倒计时关机总开关（默认关闭，严禁加入 PORTABLE_SETTINGS）。 */
    val shutdownAfterTaskEnabled: StateFlow<Boolean>
        get() = DEFAULT_SHUTDOWN_AFTER_TASK_ENABLED_FLOW
    suspend fun setShutdownAfterTaskEnabled(enabled: Boolean) = Unit

    /** 任务结束后倒计时关机档位（OFF / ONCE / ALWAYS，仅后台快捷面板展示，不进配置备份）。 */
    val shutdownOnTaskEnd: StateFlow<com.aliothmoon.maafw.domain.ShutdownOnTaskEnd>
        get() = DEFAULT_SHUTDOWN_ON_TASK_END_FLOW
    suspend fun setShutdownOnTaskEnd(mode: com.aliothmoon.maafw.domain.ShutdownOnTaskEnd) = Unit

    /** 实验性设置：允许直接启用实验性任务（跳过首次勾选风险弹窗；默认关闭，严禁加入 PORTABLE_SETTINGS）。 */
    val experimentalTasksEnabled: StateFlow<Boolean>
        get() = DEFAULT_EXPERIMENTAL_TASKS_ENABLED_FLOW
    suspend fun setExperimentalTasksEnabled(enabled: Boolean) = Unit

    /** 启动时自动检查轻量热更新；默认关闭（零静默联网）。 */
    val autoCheckHotfix: StateFlow<Boolean>
        get() = DEFAULT_AUTO_CHECK_HOTFIX_FLOW
    suspend fun setAutoCheckHotfix(enabled: Boolean) = Unit

    /** 启动时自动匿名只读拉取公开在线公告；默认开启，可在设置中关闭。 */
    val autoFetchAnnouncements: StateFlow<Boolean>
        get() = DEFAULT_AUTO_FETCH_ANNOUNCEMENTS_FLOW
    suspend fun setAutoFetchAnnouncements(enabled: Boolean) = Unit

    /** 实验性设置：关闭任务页/全屏/画中画实时预览以降低性能占用与帧延迟（默认关闭，严禁加入 PORTABLE_SETTINGS）。 */
    val disableLivePreview: StateFlow<Boolean>
        get() = DEFAULT_DISABLE_LIVE_PREVIEW_FLOW
    suspend fun setDisableLivePreview(disabled: Boolean) = Unit

    /** 后台虚拟屏任务运行期自动显示轻量实时钓鱼/赶海统计悬浮卡（默认关闭，严守虚拟屏物理隔离，严禁加入 PORTABLE_SETTINGS）。 */
    val floatingLiveStatsCardEnabled: StateFlow<Boolean>
        get() = DEFAULT_FLOATING_LIVE_STATS_CARD_FLOW
    suspend fun setFloatingLiveStatsCardEnabled(enabled: Boolean) = Unit

    /** L0 首次启动 90 秒三步分流向导是否已完成或跳过（默认 false，严禁加入 PORTABLE_SETTINGS）。 */
    val firstRunWizardCompleted: StateFlow<Boolean>
        get() = DEFAULT_FIRST_RUN_WIZARD_COMPLETED_FLOW
    suspend fun setFirstRunWizardCompleted(completed: Boolean) = Unit

    fun fishDetLutConfigSnapshot(): FishDetLutConfig = FishDetLutConfig(
        enabled = fishDetLutEnabled.value,
        mode = fishDetLutMode.value,
        darkLumaThresholdPct = fishDetLutDarkLumaThresholdPct.value,
        gammaMinPct = fishDetLutGammaMinPct.value,
        wbEnabled = fishDetLutWbEnabled.value,
        gainMaxPct = fishDetLutGainMaxPct.value,
        updateInterval = fishDetLutUpdateInterval.value,
    )

    companion object {
        private val DEFAULT_CUSTOM_THEME_FLOW = MutableStateFlow(com.aliothmoon.maafw.theme.CustomThemeConfig.Default)
        private val DEFAULT_THERMAL_GUARD_FLOW = MutableStateFlow(true)
        private val DEFAULT_DEV_MODE_FLOW = MutableStateFlow(false)
        private val DEFAULT_RESOLUTION_POLICY_FLOW = MutableStateFlow(DisplayResolutionPolicy.FOLLOW_RESOURCE)
        private val DEFAULT_LAST_VERIFIED_RESOLUTION_FLOW = MutableStateFlow<ResolutionPreset?>(null)
        private val DEFAULT_AI_INFERENCE_THREADS_FLOW = MutableStateFlow(0)
        private val DEFAULT_AI_INFERENCE_EP_FLOW = MutableStateFlow(InferenceEp.AUTO)
        private val DEFAULT_AI_CPU_AFFINITY_FLOW = MutableStateFlow(true)
        private val DEFAULT_AI_NCNN_FP16_FLOW = MutableStateFlow(true)
        private val DEFAULT_EXPERIMENTAL_MOBILE_MODELS_FLOW = MutableStateFlow(false)
        private val DEFAULT_AI_PRECISION_FLOW = MutableStateFlow(ModelPrecision.AUTO)
        private val DEFAULT_SUPPRESS_DEVICE_CONFIG_WARNING_FLOW = MutableStateFlow(false)
        private val DEFAULT_SUPPRESS_FOREGROUND_MODE_WARNING_FLOW = MutableStateFlow(false)
        private val DEFAULT_REDEEM_AUTO_SYNC_FLOW = MutableStateFlow(false)
        private val DEFAULT_REDEEM_ACCOUNT_HASH_FLOW = MutableStateFlow("default")
        private val DEFAULT_PRESERVE_ROOT_PRIVILEGE_FLOW = MutableStateFlow(false)
        private val DEFAULT_VD_FOCUS_BOOST_FLOW = MutableStateFlow(false)
        private val DEFAULT_PREVIEW_SMOOTHNESS_FLOW = MutableStateFlow(PreviewSmoothnessMode.OFF)
        private val DEFAULT_MULTI_ACCOUNT_STATS_FLOW = MutableStateFlow(true)
        private val DEFAULT_CONTINUE_ON_TASK_FAILURE_FLOW = MutableStateFlow(false)
        private val DEFAULT_MAX_CONSECUTIVE_TASK_FAILURES_FLOW =
            MutableStateFlow(QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES)
        private val DEFAULT_AUTO_RELAUNCH_ON_INPUT_FAILURE_FLOW = MutableStateFlow(false)
        private val DEFAULT_AUTO_RELAUNCH_MAX_ATTEMPTS_FLOW =
            MutableStateFlow(AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS)
        private val DEFAULT_AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE_FLOW = MutableStateFlow(false)
        private val DEFAULT_AUTO_RELAUNCH_RESET_ON_RECOVERY_FLOW = MutableStateFlow(false)
        private val DEFAULT_SKIP_START_APP_WHEN_IN_WORLD_FLOW = MutableStateFlow(true)
        private val DEFAULT_FISH_DET_LUT_ENABLED_FLOW = MutableStateFlow(false)
        private val DEFAULT_FISH_DET_LUT_MODE_FLOW = MutableStateFlow(FishDetLutConfig.MODE_NIGHT_GAMMA)
        private val DEFAULT_FISH_DET_LUT_DARK_LUMA_FLOW =
            MutableStateFlow(FishDetLutConfig.DEFAULT_DARK_LUMA_THRESHOLD_PCT)
        private val DEFAULT_FISH_DET_LUT_GAMMA_MIN_FLOW =
            MutableStateFlow(FishDetLutConfig.DEFAULT_GAMMA_MIN_PCT)
        private val DEFAULT_FISH_DET_LUT_WB_ENABLED_FLOW = MutableStateFlow(false)
        private val DEFAULT_FISH_DET_LUT_GAIN_MAX_FLOW =
            MutableStateFlow(FishDetLutConfig.DEFAULT_GAIN_MAX_PCT)
        private val DEFAULT_FISH_DET_LUT_UPDATE_INTERVAL_FLOW =
            MutableStateFlow(FishDetLutConfig.DEFAULT_UPDATE_INTERVAL)
        private val DEFAULT_EXPERIMENTAL_TASKS_ENABLED_FLOW = MutableStateFlow(false)
        private val DEFAULT_SHUTDOWN_AFTER_TASK_ENABLED_FLOW = MutableStateFlow(false)
        private val DEFAULT_SHUTDOWN_ON_TASK_END_FLOW =
            MutableStateFlow(com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF)
        private val DEFAULT_AUTO_CHECK_HOTFIX_FLOW = MutableStateFlow(false)
        private val DEFAULT_AUTO_FETCH_ANNOUNCEMENTS_FLOW = MutableStateFlow(true)
        private val DEFAULT_VOLUME_KEY_EMERGENCY_STOP_FLOW = MutableStateFlow(true)
        private val DEFAULT_BLACK_SCREENSAVER_AUTO_FLOW = MutableStateFlow(false)
        private val DEFAULT_DISABLE_LIVE_PREVIEW_FLOW = MutableStateFlow(false)
        private val DEFAULT_FLOATING_LIVE_STATS_CARD_FLOW = MutableStateFlow(false)
        private val DEFAULT_FIRST_RUN_WIZARD_COMPLETED_FLOW = MutableStateFlow(false)
        private val DEFAULT_GITHUB_TOKEN_FLOW = MutableStateFlow("")
        private val DEFAULT_TELEMETRY_POLICY_VERSION_FLOW = MutableStateFlow("")
        private val DEFAULT_TELEMETRY_CONFIRMED_AT_FLOW = MutableStateFlow(0L)
    }
}
