package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.runner.LogSeverityFilter
import com.aliothmoon.maafw.runner.RunLogVisibility

import com.aliothmoon.maafw.domain.OverlayControlMode
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UnlockCredential
import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.DisplayResolutionPolicy
import com.aliothmoon.maafw.runner.FishDetLutConfig
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.runner.ResolutionPreset
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.runner.RunDurationLimit
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.UiScale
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

    override val autoDownloadUpdate = MutableStateFlow(false)

    override suspend fun setAutoDownloadUpdate(enabled: Boolean) {
        autoDownloadUpdate.value = enabled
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
        wakeCredential.value = credential.filter(Char::isDigit)
    }

    override val runDurationLimitEnabled = MutableStateFlow(false)

    override suspend fun setRunDurationLimitEnabled(enabled: Boolean) {
        runDurationLimitEnabled.value = enabled
    }

    override val runDurationLimitMinutes = MutableStateFlow(RunDurationLimit.DEFAULT_MINUTES)

    override suspend fun setRunDurationLimitMinutes(minutes: Int) {
        runDurationLimitMinutes.value = RunDurationLimit.normalize(minutes)
    }

    override val telemetryEnabled = MutableStateFlow(false)

    override suspend fun setTelemetryEnabled(enabled: Boolean) {
        telemetryEnabled.value = enabled
        if (!enabled) {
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

    override val aiPrecisionCoastalSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionFishDet = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionReticleCls = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionInlandSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachSeg = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachcombingDet = MutableStateFlow(ModelPrecision.AUTO)
    override val aiPrecisionBeachcombingDetCrop = MutableStateFlow(ModelPrecision.AUTO)

    override suspend fun setAiModelPrecision(modelId: String, precision: ModelPrecision) {
        when (modelId) {
            AiModelIds.COASTAL_SEG -> aiPrecisionCoastalSeg.value = precision
            AiModelIds.FISH_DET -> aiPrecisionFishDet.value = precision
            AiModelIds.RETICLE_CLS -> aiPrecisionReticleCls.value = precision
            AiModelIds.INLAND_SEG -> aiPrecisionInlandSeg.value = precision
            AiModelIds.BEACH_SEG -> aiPrecisionBeachSeg.value = precision
            AiModelIds.BEACHCOMBING_DET -> aiPrecisionBeachcombingDet.value = precision
            AiModelIds.BEACHCOMBING_DET_CROP -> aiPrecisionBeachcombingDetCrop.value = precision
        }
    }

    override val suppressDeviceConfigWarning = MutableStateFlow(false)

    override suspend fun setSuppressDeviceConfigWarning(suppress: Boolean) {
        suppressDeviceConfigWarning.value = suppress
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

    override val autoCheckHotfix = MutableStateFlow(false)

    override suspend fun setAutoCheckHotfix(enabled: Boolean) {
        autoCheckHotfix.value = enabled
    }

    override val mirrorchyanHotfixRid = MutableStateFlow("")

    override suspend fun setMirrorchyanHotfixRid(rid: String) {
        mirrorchyanHotfixRid.value = rid.trim()
    }
}
