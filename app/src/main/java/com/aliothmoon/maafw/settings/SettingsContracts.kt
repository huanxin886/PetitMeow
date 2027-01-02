package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.RemoteAccessState
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.runner.DeviceConfigReport
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.MobileExpRuntimeKind
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.theme.UiScale
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.CdkVerification
import com.aliothmoon.maafw.update.UpdateCheckResult
import com.aliothmoon.maafw.update.UpdateSource

/**
 * 设置页聚合态
 *
 * 目前只承载后端选择；Shizuku 子设置（skip/shortcut/launchPackage）与运行模式那簇
 * 后续迁进来时再扩字段。后端的写走 PermissionGateway.setBackend（带 unbind 副作用），
 * 不直接落 AppSettings——跳过 unbind 会连着错特权进程
 */
data class SettingsUiState(
    val remoteAccess: RemoteAccessState = RemoteAccessState(),
    val update: UpdatePanelState = UpdatePanelState(),
    val virtualDisplayBackend: VirtualDisplayBackend = VirtualDisplayBackend.AUTO,
    val pipOnHome: Boolean = true,
    val runDurationLimitEnabled: Boolean = false,
    val runDurationLimitMinutes: Int = RunDurationLimit.DEFAULT_MINUTES,
    val continueOnTaskFailure: Boolean = false,
    val maxConsecutiveTaskFailures: Int = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES,
    val autoRelaunchOnInputFailure: Boolean = false,
    val autoRelaunchMaxAttempts: Int = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS,
    val autoRelaunchOnUnexpectedTaskFailure: Boolean = false,
    val autoRelaunchResetAttemptsOnRecovery: Boolean = false,
    val skipStartAppWhenInWorld: Boolean = true,
    /** 页面缩放的存储值；[com.aliothmoon.maafw.theme.UiScale.AUTO] 为自动 */
    val uiScale: Int = UiScale.AUTO,
    val thermalGuardEnabled: Boolean = true,
    val developerModeEnabled: Boolean = false,
    val inferenceSettings: InferenceSettingsUiState = InferenceSettingsUiState(),
    val suppressDeviceConfigWarning: Boolean = false,
    val deviceConfigReport: DeviceConfigReport? = null,
    val redeemAutoSyncBeforeRun: Boolean = false,
    val redeemSelectedAccountHash: String = "default",
    val preserveRootPrivilege: Boolean = false,
    val virtualDisplayFocusBoost: Boolean = false,
    val previewSmoothnessMode: PreviewSmoothnessMode = PreviewSmoothnessMode.OFF,
    val multiAccountStatsEnabled: Boolean = true,
    val fishDetLut: FishDetLutConfig = FishDetLutConfig(),
    val experimentalTasksEnabled: Boolean = false,
    val shutdownAfterTaskEnabled: Boolean = false,
    val disableLivePreview: Boolean = false,
    val volumeKeyEmergencyStop: Boolean = true,
    val autoFetchAnnouncements: Boolean = true,
    val settingsLoaded: Boolean = false,
    val firstRunWizardCompleted: Boolean = false,
)

/** 手机极速模型（`mobile_exp/`）对单个模型的生效接管模式，严格对齐 C++ 运行时路由。 */
enum class MobileExpOverrideMode {
    /** 未由极速模型接管（走经典模型，或常驻轻模型缺失/在当前后端不可用）。 */
    NONE,
    /** 经典模型被对应的 `mobile_exp/<stem>` 直接替换（coastal_seg / fish_det / inland_seg，受极速开关控制）。 */
    REPLACED,
    /** 由 5 类合并海岸模型 `coastal_unified_seg` 一并接管，运行时跳过独立加载（beach_seg，受极速开关控制）。 */
    MERGED_INTO_UNIFIED,
    /** 不依赖极速模型开关、常驻启用的专属轻模型（backpack_item）。 */
    ALWAYS_ACTIVE,
}

