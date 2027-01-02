package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.RunLogVisibility

import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UnlockCredential
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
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
import com.aliothmoon.maafw.theme.CustomThemeConfig
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.UiScale
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateSource
import kotlinx.coroutines.flow.MutableStateFlow

class FakeAppSettingsGateway : AppSettingsGateway {

    override val loaded = MutableStateFlow(true)

    // 与生产默认一致，默认关闭；启动自检的用例显式置 true
    override val autoCheckUpdate = MutableStateFlow(false)

    override suspend fun setAutoCheckUpdate(enabled: Boolean) {
        autoCheckUpdate.value = enabled
    }

    override val autoDownloadPolicy = MutableStateFlow(AutoDownloadPolicy.OFF)

    override suspend fun setAutoDownloadPolicy(policy: AutoDownloadPolicy) {
        autoDownloadPolicy.value = policy
    }

    override val runMode = MutableStateFlow(RunMode.BACKGROUND)

    override suspend fun setRunMode(mode: RunMode) {
        runMode.value = mode
    }

    override val overlayControlMode = MutableStateFlow(OverlayControlMode.FLOAT_BALL)

    override suspend fun setOverlayControlMode(mode: OverlayControlMode) {
        overlayControlMode.value = mode
    }

    override val screenSaverEnabled = MutableStateFlow(false)

    override suspend fun setScreenSaverEnabled(enabled: Boolean) {
        screenSaverEnabled.value = enabled
    }

    override val volumeKeyEmergencyStop = MutableStateFlow(true)

    override suspend fun setVolumeKeyEmergencyStop(enabled: Boolean) {
        volumeKeyEmergencyStop.value = enabled
    }

    override val blackScreensaverAutoEnabled = MutableStateFlow(false)

    override suspend fun setBlackScreensaverAutoEnabled(enabled: Boolean) {
        blackScreensaverAutoEnabled.value = enabled
    }

    override val closeAppAfterTask = MutableStateFlow(false)

    override suspend fun setCloseAppAfterTask(enabled: Boolean) {
        closeAppAfterTask.value = enabled
    }

    override val touchPreviewEnabled = MutableStateFlow(true)

    override suspend fun setTouchPreviewEnabled(enabled: Boolean) {
        touchPreviewEnabled.value = enabled
    }

    override val resolutionPreset = MutableStateFlow(ResolutionPresets.builtIn.first())

    override suspend fun setResolutionPreset(preset: ResolutionPreset) {
        resolutionPreset.value = preset
    }

    override val virtualDisplayBackend = MutableStateFlow(VirtualDisplayBackend.AUTO)

    override suspend fun setVirtualDisplayBackend(backend: VirtualDisplayBackend) {
        virtualDisplayBackend.value = backend
    }

    override val resolutionPolicy = MutableStateFlow(DisplayResolutionPolicy.FOLLOW_RESOURCE)

    override suspend fun setResolutionPolicy(policy: DisplayResolutionPolicy) {
        resolutionPolicy.value = policy
    }

    override val lastVerifiedResolutionPreset = MutableStateFlow<ResolutionPreset?>(null)

    override suspend fun setLastVerifiedResolutionPreset(preset: ResolutionPreset?) {
        lastVerifiedResolutionPreset.value = preset
    }

    override val runLogVisibility = MutableStateFlow(RunLogVisibility())

    override suspend fun setRunLogLevel(level: LogSeverityFilter, enabled: Boolean) {
        runLogVisibility.value = runLogVisibility.value.withLevel(level, enabled)
    }

    override val debugMode = MutableStateFlow(false)

    override suspend fun setDebugMode(enabled: Boolean) {
        debugMode.value = enabled
    }

    override val saveOnError = MutableStateFlow(true)

    override suspend fun setSaveOnError(enabled: Boolean) {
        saveOnError.value = enabled
    }

    override val themeStyle = MutableStateFlow(ThemeStyle.DEFAULT)

    override suspend fun setThemeStyle(style: ThemeStyle) {
        themeStyle.value = style
    }

    override val customThemeConfig = MutableStateFlow(CustomThemeConfig.Default)

    override suspend fun setCustomThemeConfig(config: CustomThemeConfig) {
        customThemeConfig.value = config.normalized()
    }

    override val uiScale = MutableStateFlow(UiScale.AUTO)

    override suspend fun setUiScale(scale: Int) {
        uiScale.value = scale
    }

