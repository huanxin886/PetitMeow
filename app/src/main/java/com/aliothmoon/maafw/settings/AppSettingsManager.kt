package com.aliothmoon.maafw.settings

import android.content.Context
import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.RunLogVisibility
import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.core.handlers.ReplaceFileCorruptionHandler
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.preferencesDataStore
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.domain.EventNotificationLevel
import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UnlockCredential
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
import com.aliothmoon.maafw.notification.live.LiveBackend
import com.aliothmoon.maafw.notification.live.LiveChipContent
import com.aliothmoon.maafw.notification.live.LiveColorScheme
import com.aliothmoon.maafw.notification.live.LiveStyle
import com.aliothmoon.maafw.notification.live.LiveTrackerIcon
import com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.AppRecoveryPolicyConfig
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.QueueResilienceConfig
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.parseThemeStyle as resolveThemeStyle
import com.aliothmoon.maafw.theme.UiScale
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateSource
import com.aliothmoon.maafw.wallpaper.WallpaperSettings
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import timber.log.Timber

/**
 * app 设置的唯一读写入口
 *
 * 各项以 StateFlow 暴露。读盘是异步的，[loaded] 置位之前 `.value` 还是 schema 默认值——
 * 同步 `.value` 是 [com.aliothmoon.maafw.privileged.RemoteServiceManager] 那条链要的
 * （它收的是 `() -> RemoteBackend`，没有挂起点），所以读盘不能省，只能挪到构造之外
 *
 * **凡是在启动早期同步读 `.value` 的调用方都必须先等 [loaded]**：早读一步拿到的是
 * 默认值，Root 用户会被当成 Shizuku。启动首屏与 `MaaFwApp.postCreate` 都挂在这上面
 */