/** 单个受管本地视觉模型在设置页的展示态（严格基于已安装资源包 + overrides/ 动态扫描结果）。 */
data class ModelPrecisionItemUiState(
    val modelId: String,
    val availablePrecisions: List<ModelPrecision> = emptyList(),
    val selectedPrecision: ModelPrecision = ModelPrecision.AUTO,
    val effectivePrecision: ModelPrecision? = null,
    val availableFiles: Map<ModelPrecision, String> = emptyMap(),
    val fallbackNotice: Boolean = false,
    val showOnlyWhenMultiple: Boolean = false,
    val activeVersionTag: String? = null,
    val versionFellBack: Boolean = false,
    val builtInNative: Boolean = false,
    val resident: Boolean = false,
    val mobileExpOnly: Boolean = false,
    val mobileExpStem: String? = null,
    val mobileExpAvailable: Boolean = false,
    val mobileExpOverrideMode: MobileExpOverrideMode = MobileExpOverrideMode.NONE,
    val mobileExpRuntime: MobileExpRuntimeKind? = null,
) {
    /** 是否正被「手机极速模型（实验）」开关接管替换/合并（不含常驻启用的 backpack_item）。 */
    val mobileExpActive: Boolean
        get() = mobileExpOverrideMode == MobileExpOverrideMode.REPLACED ||
            mobileExpOverrideMode == MobileExpOverrideMode.MERGED_INTO_UNIFIED

    /** 是否为不依赖极速开关、当前已常驻生效的专属轻模型（如 backpack_item）。 */
    val mobileExpAlwaysActive: Boolean
        get() = mobileExpOverrideMode == MobileExpOverrideMode.ALWAYS_ACTIVE

    val isInstalled: Boolean
        get() = when {
            builtInNative -> true
            mobileExpOnly -> mobileExpAvailable
            else -> availablePrecisions.isNotEmpty()
        }

    /** 硬前提：仅当当前包内真实存在 >= 2 种经典精度文件且非内嵌/极速模型接管时，UI 才允许渲染精度切换选项。 */
    val isSwitchable: Boolean
        get() = !builtInNative && !mobileExpOnly && !mobileExpActive && availablePrecisions.size >= 2

    val shouldDisplay: Boolean get() = !showOnlyWhenMultiple || isSwitchable
}

/** 本地视觉推理线程硬上限（<=50% 真实 CPU 核数）与分模型精度聚合展示态。 */
data class InferenceSettingsUiState(
    val realCpuCores: Int = 1,
    val maxAllowedThreads: Int = 1,
    /** 0 表示自动（取 <=50% 硬上限），正整数表示手动档位（1..maxAllowedThreads）。 */
    val configuredThreads: Int = 0,
    val inferenceEp: InferenceEp = InferenceEp.AUTO,
    val aiCpuAffinity: Boolean = true,
    val aiNcnnFp16: Boolean = true,
    val experimentalMobileModels: Boolean = false,
    val models: List<ModelPrecisionItemUiState> = emptyList(),
    val scanned: Boolean = false,
    val isArm64: Boolean = true,
) {
    val supportsParallelDualModel: Boolean get() = maxAllowedThreads >= 2

    val mobileExpActiveCount: Int get() = models.count { it.mobileExpActive }

    val mobileExpAvailableCount: Int get() = models.count { it.mobileExpAvailable }

    val effectiveThreads: Int
        get() = if (configuredThreads <= 0) {
            maxAllowedThreads.coerceAtLeast(1)
        } else {
            configuredThreads.coerceIn(1, maxAllowedThreads.coerceAtLeast(1))
        }
}