    override val wakeUnlockType = MutableStateFlow(UnlockCredential.TYPE_SWIPE)

    override suspend fun setWakeUnlockType(type: String) {
        wakeUnlockType.value = type
    }

    override val wakeCredential = MutableStateFlow("")

    override suspend fun setWakeCredential(credential: String) {
        wakeCredential.value = credential.filter { it in '0'..'9' }
    }

    override val runDurationLimitEnabled = MutableStateFlow(false)

    override suspend fun setRunDurationLimitEnabled(enabled: Boolean) {
        runDurationLimitEnabled.value = enabled
    }

    override val runDurationLimitMinutes = MutableStateFlow(RunDurationLimit.DEFAULT_MINUTES)

    override suspend fun setRunDurationLimitMinutes(minutes: Int) {
        runDurationLimitMinutes.value = RunDurationLimit.normalize(minutes)
    }

    override val continueOnTaskFailure = MutableStateFlow(false)

    override suspend fun setContinueOnTaskFailure(enabled: Boolean) {
        continueOnTaskFailure.value = enabled
    }

    override val maxConsecutiveTaskFailures =
        MutableStateFlow(QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES)

    override suspend fun setMaxConsecutiveTaskFailures(count: Int) {
        maxConsecutiveTaskFailures.value = count.coerceIn(
            QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
            QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
        )
    }

    override val autoRelaunchOnInputFailure = MutableStateFlow(false)

    override suspend fun setAutoRelaunchOnInputFailure(enabled: Boolean) {
        autoRelaunchOnInputFailure.value = enabled
    }

    override val autoRelaunchMaxAttempts =
        MutableStateFlow(AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS)

    override suspend fun setAutoRelaunchMaxAttempts(count: Int) {
        autoRelaunchMaxAttempts.value = AppRecoveryPolicyConfig.clampMaxAttempts(count)
    }

    override val autoRelaunchOnUnexpectedTaskFailure = MutableStateFlow(false)

    override suspend fun setAutoRelaunchOnUnexpectedTaskFailure(enabled: Boolean) {
        autoRelaunchOnUnexpectedTaskFailure.value = enabled
    }

    override val autoRelaunchResetAttemptsOnRecovery = MutableStateFlow(false)

    override suspend fun setAutoRelaunchResetAttemptsOnRecovery(enabled: Boolean) {
        autoRelaunchResetAttemptsOnRecovery.value = enabled
    }

    override val skipStartAppWhenInWorld = MutableStateFlow(true)

    override suspend fun setSkipStartAppWhenInWorld(enabled: Boolean) {
        skipStartAppWhenInWorld.value = enabled
    }

    override val telemetryEnabled = MutableStateFlow(false)

    override val telemetryPolicyVersion = MutableStateFlow("")

    override val telemetryConfirmedAtMs = MutableStateFlow(0L)

    override suspend fun setTelemetryEnabled(enabled: Boolean) {
        telemetryEnabled.value = enabled
        if (enabled) {
            telemetryPolicyVersion.value = AppSettings.TELEMETRY_POLICY_VERSION
            telemetryConfirmedAtMs.value = System.currentTimeMillis().coerceAtLeast(1L)
        } else {
            telemetryAttachScreenshots.value = false
        }
    }

    override val telemetryAttachScreenshots = MutableStateFlow(false)

    override suspend fun setTelemetryAttachScreenshots(enabled: Boolean) {
        telemetryAttachScreenshots.value = telemetryEnabled.value && enabled
    }

    override val updateChannel = MutableStateFlow(UpdateChannel.STABLE)

    override suspend fun setUpdateChannel(channel: UpdateChannel) {
        updateChannel.value = channel
    }

    override val mirrorchyanCdk = MutableStateFlow("")

    override suspend fun setMirrorchyanCdk(cdk: String) {
        mirrorchyanCdk.value = cdk.trim()
    }

    override val githubToken = MutableStateFlow("")

    override suspend fun setGithubToken(token: String) {
        githubToken.value = AppSettingsManager.sanitizeGithubToken(token)
    }

    override val scheduleAppBlacklist = MutableStateFlow<Set<String>>(emptySet())

    override suspend fun setScheduleAppBlacklisted(packageName: String, blacklisted: Boolean) {
        scheduleAppBlacklist.value =
            if (blacklisted) scheduleAppBlacklist.value + packageName else scheduleAppBlacklist.value - packageName
    }