class AppSettingsManager internal constructor(
    private val context: Context,
    private val credentialCipher: CredentialCipher,
    private val scope: CoroutineScope,
    settingsFlowOverride: Flow<AppSettings>?,
) : AppSettingsGateway {

    constructor(context: Context) : this(
        context = context,
        credentialCipher = CredentialCipher.default(),
        scope = CoroutineScope(SupervisorJob() + MaaDispatchers.IO),
        settingsFlowOverride = null,
    )

    companion object {
        // 文件坏了不兜就抛 CorruptionException，init 里的 collect 没人接，进程每次启动都崩；
        // 回落默认值的代价是用户要重新选一遍后端等设置
        private val Context.dataStore: DataStore<Preferences> by preferencesDataStore(
            name = "app_settings",
            corruptionHandler = ReplaceFileCorruptionHandler {
                Timber.e(it, "App settings file corrupted; resetting to defaults")
                emptyPreferences()
            },
            produceMigrations = { listOf(WakeUnlockTypeMigration) },
        )

        /**
         * 随配置导出、导入的设置：和这台设备无关、也不含凭据的那些
         *
         * 不在列：提权后端与 Shizuku 几项（换台设备不一定有 Root / Shizuku）、虚拟屏分辨率（看屏幕）、
         * 运行通知的展示方式（超级岛、实时更新看 ROM）、背景图与运行通知的自定义图标（图不进文件）、
         * 唤醒解锁、Mirror酱 CDK、GitHub Token、应用黑名单（看装了什么）、
         * 本地视觉推理线程数与分模型精度（受本机真实核数 <=50% 上限与本地资源包变体约束，严禁跨机导入）、
         * 本机配置风险弹窗「永不提示」标记（与当前设备硬件强绑定，严禁跨机导入）、
         * 遥测开关（本机关了的，导入一份开着的备份不能被重新打开）。
         * 运行通知的图标选择随行，但 CUSTOM 导出成 DEFAULT：图片路径只在本机有效
         * 不在列的项导入时一律不碰，本机填好的不会被清掉
         */
        private val PORTABLE_SETTINGS: List<Pair<Preferences.Key<String>, (AppSettings) -> String>> =
            with(AppSettingsSchema) {
                listOf(
                    runMode to AppSettings::runMode,
                    overlayControlMode to AppSettings::overlayControlMode,
                    screenSaverEnabled to AppSettings::screenSaverEnabled,
                    volumeKeyEmergencyStop to AppSettings::volumeKeyEmergencyStop,
                    blackScreensaverAutoEnabled to AppSettings::blackScreensaverAutoEnabled,
                    closeAppAfterTask to AppSettings::closeAppAfterTask,
                    touchPreviewEnabled to AppSettings::touchPreviewEnabled,
                    debugMode to AppSettings::debugMode,
                    runLogLevels to AppSettings::runLogLevels,
                    saveOnError to AppSettings::saveOnError,
                    themeStyle to { resolveThemeStyle(it.themeStyle).name },
                    uiScale to AppSettings::uiScale,
                    wallpaperImageAlpha to AppSettings::wallpaperImageAlpha,
                    wallpaperScrim to AppSettings::wallpaperScrim,
                    wallpaperBlur to AppSettings::wallpaperBlur,
                    eventNotificationLevel to AppSettings::eventNotificationLevel,
                    liveChipContent to AppSettings::liveChipContent,
                    liveColorScheme to AppSettings::liveColorScheme,
                    liveCustomColor to AppSettings::liveCustomColor,
                    liveTrackerIcon to { LiveStyle.portableTrackerIcon(it.liveTrackerIcon) },
                    runDurationLimitEnabled to AppSettings::runDurationLimitEnabled,
                    runDurationLimitMinutes to AppSettings::runDurationLimitMinutes,
                    continueOnTaskFailure to AppSettings::continueOnTaskFailure,
                    maxConsecutiveTaskFailures to AppSettings::maxConsecutiveTaskFailures,
                    autoCheckUpdate to AppSettings::autoCheckUpdate,
                    autoDownloadUpdate to AppSettings::autoDownloadUpdate,
                    updateChannel to AppSettings::updateChannel,
                    updateSource to AppSettings::updateSource,
                    pipOnHome to AppSettings::pipOnHome,
                    thermalGuardEnabled to AppSettings::thermalGuardEnabled,
                    developerModeEnabled to AppSettings::developerModeEnabled,
                )
            }

        internal fun parseUpdateSource(raw: String): UpdateSource =
            runCatching { UpdateSource.valueOf(raw) }.getOrDefault(UpdateSource.GITHUB)

        /** 暴露可跨设备导出白名单键名集合，供离线单测校验本机硬件配置（如 aiInferenceThreads）绝不被导出。 */
        internal fun portableSettingKeyNames(): Set<String> =
            PORTABLE_SETTINGS.map { it.first.name }.toSet()

        /** 磁盘存在已下线或无效样式名时返回待写回的规范名；有效或空串返回 null */
        internal fun themeStyleSelfHealTarget(stored: String): String? {
            if (stored.isEmpty()) return null
            val resolved = resolveThemeStyle(stored).name
            return resolved.takeIf { it != stored }
        }

        /** 磁盘存在已下线（nnapi/xnnpack）或非规范推理后端名时返回待写回的规范 wire 值；有效或空串返回 null */
        internal fun inferenceEpSelfHealTarget(stored: String): String? {
            if (stored.isEmpty()) return null
            val resolved = InferenceEp.fromWire(stored).wire
            return resolved.takeIf { it != stored }
        }

        /** 便携导入写盘前的泛化净化，避免把已下线样式名带入新设备 DataStore */
        internal fun sanitizePortableImportValue(key: Preferences.Key<String>, raw: String): String =
            if (key == AppSettingsSchema.themeStyle) resolveThemeStyle(raw).name else raw

        /** 05-08：锁屏唤醒凭据加密写盘辅助（只保留 ASCII 数字并经 CredentialCipher 加密）。 */
        internal fun encryptWakeCredential(
            rawCredential: String,
            cipher: CredentialCipher = CredentialCipher.default(),
        ): String {
            val digits = rawCredential.filter { it in '0'..'9' }
            if (digits.isEmpty()) return ""
            return cipher.encrypt(digits)
        }

        /** 05-08：锁屏唤醒凭据解密辅助（兼容旧版明文并回报是否需迁移回写）。 */
        internal fun decryptWakeCredential(
            stored: String,
            cipher: CredentialCipher = CredentialCipher.default(),
        ): CredentialCipher.DecryptResult = cipher.decryptDetailed(stored)

        /** 清洗用户输入的 GitHub Token（剔除剪贴板常见换行与首尾空白）；留空表示匿名请求。 */
        internal fun sanitizeGithubToken(rawToken: String): String =
            rawToken.replace("\r", "").replace("\n", "").trim()

        /** 可选 GitHub Token 加密写盘辅助（经 CredentialCipher 使用 Android Keystore AES-256-GCM 加密）。 */
        internal fun encryptGithubToken(
            rawToken: String,
            cipher: CredentialCipher = CredentialCipher.default(),
        ): String {
            val clean = sanitizeGithubToken(rawToken)
            if (clean.isEmpty()) return ""
            return cipher.encrypt(clean)
        }

        /** 可选 GitHub Token 解密辅助（兼容历史明文并回报是否需迁移回写）。 */
        internal fun decryptGithubToken(
            stored: String,
            cipher: CredentialCipher = CredentialCipher.default(),
        ): CredentialCipher.DecryptResult = cipher.decryptDetailed(stored)
    }

    val settings: Flow<AppSettings> =
        settingsFlowOverride ?: with(AppSettingsSchema) { context.dataStore.flow }

    private val defaults = AppSettings()

    private val _loaded = MutableStateFlow(false)

    /**
     * 首次读盘是否已落到下面各 StateFlow 上；置位后 `.value` 才是盘上的值
     *
     * 现有三个等待点：启动首屏（`MainActivity`）、`MaaFwApp.postCreate`（`RemoteAccessCoordinator`
     * 一初始化就同步读 startupBackend）、`ScheduleExecutionService.handleTrigger`（投递前要 runMode）
     */
    override val loaded: StateFlow<Boolean> = _loaded.asStateFlow()

    private val _startupBackend = MutableStateFlow(parseBackend(defaults.startupBackend))
    val startupBackend: StateFlow<RemoteBackend> = _startupBackend.asStateFlow()

    private val _skipShizukuCheck = MutableStateFlow(defaults.skipShizukuCheck.toBoolean())
    val skipShizukuCheck: StateFlow<Boolean> = _skipShizukuCheck.asStateFlow()

    private val _shizukuLaunchPackage = MutableStateFlow(defaults.shizukuLaunchPackage)
    val shizukuLaunchPackage: StateFlow<String> = _shizukuLaunchPackage.asStateFlow()

    private val _shizukuShortcutEnabled = MutableStateFlow(defaults.shizukuShortcutEnabled.toBoolean())
    val shizukuShortcutEnabled: StateFlow<Boolean> = _shizukuShortcutEnabled.asStateFlow()

    private val _runMode = MutableStateFlow(parseRunMode(defaults.runMode))
    override val runMode: StateFlow<RunMode> = _runMode.asStateFlow()

    private val _overlayControlMode = MutableStateFlow(parseOverlayMode(defaults.overlayControlMode))
    override val overlayControlMode: StateFlow<OverlayControlMode> = _overlayControlMode.asStateFlow()

    private val _screenSaverEnabled = MutableStateFlow(defaults.screenSaverEnabled.toBoolean())
    override val screenSaverEnabled: StateFlow<Boolean> = _screenSaverEnabled.asStateFlow()

    private val _volumeKeyEmergencyStop = MutableStateFlow(defaults.volumeKeyEmergencyStop.toBoolean())
    override val volumeKeyEmergencyStop: StateFlow<Boolean> = _volumeKeyEmergencyStop.asStateFlow()

    private val _blackScreensaverAutoEnabled = MutableStateFlow(defaults.blackScreensaverAutoEnabled.toBoolean())
    override val blackScreensaverAutoEnabled: StateFlow<Boolean> = _blackScreensaverAutoEnabled.asStateFlow()

    private val _closeAppAfterTask = MutableStateFlow(defaults.closeAppAfterTask.toBoolean())
    override val closeAppAfterTask: StateFlow<Boolean> = _closeAppAfterTask.asStateFlow()

    private val _touchPreviewEnabled = MutableStateFlow(defaults.touchPreviewEnabled.toBoolean())
    override val touchPreviewEnabled: StateFlow<Boolean> = _touchPreviewEnabled.asStateFlow()

    private val _eventNotificationLevel =
        MutableStateFlow(parseEventNotificationLevel(defaults.eventNotificationLevel))
    val eventNotificationLevel: StateFlow<EventNotificationLevel> = _eventNotificationLevel.asStateFlow()

    private val _liveBackend = MutableStateFlow(parseLiveBackend(defaults.liveBackend))

    /** 运行通知的展示方式；null 是没选过，见 [com.aliothmoon.maafw.notification.live.LiveBackends.resolve] */
    val liveBackend: StateFlow<LiveBackend?> = _liveBackend.asStateFlow()

    private val _liveStyle = MutableStateFlow(parseLiveStyle(defaults))

    /** 运行通知样式：胶囊内容、进度条配色、图标 */
    val liveStyle: StateFlow<LiveStyle> = _liveStyle.asStateFlow()

    private val _resolutionPreset = MutableStateFlow(
        ResolutionPresets.resolveDetailed(defaults.resolutionPreset).effectivePreset,
    )
    override val resolutionPreset: StateFlow<ResolutionPreset> = _resolutionPreset.asStateFlow()

    private val _virtualDisplayBackend =
        MutableStateFlow(VirtualDisplayBackend.resolve(defaults.virtualDisplayBackend))
    override val virtualDisplayBackend: StateFlow<VirtualDisplayBackend> = _virtualDisplayBackend.asStateFlow()

    private val _resolutionPolicy = MutableStateFlow(
        DisplayResolutionPolicy.fromWire(defaults.resolutionPolicy),
    )
    override val resolutionPolicy: StateFlow<DisplayResolutionPolicy> = _resolutionPolicy.asStateFlow()

    private val _lastVerifiedResolutionPreset = MutableStateFlow(
        parseOptionalResolutionPreset(defaults.lastVerifiedResolutionPreset),
    )
    override val lastVerifiedResolutionPreset: StateFlow<ResolutionPreset?> =
        _lastVerifiedResolutionPreset.asStateFlow()

    private val _runLogVisibility = MutableStateFlow(RunLogVisibility())
    override val runLogVisibility: StateFlow<RunLogVisibility> = _runLogVisibility.asStateFlow()

    private val _debugMode = MutableStateFlow(defaults.debugMode.toBoolean())
    override val debugMode: StateFlow<Boolean> = _debugMode.asStateFlow()

    private val _saveOnError = MutableStateFlow(defaults.saveOnError.toBoolean())
    override val saveOnError: StateFlow<Boolean> = _saveOnError.asStateFlow()

    private val _themeStyle = MutableStateFlow(parseThemeStyle(defaults.themeStyle))
    override val themeStyle: StateFlow<ThemeStyle> = _themeStyle.asStateFlow()

    private val _customThemeConfig = MutableStateFlow(
        com.aliothmoon.maafw.theme.CustomThemeConfig.decode(defaults.customThemeConfig),
    )
    override val customThemeConfig: StateFlow<com.aliothmoon.maafw.theme.CustomThemeConfig> =
        _customThemeConfig.asStateFlow()

    private val _uiScale = MutableStateFlow(UiScale.parse(defaults.uiScale))
    override val uiScale: StateFlow<Int> = _uiScale.asStateFlow()

    private val _wallpaper = MutableStateFlow(parseWallpaper(defaults))
    val wallpaper: StateFlow<WallpaperSettings> = _wallpaper.asStateFlow()

    private val _wakeUnlockType = MutableStateFlow(parseWakeUnlockType(defaults.wakeUnlockType))
    override val wakeUnlockType: StateFlow<String> = _wakeUnlockType.asStateFlow()

    private val _wakeCredential = MutableStateFlow(defaults.wakeCredential)
    override val wakeCredential: StateFlow<String> = _wakeCredential.asStateFlow()

    private val _runDurationLimitEnabled =
        MutableStateFlow(defaults.runDurationLimitEnabled.toBoolean())
    override val runDurationLimitEnabled: StateFlow<Boolean> = _runDurationLimitEnabled.asStateFlow()

    private val _runDurationLimitMinutes =
        MutableStateFlow(RunDurationLimit.parse(defaults.runDurationLimitMinutes))
    override val runDurationLimitMinutes: StateFlow<Int> = _runDurationLimitMinutes.asStateFlow()

    private val _continueOnTaskFailure =
        MutableStateFlow(defaults.continueOnTaskFailure.toBoolean())
    override val continueOnTaskFailure: StateFlow<Boolean> = _continueOnTaskFailure.asStateFlow()

    private val _maxConsecutiveTaskFailures =
        MutableStateFlow(parseMaxConsecutiveFailures(defaults.maxConsecutiveTaskFailures))
    override val maxConsecutiveTaskFailures: StateFlow<Int> = _maxConsecutiveTaskFailures.asStateFlow()

    private val _autoRelaunchOnInputFailure =
        MutableStateFlow(defaults.autoRelaunchOnInputFailure.toBoolean())
    override val autoRelaunchOnInputFailure: StateFlow<Boolean> = _autoRelaunchOnInputFailure.asStateFlow()

    private val _autoRelaunchMaxAttempts =
        MutableStateFlow(parseAutoRelaunchMaxAttempts(defaults.autoRelaunchMaxAttempts))
    override val autoRelaunchMaxAttempts: StateFlow<Int> = _autoRelaunchMaxAttempts.asStateFlow()

    private val _autoRelaunchOnUnexpectedTaskFailure =
        MutableStateFlow(defaults.autoRelaunchOnUnexpectedTaskFailure.toBoolean())
    override val autoRelaunchOnUnexpectedTaskFailure: StateFlow<Boolean> =
        _autoRelaunchOnUnexpectedTaskFailure.asStateFlow()

    private val _autoRelaunchResetAttemptsOnRecovery =
        MutableStateFlow(defaults.autoRelaunchResetAttemptsOnRecovery.toBoolean())
    override val autoRelaunchResetAttemptsOnRecovery: StateFlow<Boolean> =
        _autoRelaunchResetAttemptsOnRecovery.asStateFlow()

    private val _skipStartAppWhenInWorld =
        MutableStateFlow(defaults.skipStartAppWhenInWorld.toBoolean())
    override val skipStartAppWhenInWorld: StateFlow<Boolean> = _skipStartAppWhenInWorld.asStateFlow()

    private val _telemetryEnabled = MutableStateFlow(defaults.isTelemetryEffectivelyEnabled())
    override val telemetryEnabled: StateFlow<Boolean> = _telemetryEnabled.asStateFlow()

    private val _telemetryAttachScreenshots = MutableStateFlow(
        defaults.isTelemetryEffectivelyEnabled() && defaults.telemetryAttachScreenshots.toBoolean(),
    )
    override val telemetryAttachScreenshots: StateFlow<Boolean> = _telemetryAttachScreenshots.asStateFlow()

    private val _telemetryPolicyVersion = MutableStateFlow(defaults.telemetryPolicyVersion)
    override val telemetryPolicyVersion: StateFlow<String> = _telemetryPolicyVersion.asStateFlow()

    private val _telemetryConfirmedAtMs = MutableStateFlow(
        defaults.telemetryConfirmedAtMs.trim().toLongOrNull()?.takeIf { it > 0L } ?: 0L,
    )
    override val telemetryConfirmedAtMs: StateFlow<Long> = _telemetryConfirmedAtMs.asStateFlow()

    private val _autoCheckUpdate = MutableStateFlow(defaults.autoCheckUpdate.toBoolean())
    override val autoCheckUpdate: StateFlow<Boolean> = _autoCheckUpdate.asStateFlow()

    private val _autoDownloadPolicy = MutableStateFlow(AutoDownloadPolicy.fromStored(defaults.autoDownloadUpdate))
    override val autoDownloadPolicy: StateFlow<AutoDownloadPolicy> = _autoDownloadPolicy.asStateFlow()

    private val _updateChannel = MutableStateFlow(parseUpdateChannel(defaults.updateChannel))
    override val updateChannel: StateFlow<UpdateChannel> = _updateChannel.asStateFlow()

    private val _updateSource = MutableStateFlow(parseUpdateSource(defaults.updateSource))
    override val updateSource: StateFlow<UpdateSource> = _updateSource.asStateFlow()

    private val _pipOnHome = MutableStateFlow(defaults.pipOnHome.toBoolean())
    override val pipOnHome: StateFlow<Boolean> = _pipOnHome.asStateFlow()

    private val _mirrorchyanCdk = MutableStateFlow(defaults.mirrorchyanCdk)
    override val mirrorchyanCdk: StateFlow<String> = _mirrorchyanCdk.asStateFlow()

    private val _githubToken = MutableStateFlow(defaults.githubToken)
    override val githubToken: StateFlow<String> = _githubToken.asStateFlow()

    private val _scheduleAppBlacklist = MutableStateFlow(parsePackageList(defaults.scheduleAppBlacklist))
    override val scheduleAppBlacklist: StateFlow<Set<String>> = _scheduleAppBlacklist.asStateFlow()

    private val _thermalGuardEnabled = MutableStateFlow(defaults.thermalGuardEnabled.toBoolean())
    override val thermalGuardEnabled: StateFlow<Boolean> = _thermalGuardEnabled.asStateFlow()

    private val _developerModeEnabled = MutableStateFlow(defaults.developerModeEnabled.toBoolean())
    override val developerModeEnabled: StateFlow<Boolean> = _developerModeEnabled.asStateFlow()

    private val hardwareThreadCap: Int by lazy { CpuTopologyProbe.detectBounds().maxAllowedThreads }

    private val _aiInferenceThreads = MutableStateFlow(
        CpuTopologyProbe.parseStoredThreads(defaults.aiInferenceThreads, hardwareThreadCap),
    )
    override val aiInferenceThreads: StateFlow<Int> = _aiInferenceThreads.asStateFlow()

    private val _aiInferenceEp = MutableStateFlow(InferenceEp.fromWire(defaults.aiInferenceEp))
    override val aiInferenceEp: StateFlow<InferenceEp> = _aiInferenceEp.asStateFlow()

    private val _aiCpuAffinity = MutableStateFlow(defaults.aiCpuAffinity)
    override val aiCpuAffinity: StateFlow<Boolean> = _aiCpuAffinity.asStateFlow()

    private val _aiNcnnFp16 = MutableStateFlow(defaults.aiNcnnFp16)
    override val aiNcnnFp16: StateFlow<Boolean> = _aiNcnnFp16.asStateFlow()

    private val _experimentalMobileModels = MutableStateFlow(defaults.experimentalMobileModels)
    override val experimentalMobileModels: StateFlow<Boolean> = _experimentalMobileModels.asStateFlow()

    private val _aiPrecisionCoastalSeg = MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionCoastalSeg))
    override val aiPrecisionCoastalSeg: StateFlow<ModelPrecision> = _aiPrecisionCoastalSeg.asStateFlow()

    private val _aiPrecisionFishDet = MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionFishDet))
    override val aiPrecisionFishDet: StateFlow<ModelPrecision> = _aiPrecisionFishDet.asStateFlow()

    private val _aiPrecisionReticleCls = MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionReticleCls))
    override val aiPrecisionReticleCls: StateFlow<ModelPrecision> = _aiPrecisionReticleCls.asStateFlow()

    private val _aiPrecisionInlandSeg = MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionInlandSeg))
    override val aiPrecisionInlandSeg: StateFlow<ModelPrecision> = _aiPrecisionInlandSeg.asStateFlow()

    private val _aiPrecisionBeachSeg = MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionBeachSeg))
    override val aiPrecisionBeachSeg: StateFlow<ModelPrecision> = _aiPrecisionBeachSeg.asStateFlow()

    private val _aiPrecisionBeachcombingDet =
        MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionBeachcombingDet))
    override val aiPrecisionBeachcombingDet: StateFlow<ModelPrecision> = _aiPrecisionBeachcombingDet.asStateFlow()

    private val _aiPrecisionBeachcombingDetCrop =
        MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionBeachcombingDetCrop))
    override val aiPrecisionBeachcombingDetCrop: StateFlow<ModelPrecision> =
        _aiPrecisionBeachcombingDetCrop.asStateFlow()

    private val _aiPrecisionChopTileSeg =
        MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionChopTileSeg))
    override val aiPrecisionChopTileSeg: StateFlow<ModelPrecision> =
        _aiPrecisionChopTileSeg.asStateFlow()

    private val _aiPrecisionChopViewgenSeg =
        MutableStateFlow(ModelPrecision.fromWire(defaults.aiPrecisionChopViewgenSeg))
    override val aiPrecisionChopViewgenSeg: StateFlow<ModelPrecision> =
        _aiPrecisionChopViewgenSeg.asStateFlow()

    private val _suppressDeviceConfigWarning = MutableStateFlow(defaults.suppressDeviceConfigWarning.toBoolean())
    override val suppressDeviceConfigWarning: StateFlow<Boolean> = _suppressDeviceConfigWarning.asStateFlow()

    private val _suppressForegroundModeWarning = MutableStateFlow(defaults.suppressForegroundModeWarning.toBoolean())
    override val suppressForegroundModeWarning: StateFlow<Boolean> = _suppressForegroundModeWarning.asStateFlow()

    private val _redeemAutoSyncBeforeRun = MutableStateFlow(defaults.redeemAutoSyncBeforeRun.toBoolean())
    override val redeemAutoSyncBeforeRun: StateFlow<Boolean> = _redeemAutoSyncBeforeRun.asStateFlow()

    private val _redeemSelectedAccountHash = MutableStateFlow(
        RedeemCodeSyncRepository.sanitizeAccountHash(defaults.redeemSelectedAccountHash),
    )
    override val redeemSelectedAccountHash: StateFlow<String> = _redeemSelectedAccountHash.asStateFlow()

    private val _preserveRootPrivilege = MutableStateFlow(defaults.preserveRootPrivilege.toBoolean())
    override val preserveRootPrivilege: StateFlow<Boolean> = _preserveRootPrivilege.asStateFlow()

    private val _virtualDisplayFocusBoost = MutableStateFlow(defaults.virtualDisplayFocusBoost.toBoolean())
    override val virtualDisplayFocusBoost: StateFlow<Boolean> = _virtualDisplayFocusBoost.asStateFlow()

    private val _previewSmoothnessMode = MutableStateFlow(PreviewSmoothnessMode.parse(defaults.previewSmoothnessMode))
    override val previewSmoothnessMode: StateFlow<PreviewSmoothnessMode> = _previewSmoothnessMode.asStateFlow()

    private val _multiAccountStatsEnabled = MutableStateFlow(defaults.multiAccountStatsEnabled.toBoolean())
    override val multiAccountStatsEnabled: StateFlow<Boolean> = _multiAccountStatsEnabled.asStateFlow()

    private val _fishDetLutEnabled = MutableStateFlow(defaults.fishDetLutEnabled.toBoolean())
    override val fishDetLutEnabled: StateFlow<Boolean> = _fishDetLutEnabled.asStateFlow()

    private val _fishDetLutMode = MutableStateFlow(FishDetLutConfig.sanitizeMode(defaults.fishDetLutMode))
    override val fishDetLutMode: StateFlow<String> = _fishDetLutMode.asStateFlow()

    private val _fishDetLutDarkLumaThresholdPct =
        MutableStateFlow(FishDetLutConfig.parseDarkLumaThresholdPct(defaults.fishDetLutDarkLumaThresholdPct))
    override val fishDetLutDarkLumaThresholdPct: StateFlow<Int> = _fishDetLutDarkLumaThresholdPct.asStateFlow()

    private val _fishDetLutGammaMinPct =
        MutableStateFlow(FishDetLutConfig.parseGammaMinPct(defaults.fishDetLutGammaMinPct))
    override val fishDetLutGammaMinPct: StateFlow<Int> = _fishDetLutGammaMinPct.asStateFlow()

    private val _fishDetLutWbEnabled = MutableStateFlow(defaults.fishDetLutWbEnabled.toBoolean())
    override val fishDetLutWbEnabled: StateFlow<Boolean> = _fishDetLutWbEnabled.asStateFlow()

    private val _fishDetLutGainMaxPct =
        MutableStateFlow(FishDetLutConfig.parseGainMaxPct(defaults.fishDetLutGainMaxPct))
    override val fishDetLutGainMaxPct: StateFlow<Int> = _fishDetLutGainMaxPct.asStateFlow()

    private val _fishDetLutUpdateInterval =
        MutableStateFlow(FishDetLutConfig.parseUpdateInterval(defaults.fishDetLutUpdateInterval))
    override val fishDetLutUpdateInterval: StateFlow<Int> = _fishDetLutUpdateInterval.asStateFlow()

    private val _experimentalTasksEnabled = MutableStateFlow(defaults.experimentalTasksEnabled.toBoolean())
    override val experimentalTasksEnabled: StateFlow<Boolean> = _experimentalTasksEnabled.asStateFlow()

    private val _shutdownAfterTaskEnabled = MutableStateFlow(defaults.shutdownAfterTaskEnabled.toBoolean())
    override val shutdownAfterTaskEnabled: StateFlow<Boolean> = _shutdownAfterTaskEnabled.asStateFlow()

    private val _shutdownOnTaskEnd = MutableStateFlow(parseShutdownOnTaskEnd(defaults.shutdownOnTaskEnd))
    override val shutdownOnTaskEnd: StateFlow<com.aliothmoon.maafw.domain.ShutdownOnTaskEnd> =
        _shutdownOnTaskEnd.asStateFlow()

    private val _autoCheckHotfix = MutableStateFlow(defaults.autoCheckHotfix.toBoolean())
    override val autoCheckHotfix: StateFlow<Boolean> = _autoCheckHotfix.asStateFlow()

    private val _autoFetchAnnouncements = MutableStateFlow(defaults.autoFetchAnnouncements.toBoolean())
    override val autoFetchAnnouncements: StateFlow<Boolean> = _autoFetchAnnouncements.asStateFlow()

    private val _disableLivePreview = MutableStateFlow(defaults.disableLivePreview.toBoolean())
    override val disableLivePreview: StateFlow<Boolean> = _disableLivePreview.asStateFlow()

    private val _floatingLiveStatsCardEnabled = MutableStateFlow(defaults.floatingLiveStatsCardEnabled.toBoolean())
    override val floatingLiveStatsCardEnabled: StateFlow<Boolean> = _floatingLiveStatsCardEnabled.asStateFlow()

    private val _firstRunWizardCompleted = MutableStateFlow(defaults.firstRunWizardCompleted)
    override val firstRunWizardCompleted: StateFlow<Boolean> = _firstRunWizardCompleted.asStateFlow()

    private val snapshotLock = Any()
    private var lastAppliedSnapshot: AppSettings? = null
    // 仅在密文变化时才调用 Keystore AES-GCM 解密，避免任意无关开关写入都触发跨进程 Keystore 解密
    private var cachedWakeCiphertext: String? = null
    private var cachedGithubTokenCiphertext: String? = null

    init {
        // 一处 collect 铺开到各字段，而不是每个字段各起一条 stateIn：
        // 那样 loaded 置位与各字段拿到首值是两件并发的事，早读的人仍可能读到默认值
        scope.launch {
            settings.collect { s ->
                applySnapshotToFlows(s, allowSelfHeal = true)
                // 必须是最后一行：置位即宣告上面全部就位
                _loaded.value = true
            }
        }
    }

    /**
     * 将一份 [AppSettings] 快照按字段差异增量铺入内存 StateFlow；供启动 collect 与 [resetAllDefaults] 共用。
     * 仅对相对上一次已应用快照发生变化的字段执行反序列化、StateFlow 赋值与自愈，
     * 尤其是 `wakeCredential` 仅在密文实际变动时才触发 Android Keystore AES 解密。
     */
    internal fun applySnapshotToFlows(s: AppSettings, allowSelfHeal: Boolean) {
        synchronized(snapshotLock) {
            val prev = lastAppliedSnapshot
            if (prev == s) return

            if (prev == null || prev.startupBackend != s.startupBackend) {
                _startupBackend.value = parseBackend(s.startupBackend)
            }
            if (prev == null || prev.skipShizukuCheck != s.skipShizukuCheck) {
                _skipShizukuCheck.value = s.skipShizukuCheck.toBoolean()
            }
            if (prev == null || prev.shizukuLaunchPackage != s.shizukuLaunchPackage) {
                _shizukuLaunchPackage.value = s.shizukuLaunchPackage
            }
            if (prev == null || prev.shizukuShortcutEnabled != s.shizukuShortcutEnabled) {
                _shizukuShortcutEnabled.value = s.shizukuShortcutEnabled.toBoolean()
            }
            if (prev == null || prev.runMode != s.runMode) {
                _runMode.value = parseRunMode(s.runMode)
            }
            if (prev == null || prev.overlayControlMode != s.overlayControlMode) {
                _overlayControlMode.value = parseOverlayMode(s.overlayControlMode)
            }
            if (prev == null || prev.screenSaverEnabled != s.screenSaverEnabled) {
                _screenSaverEnabled.value = s.screenSaverEnabled.toBoolean()
            }
            if (prev == null || prev.volumeKeyEmergencyStop != s.volumeKeyEmergencyStop) {
                _volumeKeyEmergencyStop.value = s.volumeKeyEmergencyStop.toBoolean()
            }
            if (prev == null || prev.blackScreensaverAutoEnabled != s.blackScreensaverAutoEnabled) {
                _blackScreensaverAutoEnabled.value = s.blackScreensaverAutoEnabled.toBoolean()
            }
            if (prev == null || prev.closeAppAfterTask != s.closeAppAfterTask) {
                _closeAppAfterTask.value = s.closeAppAfterTask.toBoolean()
            }
            if (prev == null || prev.touchPreviewEnabled != s.touchPreviewEnabled) {
                _touchPreviewEnabled.value = s.touchPreviewEnabled.toBoolean()
            }
            if (prev == null || prev.resolutionPreset != s.resolutionPreset) {
                _resolutionPreset.value = ResolutionPresets.resolveDetailed(s.resolutionPreset).effectivePreset
            }
            if (prev == null || prev.virtualDisplayBackend != s.virtualDisplayBackend) {
                _virtualDisplayBackend.value = VirtualDisplayBackend.resolve(s.virtualDisplayBackend)
            }
            if (prev == null || prev.resolutionPolicy != s.resolutionPolicy) {
                _resolutionPolicy.value = DisplayResolutionPolicy.fromWire(s.resolutionPolicy)
            }
            if (prev == null || prev.lastVerifiedResolutionPreset != s.lastVerifiedResolutionPreset) {
                _lastVerifiedResolutionPreset.value = parseOptionalResolutionPreset(s.lastVerifiedResolutionPreset)
            }
            if (prev == null || prev.runLogLevels != s.runLogLevels || prev.debugMode != s.debugMode) {
                _runLogVisibility.value = RunLogVisibility.decode(s.runLogLevels, s.debugMode.toBoolean())
            }
            if (prev == null || prev.debugMode != s.debugMode) {
                _debugMode.value = s.debugMode.toBoolean()
            }
            if (prev == null || prev.saveOnError != s.saveOnError) {
                _saveOnError.value = s.saveOnError.toBoolean()
            }
            if (prev == null || prev.themeStyle != s.themeStyle) {
                val resolvedThemeStyle = parseThemeStyle(s.themeStyle)
                _themeStyle.value = resolvedThemeStyle
                if (allowSelfHeal) {
                    themeStyleSelfHealTarget(s.themeStyle)?.let { healed ->
                        // 异步自愈清理已下线或无效的持久化样式值；I/O 失败仅告警，绝不让启动回退崩掉进程
                        scope.launch {
                            runCatching {
                                context.dataStore.edit { prefs ->
                                    if (prefs[AppSettingsSchema.themeStyle] == s.themeStyle) {
                                        prefs[AppSettingsSchema.themeStyle] = healed
                                    }
                                }
                            }.onFailure {
                                Timber.w(it, "Failed to self-heal retired themeStyle")
                            }
                        }
                    }
                }
            }
            if (prev == null || prev.customThemeConfig != s.customThemeConfig) {
                _customThemeConfig.value = com.aliothmoon.maafw.theme.CustomThemeConfig.decode(s.customThemeConfig)
            }
            if (prev == null || prev.uiScale != s.uiScale) {
                _uiScale.value = UiScale.parse(s.uiScale)
            }
            if (prev == null ||
                prev.wallpaperEnabled != s.wallpaperEnabled ||
                prev.wallpaperToken != s.wallpaperToken ||
                prev.wallpaperImageAlpha != s.wallpaperImageAlpha ||
                prev.wallpaperScrim != s.wallpaperScrim ||
                prev.wallpaperBlur != s.wallpaperBlur
            ) {
                _wallpaper.value = parseWallpaper(s)
            }
            if (prev == null || prev.eventNotificationLevel != s.eventNotificationLevel) {
                _eventNotificationLevel.value = parseEventNotificationLevel(s.eventNotificationLevel)
            }
            if (prev == null || prev.liveBackend != s.liveBackend) {
                _liveBackend.value = parseLiveBackend(s.liveBackend)
            }
            if (prev == null ||
                prev.liveChipContent != s.liveChipContent ||
                prev.liveColorScheme != s.liveColorScheme ||
                prev.liveCustomColor != s.liveCustomColor ||
                prev.liveTrackerIcon != s.liveTrackerIcon ||
                prev.liveCustomTrackerPath != s.liveCustomTrackerPath
            ) {
                _liveStyle.value = parseLiveStyle(s)
            }
            if (prev == null || prev.wakeUnlockType != s.wakeUnlockType) {
                _wakeUnlockType.value = parseWakeUnlockType(s.wakeUnlockType)
            }
            // 05-08：经 CredentialCipher 解密锁屏凭据；仅凭据密文变化时才调用 Keystore，遇到历史明文时异步透明回写密文
            if (prev == null || s.wakeCredential != cachedWakeCiphertext) {
                val wakeResult = if (s.wakeCredential.isEmpty()) {
                    null
                } else {
                    runCatching {
                        decryptWakeCredential(s.wakeCredential, credentialCipher)
                    }.onFailure {
                        Timber.w(it, "Failed to decrypt wakeCredential; falling back to empty")
                    }.getOrNull()
                }
                val resolvedWakePlain = wakeResult?.plaintext.orEmpty()
                _wakeCredential.value = resolvedWakePlain
                // 仅在密文清空或解密成功时更新缓存键；瞬态 Keystore 失败时不锁死旧密文，便于后续快照恢复重试
                if (s.wakeCredential.isEmpty() || wakeResult != null) {
                    cachedWakeCiphertext = s.wakeCredential
                }
                if (allowSelfHeal && wakeResult?.migratedFromLegacyPlaintext == true && resolvedWakePlain.isNotEmpty()) {
                    val encryptedWake = runCatching {
                        encryptWakeCredential(resolvedWakePlain, credentialCipher)
                    }.getOrNull()
                    if (!encryptedWake.isNullOrEmpty()) {
                        scope.launch {
                            try {
                                context.dataStore.edit { prefs ->
                                    if (prefs[AppSettingsSchema.wakeCredential] == s.wakeCredential) {
                                        prefs[AppSettingsSchema.wakeCredential] = encryptedWake
                                    }
                                }
                            } catch (e: CancellationException) {
                                throw e
                            } catch (e: Exception) {
                                Timber.w(e, "Failed to migrate legacy plaintext wakeCredential")
                            }
                        }
                    }
                }
            }
            if (prev == null || prev.runDurationLimitEnabled != s.runDurationLimitEnabled) {
                _runDurationLimitEnabled.value = s.runDurationLimitEnabled.toBoolean()
            }
            if (prev == null || prev.runDurationLimitMinutes != s.runDurationLimitMinutes) {
                _runDurationLimitMinutes.value = RunDurationLimit.parse(s.runDurationLimitMinutes)
            }
            if (prev == null || prev.continueOnTaskFailure != s.continueOnTaskFailure) {
                _continueOnTaskFailure.value = s.continueOnTaskFailure.toBoolean()
            }
            if (prev == null || prev.maxConsecutiveTaskFailures != s.maxConsecutiveTaskFailures) {
                _maxConsecutiveTaskFailures.value = parseMaxConsecutiveFailures(s.maxConsecutiveTaskFailures)
            }
            if (prev == null || prev.autoRelaunchOnInputFailure != s.autoRelaunchOnInputFailure) {
                _autoRelaunchOnInputFailure.value = s.autoRelaunchOnInputFailure.toBoolean()
            }
            if (prev == null || prev.autoRelaunchMaxAttempts != s.autoRelaunchMaxAttempts) {
                _autoRelaunchMaxAttempts.value = parseAutoRelaunchMaxAttempts(s.autoRelaunchMaxAttempts)
            }
            if (prev == null || prev.autoRelaunchOnUnexpectedTaskFailure != s.autoRelaunchOnUnexpectedTaskFailure) {
                _autoRelaunchOnUnexpectedTaskFailure.value = s.autoRelaunchOnUnexpectedTaskFailure.toBoolean()
            }
            if (prev == null || prev.autoRelaunchResetAttemptsOnRecovery != s.autoRelaunchResetAttemptsOnRecovery) {
                _autoRelaunchResetAttemptsOnRecovery.value = s.autoRelaunchResetAttemptsOnRecovery.toBoolean()
            }
            if (prev == null || prev.skipStartAppWhenInWorld != s.skipStartAppWhenInWorld) {
                _skipStartAppWhenInWorld.value = s.skipStartAppWhenInWorld.toBoolean()
            }
            if (prev == null ||
                prev.telemetryEnabled != s.telemetryEnabled ||
                prev.telemetryAttachScreenshots != s.telemetryAttachScreenshots ||
                prev.telemetryPolicyVersion != s.telemetryPolicyVersion ||
                prev.telemetryConfirmedAtMs != s.telemetryConfirmedAtMs
            ) {
                val parsedConfirmedAtMs = s.telemetryConfirmedAtMs.trim().toLongOrNull()?.takeIf { it > 0L } ?: 0L
                _telemetryPolicyVersion.value = s.telemetryPolicyVersion
                _telemetryConfirmedAtMs.value = parsedConfirmedAtMs
                val rawMainTelemetry = s.telemetryEnabled.toBoolean()
                val mainTelemetry = s.isTelemetryEffectivelyEnabled()
                val rawAttachScreenshots = s.telemetryAttachScreenshots.toBoolean()
                _telemetryEnabled.value = mainTelemetry
                _telemetryAttachScreenshots.value = mainTelemetry && rawAttachScreenshots
                if (allowSelfHeal && !mainTelemetry && (rawMainTelemetry || rawAttachScreenshots)) {
                    // NET-03 + PR #1926: 缺少当前政策版本有效同意或主开关关闭时，自愈清理孤立开关，杜绝静默复燃
                    scope.launch {
                        runCatching {
                            context.dataStore.edit { prefs ->
                                val validConsent = AppSettings.hasValidTelemetryConsent(
                                    policyVersion = prefs[AppSettingsSchema.telemetryPolicyVersion],
                                    confirmedAtMs = prefs[AppSettingsSchema.telemetryConfirmedAtMs],
                                )
                                val currentMain = prefs[AppSettingsSchema.telemetryEnabled]?.toBoolean() == true &&
                                    validConsent
                                if (!currentMain) {
                                    if (prefs[AppSettingsSchema.telemetryEnabled]?.toBoolean() == true) {
                                        prefs[AppSettingsSchema.telemetryEnabled] = false.toString()
                                    }
                                    if (prefs[AppSettingsSchema.telemetryAttachScreenshots]?.toBoolean() == true) {
                                        prefs[AppSettingsSchema.telemetryAttachScreenshots] = false.toString()
                                    }
                                }
                            }
                        }.onFailure {
                            Timber.w(it, "Failed to self-heal unconsented or orphaned telemetry state")
                        }
                    }
                }
            }
            if (prev == null || prev.autoCheckUpdate != s.autoCheckUpdate) {
                _autoCheckUpdate.value = s.autoCheckUpdate.toBoolean()
            }
            if (prev == null || prev.autoDownloadUpdate != s.autoDownloadUpdate) {
                _autoDownloadPolicy.value = AutoDownloadPolicy.fromStored(s.autoDownloadUpdate)
            }
            if (prev == null || prev.updateChannel != s.updateChannel) {
                _updateChannel.value = parseUpdateChannel(s.updateChannel)
            }
            if (prev == null || prev.updateSource != s.updateSource) {
                _updateSource.value = parseUpdateSource(s.updateSource)
            }
            if (prev == null || prev.pipOnHome != s.pipOnHome) {
                _pipOnHome.value = s.pipOnHome.toBoolean()
            }
            if (prev == null || prev.mirrorchyanCdk != s.mirrorchyanCdk) {
                _mirrorchyanCdk.value = s.mirrorchyanCdk
            }
            // 经 CredentialCipher 解密可选 GitHub Token；仅密文实际变动时才访问 Keystore，遇历史明文时透明回写密文
            if (prev == null || s.githubToken != cachedGithubTokenCiphertext) {
                val tokenResult = if (s.githubToken.isEmpty()) {
                    null
                } else {
                    runCatching {
                        decryptGithubToken(s.githubToken, credentialCipher)
                    }.onFailure {
                        Timber.w(it, "Failed to decrypt githubToken; falling back to empty")
                    }.getOrNull()
                }
                val resolvedTokenPlain = sanitizeGithubToken(tokenResult?.plaintext.orEmpty())
                _githubToken.value = resolvedTokenPlain
                if (s.githubToken.isEmpty() || tokenResult != null) {
                    cachedGithubTokenCiphertext = s.githubToken
                }
                if (allowSelfHeal && tokenResult?.migratedFromLegacyPlaintext == true && resolvedTokenPlain.isNotEmpty()) {
                    val encryptedToken = runCatching {
                        encryptGithubToken(resolvedTokenPlain, credentialCipher)
                    }.getOrNull()
                    if (!encryptedToken.isNullOrEmpty()) {
                        scope.launch {
                            try {
                                context.dataStore.edit { prefs ->
                                    if (prefs[AppSettingsSchema.githubToken] == s.githubToken) {
                                        prefs[AppSettingsSchema.githubToken] = encryptedToken
                                    }
                                }
                            } catch (e: CancellationException) {
                                throw e
                            } catch (e: Exception) {
                                Timber.w(e, "Failed to migrate legacy plaintext githubToken")
                            }
                        }
                    }
                }
            }
            if (prev == null || prev.scheduleAppBlacklist != s.scheduleAppBlacklist) {
                _scheduleAppBlacklist.value = parsePackageList(s.scheduleAppBlacklist)
            }
            if (prev == null || prev.thermalGuardEnabled != s.thermalGuardEnabled) {
                _thermalGuardEnabled.value = s.thermalGuardEnabled.toBoolean()
            }
            if (prev == null || prev.developerModeEnabled != s.developerModeEnabled) {
                _developerModeEnabled.value = s.developerModeEnabled.toBoolean()
            }
            if (prev == null || prev.aiInferenceThreads != s.aiInferenceThreads) {
                _aiInferenceThreads.value =
                    CpuTopologyProbe.parseStoredThreads(s.aiInferenceThreads, hardwareThreadCap)
            }
            if (prev == null || prev.aiInferenceEp != s.aiInferenceEp) {
                val effectiveEp = InferenceEp.fromWire(s.aiInferenceEp)
                _aiInferenceEp.value = effectiveEp
                val writeBackEp = inferenceEpSelfHealTarget(s.aiInferenceEp)
                if (allowSelfHeal && writeBackEp != null) {
                    // 读取旧配置遇 nnapi/xnnpack/ncnn 或非规范值时自动归一化并写回 "auto" / "cpu"，
                    // edit 内复检原值防止覆盖用户刚切的新档位。
                    scope.launch {
                        try {
                            context.dataStore.edit { prefs ->
                                val currentStoredEp = prefs[AppSettingsSchema.aiInferenceEp]
                                if (currentStoredEp == s.aiInferenceEp) {
                                    prefs[AppSettingsSchema.aiInferenceEp] = writeBackEp
                                }
                            }
                        } catch (e: CancellationException) {
                            throw e
                        } catch (e: Exception) {
                            Timber.w(e, "Failed to self-heal aiInferenceEp")
                        }
                    }
                }
            }
            if (prev == null || prev.aiCpuAffinity != s.aiCpuAffinity) {
                _aiCpuAffinity.value = s.aiCpuAffinity
            }
            if (prev == null || prev.aiNcnnFp16 != s.aiNcnnFp16) {
                _aiNcnnFp16.value = s.aiNcnnFp16
            }
            if (prev == null || prev.experimentalMobileModels != s.experimentalMobileModels) {
                _experimentalMobileModels.value = s.experimentalMobileModels
            }
            if (prev == null || prev.aiPrecisionCoastalSeg != s.aiPrecisionCoastalSeg) {
                _aiPrecisionCoastalSeg.value = ModelPrecision.fromWire(s.aiPrecisionCoastalSeg)
            }
            if (prev == null || prev.aiPrecisionFishDet != s.aiPrecisionFishDet) {
                _aiPrecisionFishDet.value = ModelPrecision.fromWire(s.aiPrecisionFishDet)
            }
            if (prev == null || prev.aiPrecisionReticleCls != s.aiPrecisionReticleCls) {
                _aiPrecisionReticleCls.value = ModelPrecision.fromWire(s.aiPrecisionReticleCls)
            }
            if (prev == null || prev.aiPrecisionInlandSeg != s.aiPrecisionInlandSeg) {
                _aiPrecisionInlandSeg.value = ModelPrecision.fromWire(s.aiPrecisionInlandSeg)
            }
            if (prev == null || prev.aiPrecisionBeachSeg != s.aiPrecisionBeachSeg) {
                _aiPrecisionBeachSeg.value = ModelPrecision.fromWire(s.aiPrecisionBeachSeg)
            }
            if (prev == null || prev.aiPrecisionBeachcombingDet != s.aiPrecisionBeachcombingDet) {
                _aiPrecisionBeachcombingDet.value = ModelPrecision.fromWire(s.aiPrecisionBeachcombingDet)
            }
            if (prev == null || prev.aiPrecisionBeachcombingDetCrop != s.aiPrecisionBeachcombingDetCrop) {
                _aiPrecisionBeachcombingDetCrop.value = ModelPrecision.fromWire(s.aiPrecisionBeachcombingDetCrop)
            }
            if (prev == null || prev.aiPrecisionChopTileSeg != s.aiPrecisionChopTileSeg) {
                _aiPrecisionChopTileSeg.value = ModelPrecision.fromWire(s.aiPrecisionChopTileSeg)
            }
            if (prev == null || prev.aiPrecisionChopViewgenSeg != s.aiPrecisionChopViewgenSeg) {
                _aiPrecisionChopViewgenSeg.value = ModelPrecision.fromWire(s.aiPrecisionChopViewgenSeg)
            }
            if (prev == null || prev.suppressDeviceConfigWarning != s.suppressDeviceConfigWarning) {
                _suppressDeviceConfigWarning.value = s.suppressDeviceConfigWarning.toBoolean()
            }
            if (prev == null || prev.suppressForegroundModeWarning != s.suppressForegroundModeWarning) {
                _suppressForegroundModeWarning.value = s.suppressForegroundModeWarning.toBoolean()
            }
            if (prev == null || prev.redeemAutoSyncBeforeRun != s.redeemAutoSyncBeforeRun) {
                _redeemAutoSyncBeforeRun.value = s.redeemAutoSyncBeforeRun.toBoolean()
            }
            if (prev == null || prev.redeemSelectedAccountHash != s.redeemSelectedAccountHash) {
                _redeemSelectedAccountHash.value =
                    RedeemCodeSyncRepository.sanitizeAccountHash(s.redeemSelectedAccountHash)
            }
            if (prev == null || prev.preserveRootPrivilege != s.preserveRootPrivilege) {
                _preserveRootPrivilege.value = s.preserveRootPrivilege.toBoolean()
            }
            if (prev == null || prev.virtualDisplayFocusBoost != s.virtualDisplayFocusBoost) {
                _virtualDisplayFocusBoost.value = s.virtualDisplayFocusBoost.toBoolean()
            }
            if (prev == null || prev.previewSmoothnessMode != s.previewSmoothnessMode) {
                _previewSmoothnessMode.value = PreviewSmoothnessMode.parse(s.previewSmoothnessMode)
            }
            if (prev == null || prev.multiAccountStatsEnabled != s.multiAccountStatsEnabled) {
                _multiAccountStatsEnabled.value = s.multiAccountStatsEnabled.toBoolean()
            }
            if (prev == null || prev.fishDetLutEnabled != s.fishDetLutEnabled) {
                _fishDetLutEnabled.value = s.fishDetLutEnabled.toBoolean()
            }
            if (prev == null || prev.fishDetLutMode != s.fishDetLutMode) {
                _fishDetLutMode.value = FishDetLutConfig.sanitizeMode(s.fishDetLutMode)
            }
            if (prev == null || prev.fishDetLutDarkLumaThresholdPct != s.fishDetLutDarkLumaThresholdPct) {
                _fishDetLutDarkLumaThresholdPct.value =
                    FishDetLutConfig.parseDarkLumaThresholdPct(s.fishDetLutDarkLumaThresholdPct)
            }
            if (prev == null || prev.fishDetLutGammaMinPct != s.fishDetLutGammaMinPct) {
                _fishDetLutGammaMinPct.value = FishDetLutConfig.parseGammaMinPct(s.fishDetLutGammaMinPct)
            }
            if (prev == null || prev.fishDetLutWbEnabled != s.fishDetLutWbEnabled) {
                _fishDetLutWbEnabled.value = s.fishDetLutWbEnabled.toBoolean()
            }
            if (prev == null || prev.fishDetLutGainMaxPct != s.fishDetLutGainMaxPct) {
                _fishDetLutGainMaxPct.value = FishDetLutConfig.parseGainMaxPct(s.fishDetLutGainMaxPct)
            }
            if (prev == null || prev.fishDetLutUpdateInterval != s.fishDetLutUpdateInterval) {
                _fishDetLutUpdateInterval.value = FishDetLutConfig.parseUpdateInterval(s.fishDetLutUpdateInterval)
            }
            if (prev == null || prev.experimentalTasksEnabled != s.experimentalTasksEnabled) {
                _experimentalTasksEnabled.value = s.experimentalTasksEnabled.toBoolean()
            }
            if (prev == null || prev.shutdownAfterTaskEnabled != s.shutdownAfterTaskEnabled) {
                _shutdownAfterTaskEnabled.value = s.shutdownAfterTaskEnabled.toBoolean()
            }
            if (prev == null || prev.shutdownOnTaskEnd != s.shutdownOnTaskEnd) {
                _shutdownOnTaskEnd.value = parseShutdownOnTaskEnd(s.shutdownOnTaskEnd)
            }
            if (prev == null || prev.autoCheckHotfix != s.autoCheckHotfix) {
                _autoCheckHotfix.value = s.autoCheckHotfix.toBoolean()
            }
            if (prev == null || prev.autoFetchAnnouncements != s.autoFetchAnnouncements) {
                _autoFetchAnnouncements.value = s.autoFetchAnnouncements.toBoolean()
            }
            if (prev == null || prev.disableLivePreview != s.disableLivePreview) {
                _disableLivePreview.value = s.disableLivePreview.toBoolean()
            }
            if (prev == null || prev.floatingLiveStatsCardEnabled != s.floatingLiveStatsCardEnabled) {
                _floatingLiveStatsCardEnabled.value = s.floatingLiveStatsCardEnabled.toBoolean()
            }
            if (prev == null || prev.firstRunWizardCompleted != s.firstRunWizardCompleted) {
                _firstRunWizardCompleted.value = s.firstRunWizardCompleted
            }
            lastAppliedSnapshot = s
        }
    }

    suspend fun setStartupBackend(backend: RemoteBackend) = with(AppSettingsSchema) {
        context.dataStore.edit { it[startupBackend] = backend.name }
    }

    suspend fun setSkipShizukuCheck(skip: Boolean) = with(AppSettingsSchema) {
        context.dataStore.edit { it[skipShizukuCheck] = skip.toString() }
    }

    suspend fun setShizukuLaunchPackage(packageName: String) = with(AppSettingsSchema) {
        context.dataStore.edit { it[shizukuLaunchPackage] = packageName }
    }

    suspend fun setShizukuShortcutEnabled(enabled: Boolean) = with(AppSettingsSchema) {
        context.dataStore.edit { it[shizukuShortcutEnabled] = enabled.toString() }
    }

    override suspend fun setRunMode(mode: RunMode): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[runMode] = mode.name }
    }

    override suspend fun setOverlayControlMode(mode: OverlayControlMode): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[overlayControlMode] = mode.name }
    }

    override suspend fun setScreenSaverEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[screenSaverEnabled] = enabled.toString() }
    }

    override suspend fun setVolumeKeyEmergencyStop(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[volumeKeyEmergencyStop] = enabled.toString() }
        // 同步刷新内存值，确保运行期前台服务立即装卸音量键急停监听
        _volumeKeyEmergencyStop.value = enabled
    }

    override suspend fun setBlackScreensaverAutoEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[blackScreensaverAutoEnabled] = enabled.toString() }
        _blackScreensaverAutoEnabled.value = enabled
    }

    /**
     * 原子清空 `app_settings.preferences_pb` 中的全部键（含本机推理/LUT/预览/主题/更新/无障碍急停等非便携键），
     * 仅保留用户已填 Mirror酱 CDK 与可选 GitHub Token（本地授权凭据，防止误删），并同步刷新全部内存 StateFlow 至出厂默认。
     * 绝不触碰任何钓鱼/收获/账号统计数据。
     */
    override suspend fun resetAllDefaults() {
        var preservedCdk = ""
        var preservedGithubToken = ""
        context.dataStore.edit { prefs ->
            preservedCdk = prefs[AppSettingsSchema.mirrorchyanCdk].orEmpty()
            preservedGithubToken = prefs[AppSettingsSchema.githubToken].orEmpty()
            prefs.clear()
            if (preservedCdk.isNotEmpty()) {
                prefs[AppSettingsSchema.mirrorchyanCdk] = preservedCdk
            }
            if (preservedGithubToken.isNotEmpty()) {
                prefs[AppSettingsSchema.githubToken] = preservedGithubToken
            }
        }
        applySnapshotToFlows(
            defaults.copy(
                mirrorchyanCdk = preservedCdk,
                githubToken = preservedGithubToken,
            ),
            allowSelfHeal = false,
        )
        com.aliothmoon.maafw.stats.AccountScopedStatsBus.setMultiAccountEnabled(
            defaults.multiAccountStatsEnabled.toBoolean(),
        )
    }

    override suspend fun setCloseAppAfterTask(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[closeAppAfterTask] = enabled.toString() }
    }

    override suspend fun setTouchPreviewEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[touchPreviewEnabled] = enabled.toString() }
    }

    override suspend fun setResolutionPreset(preset: ResolutionPreset): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[resolutionPreset] = preset.id }
        // DataStore collect 为异步调度；落盘后立即同步内存快照，避免紧随其后的 start_task 读到旧分辨率档位
        _resolutionPreset.value = preset
    }

    override suspend fun setVirtualDisplayBackend(backend: VirtualDisplayBackend): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[virtualDisplayBackend] = backend.name }
        _virtualDisplayBackend.value = backend
    }

    override suspend fun setResolutionPolicy(policy: DisplayResolutionPolicy): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[resolutionPolicy] = policy.wire }
        _resolutionPolicy.value = policy
    }

    override suspend fun setLastVerifiedResolutionPreset(preset: ResolutionPreset?): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[lastVerifiedResolutionPreset] = preset?.id.orEmpty() }
    }

    private fun parseOptionalResolutionPreset(rawId: String): ResolutionPreset? {
        if (rawId.isBlank()) return null
        val lookup = ResolutionPresets.resolveDetailed(rawId)
        return when (lookup) {
            is com.aliothmoon.maafw.runner.ResolutionLookupResult.PresetMatched -> lookup.preset
            is com.aliothmoon.maafw.runner.ResolutionLookupResult.CustomValid -> lookup.preset
            else -> null
        }
    }

    override suspend fun setDebugMode(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { prefs ->
            // 后续切换开发者调试模式时，不覆盖已迁移的运行日志显示偏好。
            if (prefs[runLogLevels].isNullOrBlank()) {
                prefs[runLogLevels] = RunLogVisibility.decode(null, prefs[debugMode].toBoolean()).encode()
            }
            prefs[debugMode] = enabled.toString()
        }
    }

    override suspend fun setRunLogLevel(level: LogSeverityFilter, enabled: Boolean): Unit = with(AppSettingsSchema) {
        // DataStore 串行提交编辑，连续点击不同级别开关不会相互覆盖。
        context.dataStore.edit { prefs ->
            val prior = RunLogVisibility.decode(prefs[runLogLevels], prefs[debugMode].toBoolean())
            prefs[runLogLevels] = prior.withLevel(level, enabled).encode()
        }
    }

    override suspend fun setSaveOnError(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[saveOnError] = enabled.toString() }
    }

    override suspend fun setThemeStyle(style: ThemeStyle): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[themeStyle] = style.name }
    }

    override suspend fun setCustomThemeConfig(config: com.aliothmoon.maafw.theme.CustomThemeConfig): Unit =
        with(AppSettingsSchema) {
            context.dataStore.edit { it[customThemeConfig] = config.normalized().encode() }
        }

    override suspend fun setUiScale(scale: Int): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[uiScale] = UiScale.format(scale) }
    }

    /** 开关与令牌一起写：换图成功才启用，关闭时清令牌，两步分开写会让中间态去解码一张不存在的图 */
    suspend fun setWallpaperState(enabled: Boolean, token: String) = with(AppSettingsSchema) {
        context.dataStore.edit {
            it[wallpaperEnabled] = enabled.toString()
            it[wallpaperToken] = token
        }
    }

    suspend fun setWallpaperEnabled(enabled: Boolean) = with(AppSettingsSchema) {
        context.dataStore.edit { it[wallpaperEnabled] = enabled.toString() }
    }

    suspend fun setWallpaperImageAlpha(percent: Int) = with(AppSettingsSchema) {
        context.dataStore.edit { it[wallpaperImageAlpha] = percent.coerceIn(0, 100).toString() }
    }

    suspend fun setWallpaperScrim(percent: Int) = with(AppSettingsSchema) {
        context.dataStore.edit { it[wallpaperScrim] = percent.coerceIn(0, 100).toString() }
    }

    suspend fun setWallpaperBlur(percent: Int) = with(AppSettingsSchema) {
        context.dataStore.edit { it[wallpaperBlur] = percent.coerceIn(0, 100).toString() }
    }

    suspend fun setEventNotificationLevel(level: EventNotificationLevel) = with(AppSettingsSchema) {
        context.dataStore.edit { it[eventNotificationLevel] = level.name }
    }

    suspend fun setLiveBackend(backend: LiveBackend?) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveBackend] = backend?.name.orEmpty() }
    }

    suspend fun setLiveChipContent(content: LiveChipContent) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveChipContent] = content.name }
    }

    suspend fun setLiveColorScheme(scheme: LiveColorScheme) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveColorScheme] = scheme.name }
    }

    suspend fun setLiveCustomColor(hex: String) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveCustomColor] = hex }
    }

    suspend fun setLiveTrackerIcon(icon: LiveTrackerIcon) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveTrackerIcon] = icon.name }
    }

    suspend fun setLiveCustomTrackerPath(path: String) = with(AppSettingsSchema) {
        context.dataStore.edit { it[liveCustomTrackerPath] = path }
    }

    suspend fun clearLiveCustomTracker() = with(AppSettingsSchema) {
        context.dataStore.edit {
            it[liveTrackerIcon] = LiveTrackerIcon.DEFAULT.name
            it[liveCustomTrackerPath] = ""
        }
    }

    override suspend fun setWakeUnlockType(type: String): Unit = with(AppSettingsSchema) {
        if (type !in UnlockCredential.TYPES) return
        context.dataStore.edit { it[wakeUnlockType] = type }
    }

    /** 只留数字：注入按键只能打出 0-9，图案与密码锁屏的面板模拟不出来；05-08 经 CredentialCipher 加密落盘 */
    override suspend fun setWakeCredential(credential: String): Unit = with(AppSettingsSchema) {
        val encrypted = encryptWakeCredential(credential, credentialCipher)
        context.dataStore.edit { it[wakeCredential] = encrypted }
    }

    override suspend fun setRunDurationLimitEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[runDurationLimitEnabled] = enabled.toString() }
    }

    override suspend fun setRunDurationLimitMinutes(minutes: Int): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[runDurationLimitMinutes] = RunDurationLimit.normalize(minutes).toString() }
    }

    override suspend fun setContinueOnTaskFailure(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[continueOnTaskFailure] = enabled.toString() }
        _continueOnTaskFailure.value = enabled
    }

    override suspend fun setMaxConsecutiveTaskFailures(count: Int): Unit = with(AppSettingsSchema) {
        val clamped = count.coerceIn(
            QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
            QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
        )
        context.dataStore.edit { it[maxConsecutiveTaskFailures] = clamped.toString() }
        _maxConsecutiveTaskFailures.value = clamped
    }

    override suspend fun setAutoRelaunchOnInputFailure(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoRelaunchOnInputFailure] = enabled.toString() }
        _autoRelaunchOnInputFailure.value = enabled
    }

    override suspend fun setAutoRelaunchMaxAttempts(count: Int): Unit = with(AppSettingsSchema) {
        val clamped = AppRecoveryPolicyConfig.clampMaxAttempts(count)
        context.dataStore.edit { it[autoRelaunchMaxAttempts] = clamped.toString() }
        _autoRelaunchMaxAttempts.value = clamped
    }

    override suspend fun setAutoRelaunchOnUnexpectedTaskFailure(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoRelaunchOnUnexpectedTaskFailure] = enabled.toString() }
        _autoRelaunchOnUnexpectedTaskFailure.value = enabled
    }

    override suspend fun setAutoRelaunchResetAttemptsOnRecovery(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoRelaunchResetAttemptsOnRecovery] = enabled.toString() }
        _autoRelaunchResetAttemptsOnRecovery.value = enabled
    }

    override suspend fun setSkipStartAppWhenInWorld(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[skipStartAppWhenInWorld] = enabled.toString() }
        _skipStartAppWhenInWorld.value = enabled
    }

    override suspend fun setTelemetryEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        val confirmedAt = if (enabled) System.currentTimeMillis().coerceAtLeast(1L) else 0L
        context.dataStore.edit {
            it[telemetryEnabled] = enabled.toString()
            if (enabled) {
                // PR #1926: 显式开启遥测时同步落盘当前隐私政策版本与确认时间戳
                it[telemetryPolicyVersion] = AppSettings.TELEMETRY_POLICY_VERSION
                it[telemetryConfirmedAtMs] = confirmedAt.toString()
            } else {
                // 关闭主遥测时同步原子撤回二级优化开关，确保冷重启与内存态严格自洽
                it[telemetryAttachScreenshots] = false.toString()
            }
        }
        _telemetryEnabled.value = enabled
        if (enabled) {
            _telemetryPolicyVersion.value = AppSettings.TELEMETRY_POLICY_VERSION
            _telemetryConfirmedAtMs.value = confirmedAt
        } else {
            _telemetryAttachScreenshots.value = false
        }
    }

    override suspend fun setTelemetryAttachScreenshots(enabled: Boolean): Unit = with(AppSettingsSchema) {
        var effective = false
        context.dataStore.edit { prefs ->
            val validConsent = AppSettings.hasValidTelemetryConsent(
                policyVersion = prefs[telemetryPolicyVersion],
                confirmedAtMs = prefs[telemetryConfirmedAtMs],
            )
            // 仅采信事务内 DataStore 持久化同意态，绝不回退过期内存态
            val mainOn = prefs[telemetryEnabled]?.toBoolean() == true && validConsent
            effective = mainOn && enabled
            prefs[telemetryAttachScreenshots] = effective.toString()
        }
        _telemetryAttachScreenshots.value = effective
    }

    override suspend fun setAutoCheckUpdate(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoCheckUpdate] = enabled.toString() }
    }

    override suspend fun setAutoDownloadPolicy(policy: AutoDownloadPolicy): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoDownloadUpdate] = policy.name }
    }

    override suspend fun setUpdateChannel(channel: UpdateChannel): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[updateChannel] = channel.name }
    }

    override suspend fun setUpdateSource(source: UpdateSource): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[updateSource] = source.name }
    }

    override suspend fun setPipOnHome(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[pipOnHome] = enabled.toString() }
    }

    override suspend fun setMirrorchyanCdk(cdk: String): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[mirrorchyanCdk] = cdk.trim() }
    }

    override suspend fun setGithubToken(token: String): Unit = with(AppSettingsSchema) {
        val sanitized = sanitizeGithubToken(token)
        val encrypted = encryptGithubToken(sanitized, credentialCipher)
        context.dataStore.edit { it[githubToken] = encrypted }
        // 落盘后立即刷新内存流，确保用户粘贴后紧接着点击检查更新不会读到旧值；
        // 保持 cachedGithubTokenCiphertext 由 DataStore collect 幂等收敛，杜绝并发写乱序陈旧
        _githubToken.value = sanitized
    }

    override suspend fun setScheduleAppBlacklisted(packageName: String, blacklisted: Boolean) {
        if (packageName.isBlank()) return
        with(AppSettingsSchema) {
            // 读改写放在同一个 edit 里，连点不丢
            context.dataStore.edit { prefs ->
                val current = parsePackageList(prefs[scheduleAppBlacklist].orEmpty())
                val next = if (blacklisted) current + packageName else current - packageName
                prefs[scheduleAppBlacklist] = next.joinToString(",")
            }
        }
    }

    override suspend fun setThermalGuardEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[thermalGuardEnabled] = enabled.toString() }
    }

    override suspend fun setDeveloperModeEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[developerModeEnabled] = enabled.toString() }
    }

    override suspend fun setAiInferenceThreads(threads: Int): Unit = with(AppSettingsSchema) {
        val clamped = CpuTopologyProbe.clampConfiguredThreads(threads, hardwareThreadCap)
        context.dataStore.edit { it[aiInferenceThreads] = clamped.toString() }
        // 落盘后立即同步内存快照，避免紧随其后的 startRun 读到旧线程数未能热切重拉 agent
        _aiInferenceThreads.value = clamped
    }

    override suspend fun setAiInferenceEp(ep: InferenceEp): Unit = with(AppSettingsSchema) {
        val normalized = ep.toSelectable()
        context.dataStore.edit { prefs ->
            prefs[aiInferenceEp] = normalized.wire
        }
        _aiInferenceEp.value = normalized
    }

    override suspend fun setAiCpuAffinity(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { prefs ->
            prefs[aiCpuAffinity] = enabled
        }
        _aiCpuAffinity.value = enabled
    }

    override suspend fun setAiNcnnFp16(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { prefs ->
            prefs[aiNcnnFp16] = enabled
        }
        _aiNcnnFp16.value = enabled
    }

    override suspend fun setExperimentalMobileModels(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { prefs ->
            prefs[experimentalMobileModels] = enabled
        }
        // 落盘后立即同步内存快照，确保紧随其后的 startRun 立刻注入最新 PETIT_EXPERIMENTAL_MOBILE_MODELS
        _experimentalMobileModels.value = enabled
    }

    override suspend fun setAiModelPrecision(modelId: String, precision: ModelPrecision): Unit = with(AppSettingsSchema) {
        when (modelId) {
            AiModelIds.COASTAL_SEG -> {
                context.dataStore.edit { it[aiPrecisionCoastalSeg] = precision.wire }
                _aiPrecisionCoastalSeg.value = precision
            }
            AiModelIds.FISH_DET -> {
                context.dataStore.edit { it[aiPrecisionFishDet] = precision.wire }
                _aiPrecisionFishDet.value = precision
            }
            AiModelIds.RETICLE_CLS -> {
                context.dataStore.edit { it[aiPrecisionReticleCls] = precision.wire }
                _aiPrecisionReticleCls.value = precision
            }
            AiModelIds.INLAND_SEG -> {
                context.dataStore.edit { it[aiPrecisionInlandSeg] = precision.wire }
                _aiPrecisionInlandSeg.value = precision
            }
            AiModelIds.BEACH_SEG -> {
                context.dataStore.edit { it[aiPrecisionBeachSeg] = precision.wire }
                _aiPrecisionBeachSeg.value = precision
            }
            AiModelIds.BEACHCOMBING_DET -> {
                context.dataStore.edit { it[aiPrecisionBeachcombingDet] = precision.wire }
                _aiPrecisionBeachcombingDet.value = precision
            }
            AiModelIds.BEACHCOMBING_DET_CROP -> {
                context.dataStore.edit { it[aiPrecisionBeachcombingDetCrop] = precision.wire }
                _aiPrecisionBeachcombingDetCrop.value = precision
            }
            AiModelIds.CHOP_TILE_SEG -> {
                context.dataStore.edit { it[aiPrecisionChopTileSeg] = precision.wire }
                _aiPrecisionChopTileSeg.value = precision
            }
            AiModelIds.CHOP_VIEWGEN_SEG -> {
                context.dataStore.edit { it[aiPrecisionChopViewgenSeg] = precision.wire }
                _aiPrecisionChopViewgenSeg.value = precision
            }
        }
    }

    override suspend fun setSuppressDeviceConfigWarning(suppress: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[suppressDeviceConfigWarning] = suppress.toString() }
        // 落盘后立即同步内存快照，避免确认启动并勾选「永不提示」后紧接着重跑读到旧状态
        _suppressDeviceConfigWarning.value = suppress
    }

    override suspend fun setSuppressForegroundModeWarning(suppress: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[suppressForegroundModeWarning] = suppress.toString() }
        // 落盘后立即同步内存快照，避免勾选「永不提示」确认后再次切换仍读到旧状态
        _suppressForegroundModeWarning.value = suppress
    }

    override suspend fun setRedeemAutoSyncBeforeRun(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[redeemAutoSyncBeforeRun] = enabled.toString() }
        _redeemAutoSyncBeforeRun.value = enabled
    }

    override suspend fun setRedeemSelectedAccountHash(accountHash: String): Unit = with(AppSettingsSchema) {
        val safeKey = RedeemCodeSyncRepository.sanitizeAccountHash(accountHash)
        context.dataStore.edit { it[redeemSelectedAccountHash] = safeKey }
        _redeemSelectedAccountHash.value = safeKey
    }

    override suspend fun setPreserveRootPrivilege(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[preserveRootPrivilege] = enabled.toString() }
        // 落盘后立即同步内存快照，避免紧随其后的 Root 重连仍读到旧开关状态
        _preserveRootPrivilege.value = enabled
    }

    override suspend fun setVirtualDisplayFocusBoost(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[virtualDisplayFocusBoost] = enabled.toString() }
        _virtualDisplayFocusBoost.value = enabled
    }

    override suspend fun setPreviewSmoothnessMode(mode: PreviewSmoothnessMode): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[previewSmoothnessMode] = mode.name }
        _previewSmoothnessMode.value = mode
    }

    override suspend fun setMultiAccountStatsEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        if (!com.aliothmoon.maafw.stats.AccountScopedStatsBus.setMultiAccountEnabled(enabled)) {
            Timber.w("Skipped persisting multiAccountStatsEnabled=%s while run is active", enabled)
            return@with
        }
        context.dataStore.edit { it[multiAccountStatsEnabled] = enabled.toString() }
        _multiAccountStatsEnabled.value = enabled
    }

    override suspend fun setFishDetLutEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[fishDetLutEnabled] = enabled.toString() }
        _fishDetLutEnabled.value = enabled
    }

    override suspend fun setFishDetLutMode(mode: String): Unit = with(AppSettingsSchema) {
        val sanitized = FishDetLutConfig.sanitizeMode(mode)
        context.dataStore.edit { it[fishDetLutMode] = sanitized }
        _fishDetLutMode.value = sanitized
    }

    override suspend fun setFishDetLutDarkLumaThresholdPct(pct: Int): Unit = with(AppSettingsSchema) {
        val clamped = FishDetLutConfig.clampDarkLumaThresholdPct(pct)
        context.dataStore.edit { it[fishDetLutDarkLumaThresholdPct] = clamped.toString() }
        _fishDetLutDarkLumaThresholdPct.value = clamped
    }

    override suspend fun setFishDetLutGammaMinPct(pct: Int): Unit = with(AppSettingsSchema) {
        val clamped = FishDetLutConfig.clampGammaMinPct(pct)
        context.dataStore.edit { it[fishDetLutGammaMinPct] = clamped.toString() }
        _fishDetLutGammaMinPct.value = clamped
    }

    override suspend fun setFishDetLutWbEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[fishDetLutWbEnabled] = enabled.toString() }
        _fishDetLutWbEnabled.value = enabled
    }

    override suspend fun setFishDetLutGainMaxPct(pct: Int): Unit = with(AppSettingsSchema) {
        val clamped = FishDetLutConfig.clampGainMaxPct(pct)
        context.dataStore.edit { it[fishDetLutGainMaxPct] = clamped.toString() }
        _fishDetLutGainMaxPct.value = clamped
    }

    override suspend fun setFishDetLutUpdateInterval(interval: Int): Unit = with(AppSettingsSchema) {
        val sanitized = FishDetLutConfig.sanitizeUpdateInterval(interval)
        context.dataStore.edit { it[fishDetLutUpdateInterval] = sanitized.toString() }
        _fishDetLutUpdateInterval.value = sanitized
    }

    override suspend fun setExperimentalTasksEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[experimentalTasksEnabled] = enabled.toString() }
        _experimentalTasksEnabled.value = enabled
    }

    override suspend fun setShutdownAfterTaskEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit {
            it[shutdownAfterTaskEnabled] = enabled.toString()
            if (!enabled) {
                it[shutdownOnTaskEnd] = com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF.name
            }
        }
        _shutdownAfterTaskEnabled.value = enabled
        if (!enabled) {
            _shutdownOnTaskEnd.value = com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF
        }
    }

    override suspend fun setShutdownOnTaskEnd(
        mode: com.aliothmoon.maafw.domain.ShutdownOnTaskEnd,
    ): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[shutdownOnTaskEnd] = mode.name }
        _shutdownOnTaskEnd.value = mode
    }

    override suspend fun setAutoCheckHotfix(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoCheckHotfix] = enabled.toString() }
        _autoCheckHotfix.value = enabled
    }

    override suspend fun setAutoFetchAnnouncements(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[autoFetchAnnouncements] = enabled.toString() }
        _autoFetchAnnouncements.value = enabled
    }

    override suspend fun setDisableLivePreview(disabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[disableLivePreview] = disabled.toString() }
        _disableLivePreview.value = disabled
    }

    override suspend fun setFloatingLiveStatsCardEnabled(enabled: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[floatingLiveStatsCardEnabled] = enabled.toString() }
        _floatingLiveStatsCardEnabled.value = enabled
    }

    override suspend fun setFirstRunWizardCompleted(completed: Boolean): Unit = with(AppSettingsSchema) {
        context.dataStore.edit { it[firstRunWizardCompleted] = completed }
        _firstRunWizardCompleted.value = completed
    }

    /** 导出配置带走的那几项，键是 DataStore 里的键名；没写过的项按默认值导出，文件里一眼看得全 */
    suspend fun portableSettings(): Map<String, String> {
        val current = settings.first()
        return PORTABLE_SETTINGS.associate { (key, read) -> key.name to read(current) }
    }

    /**
     * 恢复备份里的设置：只认 [PORTABLE_SETTINGS] 里的键，文件里没有的项不动。
     * 值照旧以文本落盘，非法值读的时候各自回落默认，与手改 DataStore 同一套兜底
     */
    suspend fun importPortableSettings(values: Map<String, String>) {
        context.dataStore.edit { prefs ->
            PORTABLE_SETTINGS.forEach { (key, _) ->
                values[key.name]?.let { raw ->
                    prefs[key] = sanitizePortableImportValue(key, raw)
                }
            }
        }
    }

    private fun parseWallpaper(s: AppSettings) = WallpaperSettings(
        enabled = s.wallpaperEnabled.toBoolean(),
        token = s.wallpaperToken,
        imageAlpha = parsePercent(s.wallpaperImageAlpha, 80),
        scrim = parsePercent(s.wallpaperScrim, 25),
        blur = parsePercent(s.wallpaperBlur, 0),
    )

    private fun parseLiveStyle(s: AppSettings) = LiveStyle.parse(
        chipContent = s.liveChipContent,
        colorScheme = s.liveColorScheme,
        customColor = s.liveCustomColor,
        trackerIcon = s.liveTrackerIcon,
        customTrackerPath = s.liveCustomTrackerPath,
    )

    private fun parsePackageList(raw: String): Set<String> =
        raw.split(',').map { it.trim() }.filter { it.isNotEmpty() }.toSet()

    private fun parsePercent(raw: String, default: Int): Int = raw.toIntOrNull()?.coerceIn(0, 100) ?: default

    /** 盘上是历史遗留或手改的非法值时回落默认，不让设置读取本身抛异常 */
    private fun parseBackend(raw: String): RemoteBackend =
        runCatching { RemoteBackend.valueOf(raw) }.getOrDefault(RemoteBackend.SHIZUKU)

    /**
     * 没选过（空串）一律「无密码」，不按有没有 PIN 推断：推断值会随 PIN 输入框的增删来回跳。
     * 老版本「开关 + PIN」的用户由 [WakeUnlockTypeMigration] 写成确定值
     */
    private fun parseWakeUnlockType(raw: String): String =
        if (raw in UnlockCredential.TYPES) raw else UnlockCredential.TYPE_SWIPE

    private fun parseRunMode(raw: String): RunMode = RunMode.resolve(raw, BuildConfig.MAFW_FOREGROUND_ALLOWED)

    private fun parseShutdownOnTaskEnd(raw: String): com.aliothmoon.maafw.domain.ShutdownOnTaskEnd =
        runCatching { com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.valueOf(raw) }
            .getOrDefault(com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF)

    private fun parseOverlayMode(raw: String): OverlayControlMode =
        runCatching { OverlayControlMode.valueOf(raw) }.getOrDefault(OverlayControlMode.FLOAT_BALL)

    private fun parseThemeStyle(raw: String): ThemeStyle = resolveThemeStyle(raw)

    private fun parseLiveBackend(raw: String): LiveBackend? =
        raw.takeIf(String::isNotEmpty)?.let { runCatching { LiveBackend.valueOf(it) }.getOrNull() }

    private fun parseEventNotificationLevel(raw: String): EventNotificationLevel =
        runCatching { EventNotificationLevel.valueOf(raw) }.getOrDefault(EventNotificationLevel.DEFAULT)

    private fun parseUpdateChannel(raw: String): UpdateChannel =
        runCatching { UpdateChannel.valueOf(raw) }.getOrDefault(UpdateChannel.STABLE)

    private fun parseMaxConsecutiveFailures(raw: String): Int =
        raw.toIntOrNull()?.coerceIn(
            QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
            QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
        ) ?: QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES

    private fun parseAutoRelaunchMaxAttempts(raw: String): Int =
        AppRecoveryPolicyConfig.parseMaxAttempts(raw)
}