data class UpdatePanelState(
    val channel: UpdateChannel = UpdateChannel.STABLE,
    val updateSource: UpdateSource = UpdateSource.GITHUB,
    val mirrorchyanAvailable: Boolean = false,
    val mirrorchyanCdk: String = "",
    val githubToken: String = "",
    val autoCheckUpdate: Boolean = false,
    val autoDownloadPolicy: AutoDownloadPolicy = AutoDownloadPolicy.OFF,
    val checking: Boolean = false,
    val checkResult: UpdateCheckResult? = null,
    /**
     * 非空即弹「发现新版本」dialog（AppRoot 渲染，任意 tab 可见）；
     * 启动自检与手动检查发现新版本都写入，开始下载或用户忽略时清空
     */
    val updatePrompt: UpdateCheckResult.UpdateAvailable? = null,
    /**
     * 非空即弹错误 dialog，与 [updatePrompt] 互斥——错误和发现新版本走同一种呈现，不做内联红字；
     * 标题随阶段区分：检查失败「检查更新失败」，点了下载之后的失败「更新失败」。
     * 启动自检的错误同样写入；CDK 填写触发的静默检查不写
     */
    val errorPrompt: UpdateErrorPrompt? = null,
    val downloading: Boolean = false,
    val downloadedBytes: Long = -1L,
    val totalBytes: Long = -1L,
    /** 每秒字节数；刚开始还算不出时为负 */
    val bytesPerSecond: Long = -1L,
    val errorMessage: UiText? = null,
    /** CDK 校验结果；到期时间只在内存里，进设置页与改 CDK 时各查一次 */
    val cdkStatus: CdkStatus = CdkStatus.None,
    /** 启动自检发现的轻量资源热更候选（仅在用户开启 `autoCheckHotfix` 时检查并暴露，绝不自动下载安装） */
    val availableHotfix: HotfixUpdateCandidate? = null,
) {
    val availableUpdate: UpdateCheckResult.UpdateAvailable?
        get() = checkResult as? UpdateCheckResult.UpdateAvailable
}

sealed interface CdkStatus {
    /** 没填，或刚改过还没开始查 */
    data object None : CdkStatus
    data object Checking : CdkStatus
    data class Done(val result: CdkVerification) : CdkStatus
}

/** 还剩几天到期（不足一天算一天）；已过期为 0，没有到期时间为 null */
fun cdkDaysLeft(expiresAtSec: Long?, nowMs: Long): Int? {
    expiresAtSec ?: return null
    val left = expiresAtSec * 1_000 - nowMs
    return if (left <= 0) 0 else ((left + DAY_MS - 1) / DAY_MS).toInt()
}

/** 到期前这么多天内状态行转警示色，对齐 MaaMeow */
const val CDK_EXPIRY_WARNING_DAYS = 7

private const val DAY_MS = 86_400_000L

/** 一次性 Effect，不进 UiState */
sealed interface SettingsEffect {
    /** 轻提示；结果不值得在卡片里占一行（如「已是最新版本」） */
    data class ShowMessage(val message: UiText) : SettingsEffect
}

sealed interface SettingsIntent {
    /** 切换 Shizuku / Root 后端；落到 AppSettings.startupBackend 并断开当前特权进程 */
    data class SetBackend(val backend: RemoteBackend) : SettingsIntent

    data class SetUpdateChannel(val channel: UpdateChannel) : SettingsIntent
    /** 切换更新源；检查与下载都只走它 */
    data class SetUpdateSource(val source: UpdateSource) : SettingsIntent
    /** 只在 Mirror酱 源时有意义；空值在下载前置拦截（CDK_REQUIRED） */
    data class SetMirrorchyanCdk(val cdk: String) : SettingsIntent

    /** 可选 GitHub Personal Access Token；留空则匿名请求，仅用于提高 GitHub API 限流额度 */
    data class SetGithubToken(val token: String) : SettingsIntent