    override val updateSource = MutableStateFlow(UpdateSource.GITHUB)

    override suspend fun setUpdateSource(source: UpdateSource) {
        updateSource.value = source
    }

    override val pipOnHome = MutableStateFlow(true)

    override suspend fun setPipOnHome(enabled: Boolean) {
        pipOnHome.value = enabled
    }

    override val thermalGuardEnabled = MutableStateFlow(true)

    override suspend fun setThermalGuardEnabled(enabled: Boolean) {
        thermalGuardEnabled.value = enabled
    }

    override val developerModeEnabled = MutableStateFlow(false)

    override suspend fun setDeveloperModeEnabled(enabled: Boolean) {
        developerModeEnabled.value = enabled
    }

    var maxAllowedInferenceThreads: Int = 4

    override val aiInferenceThreads = MutableStateFlow(0)

    override suspend fun setAiInferenceThreads(threads: Int) {
        aiInferenceThreads.value = CpuTopologyProbe.clampConfiguredThreads(threads, maxAllowedInferenceThreads)
    }

    override val aiInferenceEp = MutableStateFlow(InferenceEp.AUTO)

    override suspend fun setAiInferenceEp(ep: InferenceEp) {
        aiInferenceEp.value = ep.toSelectable()
    }

    override val aiCpuAffinity = MutableStateFlow(true)

    override suspend fun setAiCpuAffinity(enabled: Boolean) {
        aiCpuAffinity.value = enabled
    }

    override val aiNcnnFp16 = MutableStateFlow(true)

    override suspend fun setAiNcnnFp16(enabled: Boolean) {
        aiNcnnFp16.value = enabled
    }

    override val experimentalMobileModels = MutableStateFlow(false)

    override suspend fun setExperimentalMobileModels(enabled: Boolean) {
        experimentalMobileModels.value = enabled
    }

    override val aiPrecisionCoastalSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionFishDet = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionReticleCls = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionInlandSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachcombingDet = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachcombingDetCrop = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionChopTileSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionChopViewgenSeg = MutableStateFlow(ModelPrecision.AUTO)

    override suspend fun setAiModelPrecision(modelId: String, precision: ModelPrecision) {
        when (modelId) {
            AiModelIds.COASTAL_SEG -> aiPrecisionCoastalSeg.value = precision
            AiModelIds.FISH_DET -> aiPrecisionFishDet.value = precision
            AiModelIds.RETICLE_CLS -> aiPrecisionReticleCls.value = precision
            AiModelIds.INLAND_SEG -> aiPrecisionInlandSeg.value = precision
            AiModelIds.BEACH_SEG -> aiPrecisionBeachSeg.value = precision
            AiModelIds.BEACHCOMBING_DET -> aiPrecisionBeachcombingDet.value = precision
            AiModelIds.BEACHCOMBING_DET_CROP -> aiPrecisionBeachcombingDetCrop.value = precision
            AiModelIds.CHOP_TILE_SEG -> aiPrecisionChopTileSeg.value = precision
            AiModelIds.CHOP_VIEWGEN_SEG -> aiPrecisionChopViewgenSeg.value = precision
        }
    }

    override val suppressDeviceConfigWarning = MutableStateFlow(false)

    override suspend fun setSuppressDeviceConfigWarning(suppress: Boolean) {
        suppressDeviceConfigWarning.value = suppress
    }

    override val suppressForegroundModeWarning = MutableStateFlow(false)

    override suspend fun setSuppressForegroundModeWarning(suppress: Boolean) {
        suppressForegroundModeWarning.value = suppress
    }

    override val redeemAutoSyncBeforeRun = MutableStateFlow(false)

    override suspend fun setRedeemAutoSyncBeforeRun(enabled: Boolean) {
        redeemAutoSyncBeforeRun.value = enabled
    }

    override val redeemSelectedAccountHash = MutableStateFlow("default")

    override suspend fun setRedeemSelectedAccountHash(accountHash: String) {
        redeemSelectedAccountHash.value =
            com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository.sanitizeAccountHash(accountHash)
    }

    override val preserveRootPrivilege = MutableStateFlow(false)

    override suspend fun setPreserveRootPrivilege(enabled: Boolean) {
        preserveRootPrivilege.value = enabled
    }

    override val virtualDisplayFocusBoost = MutableStateFlow(false)