    /** 进设置页时验一次已填的 CDK */
    data object VerifyCdk : SettingsIntent
    data class SetAutoCheckUpdate(val enabled: Boolean) : SettingsIntent
    data class SetAutoDownloadPolicy(val policy: AutoDownloadPolicy) : SettingsIntent
    data class SetAutoFetchAnnouncements(val enabled: Boolean) : SettingsIntent
    data class SetPipOnHome(val enabled: Boolean) : SettingsIntent
    data class SetVirtualDisplayBackend(val backend: VirtualDisplayBackend) : SettingsIntent
    data class SetRunDurationLimitEnabled(val enabled: Boolean) : SettingsIntent
    data class SetRunDurationLimitMinutes(val minutes: Int) : SettingsIntent
    data class SetContinueOnTaskFailure(val enabled: Boolean) : SettingsIntent
    data class SetMaxConsecutiveTaskFailures(val count: Int) : SettingsIntent
    data class SetAutoRelaunchOnInputFailure(val enabled: Boolean) : SettingsIntent
    data class SetAutoRelaunchMaxAttempts(val count: Int) : SettingsIntent
    data class SetAutoRelaunchOnUnexpectedTaskFailure(val enabled: Boolean) : SettingsIntent
    data class SetAutoRelaunchResetAttemptsOnRecovery(val enabled: Boolean) : SettingsIntent
    data class SetSkipStartAppWhenInWorld(val enabled: Boolean) : SettingsIntent
    data class SetUiScale(val scale: Int) : SettingsIntent
    data class SetThermalGuardEnabled(val enabled: Boolean) : SettingsIntent
    data class SetDeveloperModeEnabled(val enabled: Boolean) : SettingsIntent
    data class SetInferenceThreads(val threads: Int, val configurationLocked: Boolean = false) : SettingsIntent
    data class SetInferenceEp(val ep: InferenceEp, val configurationLocked: Boolean = false) : SettingsIntent
    data class SetAiCpuAffinity(val enabled: Boolean, val configurationLocked: Boolean = false) : SettingsIntent
    data class SetAiNcnnFp16(val enabled: Boolean, val configurationLocked: Boolean = false) : SettingsIntent
    data class SetExperimentalMobileModels(val enabled: Boolean, val configurationLocked: Boolean = false) : SettingsIntent
    data class SetModelPrecision(
        val modelId: String,
        val precision: ModelPrecision,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data object RefreshAiModelVariants : SettingsIntent
    data class SetSuppressDeviceConfigWarning(val suppress: Boolean) : SettingsIntent
    data object RefreshDeviceConfigReport : SettingsIntent
    data class SetRedeemAutoSyncBeforeRun(val enabled: Boolean) : SettingsIntent
    data class SetRedeemSelectedAccountHash(val accountHash: String) : SettingsIntent
    data class SetPreserveRootPrivilege(val enabled: Boolean) : SettingsIntent
    data class SetVirtualDisplayFocusBoost(val enabled: Boolean) : SettingsIntent
    data class SetPreviewSmoothnessMode(val mode: PreviewSmoothnessMode) : SettingsIntent
    data class SetMultiAccountStatsEnabled(val enabled: Boolean) : SettingsIntent
    data class SetFishDetLutEnabled(
        val enabled: Boolean,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutMode(
        val mode: String,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutDarkLumaThresholdPct(
        val pct: Int,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutGammaMinPct(
        val pct: Int,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutWbEnabled(
        val enabled: Boolean,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutGainMaxPct(
        val pct: Int,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetFishDetLutUpdateInterval(
        val interval: Int,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetExperimentalTasksEnabled(
        val enabled: Boolean,
        val configurationLocked: Boolean = false,
    ) : SettingsIntent
    data class SetShutdownAfterTaskEnabled(val enabled: Boolean) : SettingsIntent
    data class SetDisableLivePreview(val disabled: Boolean) : SettingsIntent
    data class SetVolumeKeyEmergencyStop(val enabled: Boolean) : SettingsIntent
    data class SetFirstRunWizardCompleted(val completed: Boolean) : SettingsIntent
    /** 重置全部默认配置（含全局偏好、任务选项、壁纸/语言与实机框选校准，保留历史统计与 CDK） */
    data object ResetAllDefaults : SettingsIntent
    data object CheckUpdate : SettingsIntent
    data object DownloadUpdate : SettingsIntent
    data object CancelDownload : SettingsIntent
    data object DismissUpdatePrompt : SettingsIntent
    data object DismissUpdateError : SettingsIntent
}

/**
 * 更新链路错误弹窗的载荷；两个工厂定标题，写入方不用各自从 strings 拼一遍
 */
data class UpdateErrorPrompt(
    val title: UiText,
    val message: UiText,
) {
    companion object {
        /** 检查阶段失败（含 CDK 业务错误） */
        fun check(message: UiText) =
            UpdateErrorPrompt(uiTextOf(R.string.dialog_update_error_title), message)

        /** 点了「下载更新」之后的失败：CDK 前置拦截与地址解析 */
        fun download(message: UiText) =
            UpdateErrorPrompt(uiTextOf(R.string.dialog_update_failed_title), message)
    }
}