    override suspend fun setVirtualDisplayFocusBoost(enabled: Boolean) {
        virtualDisplayFocusBoost.value = enabled
    }

    override val previewSmoothnessMode = MutableStateFlow(PreviewSmoothnessMode.OFF)

    override suspend fun setPreviewSmoothnessMode(mode: PreviewSmoothnessMode) {
        previewSmoothnessMode.value = mode
    }

    override val multiAccountStatsEnabled = MutableStateFlow(true)

    override suspend fun setMultiAccountStatsEnabled(enabled: Boolean) {
        multiAccountStatsEnabled.value = enabled
    }

    override val fishDetLutEnabled = MutableStateFlow(false)

    override suspend fun setFishDetLutEnabled(enabled: Boolean) {
        fishDetLutEnabled.value = enabled
    }

    override val fishDetLutMode = MutableStateFlow(FishDetLutConfig.MODE_NIGHT_GAMMA)

    override suspend fun setFishDetLutMode(mode: String) {
        fishDetLutMode.value = FishDetLutConfig.sanitizeMode(mode)
    }

    override val fishDetLutDarkLumaThresholdPct =
        MutableStateFlow(FishDetLutConfig.DEFAULT_DARK_LUMA_THRESHOLD_PCT)

    override suspend fun setFishDetLutDarkLumaThresholdPct(pct: Int) {
        fishDetLutDarkLumaThresholdPct.value = FishDetLutConfig.clampDarkLumaThresholdPct(pct)
    }

    override val fishDetLutGammaMinPct = MutableStateFlow(FishDetLutConfig.DEFAULT_GAMMA_MIN_PCT)

    override suspend fun setFishDetLutGammaMinPct(pct: Int) {
        fishDetLutGammaMinPct.value = FishDetLutConfig.clampGammaMinPct(pct)
    }

    override val fishDetLutWbEnabled = MutableStateFlow(false)

    override suspend fun setFishDetLutWbEnabled(enabled: Boolean) {
        fishDetLutWbEnabled.value = enabled
    }

    override val fishDetLutGainMaxPct = MutableStateFlow(FishDetLutConfig.DEFAULT_GAIN_MAX_PCT)

    override suspend fun setFishDetLutGainMaxPct(pct: Int) {
        fishDetLutGainMaxPct.value = FishDetLutConfig.clampGainMaxPct(pct)
    }

    override val fishDetLutUpdateInterval = MutableStateFlow(FishDetLutConfig.DEFAULT_UPDATE_INTERVAL)

    override suspend fun setFishDetLutUpdateInterval(interval: Int) {
        fishDetLutUpdateInterval.value = FishDetLutConfig.sanitizeUpdateInterval(interval)
    }

    override val experimentalTasksEnabled = MutableStateFlow(false)

    override suspend fun setExperimentalTasksEnabled(enabled: Boolean) {
        experimentalTasksEnabled.value = enabled
    }

    override val shutdownAfterTaskEnabled = MutableStateFlow(false)

    override suspend fun setShutdownAfterTaskEnabled(enabled: Boolean) {
        shutdownAfterTaskEnabled.value = enabled
        if (!enabled) {
            shutdownOnTaskEnd.value = com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF
        }
    }

    override val shutdownOnTaskEnd = MutableStateFlow(com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF)

    override suspend fun setShutdownOnTaskEnd(mode: com.aliothmoon.maafw.domain.ShutdownOnTaskEnd) {
        shutdownOnTaskEnd.value = mode
    }

    override val autoCheckHotfix = MutableStateFlow(false)

    override suspend fun setAutoCheckHotfix(enabled: Boolean) {
        autoCheckHotfix.value = enabled
    }

    override val autoFetchAnnouncements = MutableStateFlow(true)

    override suspend fun setAutoFetchAnnouncements(enabled: Boolean) {
        autoFetchAnnouncements.value = enabled
    }

    override val disableLivePreview = MutableStateFlow(false)

    override suspend fun setDisableLivePreview(disabled: Boolean) {
        disableLivePreview.value = disabled
    }

    override val firstRunWizardCompleted = MutableStateFlow(false)

    override suspend fun setFirstRunWizardCompleted(completed: Boolean) {
        firstRunWizardCompleted.value = completed
    }

    var resetAllDefaultsCalls: Int = 0
        private set

    override suspend fun resetAllDefaults() {
        resetAllDefaultsCalls++
        autoCheckUpdate.value = false
        autoDownloadPolicy.value = AutoDownloadPolicy.OFF
        runMode.value = RunMode.BACKGROUND
        overlayControlMode.value = OverlayControlMode.FLOAT_BALL
        screenSaverEnabled.value = false
        volumeKeyEmergencyStop.value = true
        blackScreensaverAutoEnabled.value = false
        closeAppAfterTask.value = false
        touchPreviewEnabled.value = true
        resolutionPreset.value = ResolutionPresets.builtIn.first()
        virtualDisplayBackend.value = VirtualDisplayBackend.AUTO
        resolutionPolicy.value = DisplayResolutionPolicy.FOLLOW_RESOURCE
        lastVerifiedResolutionPreset.value = null
        runLogVisibility.value = RunLogVisibility()
        debugMode.value = false
        saveOnError.value = true
        themeStyle.value = ThemeStyle.DEFAULT
        customThemeConfig.value = CustomThemeConfig.Default
        uiScale.value = UiScale.AUTO
        wakeUnlockType.value = UnlockCredential.TYPE_SWIPE
        wakeCredential.value = ""
        runDurationLimitEnabled.value = false
        runDurationLimitMinutes.value = RunDurationLimit.DEFAULT_MINUTES
        continueOnTaskFailure.value = false
        maxConsecutiveTaskFailures.value = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES
        autoRelaunchOnInputFailure.value = false
        autoRelaunchMaxAttempts.value = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS
        autoRelaunchOnUnexpectedTaskFailure.value = false
        autoRelaunchResetAttemptsOnRecovery.value = false
        skipStartAppWhenInWorld.value = true
        telemetryEnabled.value = false
        telemetryAttachScreenshots.value = false
        telemetryPolicyVersion.value = ""
        telemetryConfirmedAtMs.value = 0L
        updateChannel.value = UpdateChannel.STABLE
        updateSource.value = UpdateSource.GITHUB
        pipOnHome.value = true
        scheduleAppBlacklist.value = emptySet()
        thermalGuardEnabled.value = true
        developerModeEnabled.value = false
        aiInferenceThreads.value = 0
        aiInferenceEp.value = InferenceEp.AUTO
        aiCpuAffinity.value = true
        aiNcnnFp16.value = true
        experimentalMobileModels.value = false
        aiPrecisionCoastalSeg.value = ModelPrecision.AUTO
        aiPrecisionFishDet.value = ModelPrecision.AUTO
        aiPrecisionReticleCls.value = ModelPrecision.AUTO
        aiPrecisionInlandSeg.value = ModelPrecision.AUTO
        aiPrecisionBeachSeg.value = ModelPrecision.AUTO
        aiPrecisionBeachcombingDet.value = ModelPrecision.AUTO
        aiPrecisionBeachcombingDetCrop.value = ModelPrecision.AUTO
        aiPrecisionChopTileSeg.value = ModelPrecision.AUTO
        aiPrecisionChopViewgenSeg.value = ModelPrecision.AUTO
        suppressDeviceConfigWarning.value = false
        redeemAutoSyncBeforeRun.value = false
        redeemSelectedAccountHash.value = "default"
        preserveRootPrivilege.value = false
        virtualDisplayFocusBoost.value = false
        previewSmoothnessMode.value = PreviewSmoothnessMode.OFF
        multiAccountStatsEnabled.value = true
        fishDetLutEnabled.value = false
        fishDetLutMode.value = FishDetLutConfig.MODE_NIGHT_GAMMA
        fishDetLutDarkLumaThresholdPct.value = FishDetLutConfig.DEFAULT_DARK_LUMA_THRESHOLD_PCT
        fishDetLutGammaMinPct.value = FishDetLutConfig.DEFAULT_GAMMA_MIN_PCT
        fishDetLutWbEnabled.value = false
        fishDetLutGainMaxPct.value = FishDetLutConfig.DEFAULT_GAIN_MAX_PCT
        fishDetLutUpdateInterval.value = FishDetLutConfig.DEFAULT_UPDATE_INTERVAL
        experimentalTasksEnabled.value = false
        shutdownAfterTaskEnabled.value = false
        shutdownOnTaskEnd.value = com.aliothmoon.maafw.domain.ShutdownOnTaskEnd.OFF
        autoCheckHotfix.value = false
        autoFetchAnnouncements.value = true
        disableLivePreview.value = false
        firstRunWizardCompleted.value = false
    }
}
