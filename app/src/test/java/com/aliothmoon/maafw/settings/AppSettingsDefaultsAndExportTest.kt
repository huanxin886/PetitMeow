package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.ModelPrecision
import com.aliothmoon.maafw.security.CredentialCipher
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AppSettingsDefaultsAndExportTest {

    @Test
    fun `inference settings default to auto threads and auto per-model precision`() {
        val defaults = AppSettings()
        assertEquals("0", defaults.aiInferenceThreads)
        assertEquals("auto", defaults.aiInferenceEp)
        assertEquals("auto", defaults.aiPrecisionCoastalSeg)
        assertEquals("auto", defaults.aiPrecisionFishDet)
        assertEquals("auto", defaults.aiPrecisionReticleCls)
        assertEquals("auto", defaults.aiPrecisionInlandSeg)
        assertEquals("auto", defaults.aiPrecisionBeachSeg)
        assertEquals("auto", defaults.aiPrecisionBeachcombingDet)
        assertEquals("auto", defaults.aiPrecisionBeachcombingDetCrop)
        assertEquals("auto", defaults.aiPrecisionChopTileSeg)
        assertEquals("auto", defaults.aiPrecisionChopViewgenSeg)
        assertEquals("false", defaults.suppressDeviceConfigWarning)
        assertEquals("false", defaults.suppressForegroundModeWarning)
        assertEquals("false", defaults.redeemAutoSyncBeforeRun)
        assertEquals("default", defaults.redeemSelectedAccountHash)
        assertEquals("false", defaults.fishDetLutEnabled)
        assertEquals("night_gamma", defaults.fishDetLutMode)
        assertEquals("28", defaults.fishDetLutDarkLumaThresholdPct)
        assertEquals("78", defaults.fishDetLutGammaMinPct)
        assertEquals("false", defaults.fishDetLutWbEnabled)
        assertEquals("135", defaults.fishDetLutGainMaxPct)
        assertEquals("45", defaults.fishDetLutUpdateInterval)
        assertEquals("false", defaults.experimentalTasksEnabled)
        assertEquals("false", defaults.shutdownAfterTaskEnabled)
        assertEquals("OFF", defaults.shutdownOnTaskEnd)
        assertEquals("true", defaults.volumeKeyEmergencyStop)
        assertEquals("false", defaults.blackScreensaverAutoEnabled)
        assertEquals("true", defaults.autoFetchAnnouncements)
        assertEquals("false", defaults.disableLivePreview)
        assertEquals("false", defaults.autoRelaunchOnInputFailure)
        assertEquals("1", defaults.autoRelaunchMaxAttempts)
        assertEquals("false", defaults.autoRelaunchOnUnexpectedTaskFailure)
        assertEquals("false", defaults.autoRelaunchResetAttemptsOnRecovery)
        assertEquals("true", defaults.skipStartAppWhenInWorld)
        assertEquals("", defaults.githubToken)
        assertFalse(defaults.firstRunWizardCompleted)
    }

    @Test
    fun `portable settings export strictly excludes hardware aiInferenceThreads and model precisions`() {
        val portableKeys = AppSettingsManager.portableSettingKeyNames()
        assertTrue("Portable export whitelist should remain populated", portableKeys.isNotEmpty())
        assertFalse(
            "aiInferenceThreads is hardware-specific and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.aiInferenceThreads.name in portableKeys,
        )
        assertFalse(
            "aiInferenceEp is hardware-specific and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.aiInferenceEp.name in portableKeys,
        )
        assertFalse(AppSettingsSchema.aiPrecisionCoastalSeg.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionFishDet.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionReticleCls.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionInlandSeg.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionBeachSeg.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionBeachcombingDet.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionBeachcombingDetCrop.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionChopTileSeg.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionChopViewgenSeg.name in portableKeys)
        assertFalse(
            "suppressDeviceConfigWarning is device-specific and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.suppressDeviceConfigWarning.name in portableKeys,
        )
        assertFalse(
            "suppressForegroundModeWarning is a local prompt preference and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.suppressForegroundModeWarning.name in portableKeys,
        )
        assertFalse(
            "redeemAutoSyncBeforeRun is a privacy/network toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.redeemAutoSyncBeforeRun.name in portableKeys,
        )
        assertFalse(
            "redeemSelectedAccountHash is an account-isolation key and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.redeemSelectedAccountHash.name in portableKeys,
        )
        assertFalse(AppSettingsSchema.fishDetLutEnabled.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutMode.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutDarkLumaThresholdPct.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutGammaMinPct.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutWbEnabled.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutGainMaxPct.name in portableKeys)
        assertFalse(AppSettingsSchema.fishDetLutUpdateInterval.name in portableKeys)
        assertFalse(
            "experimentalTasksEnabled is a local safety guardrail toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.experimentalTasksEnabled.name in portableKeys,
        )
        assertFalse(
            "shutdownAfterTaskEnabled is a local device power toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.shutdownAfterTaskEnabled.name in portableKeys,
        )
        assertFalse(
            "shutdownOnTaskEnd is a local device power mode and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.shutdownOnTaskEnd.name in portableKeys,
        )
        assertFalse(
            "autoFetchAnnouncements is a local network/privacy preference and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoFetchAnnouncements.name in portableKeys,
        )
        assertFalse(
            "disableLivePreview is an experimental local performance toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.disableLivePreview.name in portableKeys,
        )
        assertFalse(
            "autoRelaunchOnInputFailure is a local recovery policy toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoRelaunchOnInputFailure.name in portableKeys,
        )
        assertFalse(
            "autoRelaunchMaxAttempts is a local recovery budget and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoRelaunchMaxAttempts.name in portableKeys,
        )
        assertFalse(
            "autoRelaunchOnUnexpectedTaskFailure is a local recovery policy toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoRelaunchOnUnexpectedTaskFailure.name in portableKeys,
        )
        assertFalse(
            "autoRelaunchResetAttemptsOnRecovery is a local recovery policy toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoRelaunchResetAttemptsOnRecovery.name in portableKeys,
        )
        assertFalse(
            "skipStartAppWhenInWorld is a local startup policy toggle and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.skipStartAppWhenInWorld.name in portableKeys,
        )
        assertFalse(
            "githubToken is a local secret credential and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.githubToken.name in portableKeys,
        )
        assertFalse(
            "firstRunWizardCompleted is local onboarding state and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.firstRunWizardCompleted.name in portableKeys,
        )
        assertTrue(
            "themeStyle must remain in PORTABLE_SETTINGS for cross-device backup",
            AppSettingsSchema.themeStyle.name in portableKeys,
        )
        assertTrue(
            "volumeKeyEmergencyStop must be portable across devices",
            AppSettingsSchema.volumeKeyEmergencyStop.name in portableKeys,
        )
        assertTrue(
            "blackScreensaverAutoEnabled must be portable across devices",
            AppSettingsSchema.blackScreensaverAutoEnabled.name in portableKeys,
        )
    }

    @Test
    fun `portable import sanitization normalizes valid styles and resets retired style values to DEFAULT`() {
        assertEquals(
            "DEFAULT",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.themeStyle, "DEFAULT"),
        )
        assertEquals(
            "ARC",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.themeStyle, "ARC"),
        )
        assertEquals(
            "ARC",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.themeStyle, "  ARC  "),
        )
        assertEquals(
            "DEFAULT",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.themeStyle, "RETIRED_OLD_STYLE"),
        )
        assertEquals(
            "DEFAULT",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.themeStyle, ""),
        )
        // Non-themeStyle keys pass through unchanged
        assertEquals(
            "95",
            AppSettingsManager.sanitizePortableImportValue(AppSettingsSchema.uiScale, "95"),
        )
    }

    @Test
    fun `stored threads parsing and fake gateway setter enforce cap clamping`() = runTest {
        assertEquals(0, CpuTopologyProbe.parseStoredThreads("", maxAllowed = 2))
        assertEquals(0, CpuTopologyProbe.parseStoredThreads("0", maxAllowed = 2))
        assertEquals(0, CpuTopologyProbe.parseStoredThreads("bad", maxAllowed = 2))
        assertEquals(2, CpuTopologyProbe.parseStoredThreads("16", maxAllowed = 2))
        assertEquals(1, CpuTopologyProbe.parseStoredThreads("1", maxAllowed = 2))

        val gateway = FakeAppSettingsGateway().apply { maxAllowedInferenceThreads = 2 }
        gateway.setAiInferenceThreads(8)
        assertEquals(2, gateway.aiInferenceThreads.value)
        gateway.setAiInferenceThreads(0)
        assertEquals(0, gateway.aiInferenceThreads.value)

        gateway.setAiModelPrecision(AiModelIds.FISH_DET, ModelPrecision.INT8)
        gateway.setAiModelPrecision(AiModelIds.COASTAL_SEG, ModelPrecision.FP16)
        gateway.setAiModelPrecision(AiModelIds.INLAND_SEG, ModelPrecision.INT8)
        gateway.setAiModelPrecision(AiModelIds.BEACH_SEG, ModelPrecision.FP32)
        gateway.setAiModelPrecision(AiModelIds.BEACHCOMBING_DET, ModelPrecision.INT8)
        gateway.setAiModelPrecision(AiModelIds.BEACHCOMBING_DET_CROP, ModelPrecision.INT8)
        gateway.setAiModelPrecision(AiModelIds.CHOP_TILE_SEG, ModelPrecision.INT8)
        gateway.setAiModelPrecision(AiModelIds.CHOP_VIEWGEN_SEG, ModelPrecision.FP32)
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionFishDet.value)
        assertEquals(ModelPrecision.FP16, gateway.aiPrecisionCoastalSeg.value)
        assertEquals(ModelPrecision.AUTO, gateway.aiPrecisionReticleCls.value)
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionInlandSeg.value)
        assertEquals(ModelPrecision.FP32, gateway.aiPrecisionBeachSeg.value)
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionBeachcombingDet.value)
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionBeachcombingDetCrop.value)
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionChopTileSeg.value)
        assertEquals(ModelPrecision.FP32, gateway.aiPrecisionChopViewgenSeg.value)

        val snapshot = gateway.aiModelPrecisionsSnapshot()
        assertEquals(9, snapshot.size)
        assertEquals(ModelPrecision.INT8, snapshot[AiModelIds.INLAND_SEG])
        assertEquals(ModelPrecision.FP32, snapshot[AiModelIds.BEACH_SEG])
        assertEquals(ModelPrecision.INT8, snapshot[AiModelIds.BEACHCOMBING_DET])
        assertEquals(ModelPrecision.INT8, snapshot[AiModelIds.BEACHCOMBING_DET_CROP])
        assertEquals(ModelPrecision.INT8, snapshot[AiModelIds.CHOP_TILE_SEG])
        assertEquals(ModelPrecision.FP32, snapshot[AiModelIds.CHOP_VIEWGEN_SEG])

        assertFalse(gateway.suppressDeviceConfigWarning.value)
        gateway.setSuppressDeviceConfigWarning(true)
        assertTrue(gateway.suppressDeviceConfigWarning.value)
        gateway.setSuppressDeviceConfigWarning(false)
        assertFalse(gateway.suppressDeviceConfigWarning.value)

        assertFalse(gateway.redeemAutoSyncBeforeRun.value)
        gateway.setRedeemAutoSyncBeforeRun(true)
        assertTrue(gateway.redeemAutoSyncBeforeRun.value)
        gateway.setRedeemAutoSyncBeforeRun(false)
        assertFalse(gateway.redeemAutoSyncBeforeRun.value)

        assertEquals("default", gateway.redeemSelectedAccountHash.value)
        gateway.setRedeemSelectedAccountHash("987654321")
        assertEquals("default", gateway.redeemSelectedAccountHash.value)
        gateway.setRedeemSelectedAccountHash("acct_0123456789abcdef")
        assertEquals("acct_0123456789abcdef", gateway.redeemSelectedAccountHash.value)

        assertFalse(gateway.experimentalTasksEnabled.value)
        gateway.setExperimentalTasksEnabled(true)
        assertTrue(gateway.experimentalTasksEnabled.value)
        gateway.setExperimentalTasksEnabled(false)
        assertFalse(gateway.experimentalTasksEnabled.value)

        assertTrue(gateway.volumeKeyEmergencyStop.value)
        gateway.setVolumeKeyEmergencyStop(false)
        assertFalse(gateway.volumeKeyEmergencyStop.value)
        gateway.setVolumeKeyEmergencyStop(true)
        assertTrue(gateway.volumeKeyEmergencyStop.value)

        assertFalse(gateway.blackScreensaverAutoEnabled.value)
        gateway.setBlackScreensaverAutoEnabled(true)
        assertTrue(gateway.blackScreensaverAutoEnabled.value)
        assertTrue(gateway.autoFetchAnnouncements.value)
        gateway.setAutoFetchAnnouncements(false)
        assertFalse(gateway.autoFetchAnnouncements.value)
        assertFalse(gateway.autoRelaunchOnInputFailure.value)
        assertEquals(1, gateway.autoRelaunchMaxAttempts.value)
        assertFalse(gateway.autoRelaunchOnUnexpectedTaskFailure.value)
        assertFalse(gateway.autoRelaunchResetAttemptsOnRecovery.value)
        assertTrue(gateway.skipStartAppWhenInWorld.value)
        gateway.setAutoRelaunchOnInputFailure(true)
        gateway.setAutoRelaunchMaxAttempts(99)
        gateway.setAutoRelaunchOnUnexpectedTaskFailure(true)
        gateway.setAutoRelaunchResetAttemptsOnRecovery(true)
        gateway.setSkipStartAppWhenInWorld(false)
        assertTrue(gateway.autoRelaunchOnInputFailure.value)
        assertEquals(5, gateway.autoRelaunchMaxAttempts.value)
        assertTrue(gateway.autoRelaunchOnUnexpectedTaskFailure.value)
        assertTrue(gateway.autoRelaunchResetAttemptsOnRecovery.value)
        gateway.setAutoRelaunchMaxAttempts(0)
        assertEquals(1, gateway.autoRelaunchMaxAttempts.value)
        assertFalse(gateway.skipStartAppWhenInWorld.value)
        gateway.resetAllDefaults()
        assertEquals(InferenceEp.AUTO, gateway.aiInferenceEp.value)
        assertTrue(gateway.volumeKeyEmergencyStop.value)
        assertFalse(gateway.blackScreensaverAutoEnabled.value)
        assertTrue(gateway.autoFetchAnnouncements.value)
        assertFalse(gateway.autoRelaunchOnInputFailure.value)
        assertEquals(1, gateway.autoRelaunchMaxAttempts.value)
        assertFalse(gateway.autoRelaunchOnUnexpectedTaskFailure.value)
        assertFalse(gateway.autoRelaunchResetAttemptsOnRecovery.value)
        assertTrue(gateway.skipStartAppWhenInWorld.value)
        assertFalse(gateway.firstRunWizardCompleted.value)
        gateway.setFirstRunWizardCompleted(true)
        assertTrue(gateway.firstRunWizardCompleted.value)
        gateway.resetAllDefaults()
        assertFalse(gateway.firstRunWizardCompleted.value)
    }

    @Test
    fun `aiInferenceEp defaults to auto, exposes AUTO NCNN CPU, and self-heals retired values`() {
        assertEquals("auto", AppSettings().aiInferenceEp)
        assertTrue(AppSettings().aiCpuAffinity)
        assertTrue(AppSettings().aiNcnnFp16)
        assertEquals("AUTO", AppSettings().virtualDisplayBackend)
        assertEquals(listOf(InferenceEp.AUTO, InferenceEp.NCNN, InferenceEp.CPU), InferenceEp.SELECTABLE_OPTIONS)
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(null))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(""))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("auto"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("xnnpack"))
        assertEquals(InferenceEp.NCNN, InferenceEp.fromWire("ncnn"))
        assertEquals(InferenceEp.CPU, InferenceEp.fromWire("cpu"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("nnapi"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(" NNAPI "))

        // 自愈写回：有效规范值（auto/ncnn/cpu）或空串无需写回，历史下线值（nnapi/xnnpack）或非规范大小写自动规整
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget(""))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("auto"))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("ncnn"))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("cpu"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("AUTO"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("xnnpack"))
        assertEquals("ncnn", AppSettingsManager.inferenceEpSelfHealTarget("NCNN"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("nnapi"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget(" NNAPI "))
        assertEquals("cpu", AppSettingsManager.inferenceEpSelfHealTarget("CPU"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("cuda"))
    }

    @Test
    fun `githubToken sanitizes clipboard newlines, encrypts via CredentialCipher, and migrates legacy plaintext`() {
        val cipher = CredentialCipher.inMemoryForTest()
        val raw = "  github_pat_11TEST\r\n_token999  "
        val clean = AppSettingsManager.sanitizeGithubToken(raw)
        assertEquals("github_pat_11TEST_token999", clean)

        val encrypted = AppSettingsManager.encryptGithubToken(raw, cipher)
        assertTrue("Ciphertext must carry enc:v1: prefix", encrypted.startsWith(CredentialCipher.PREFIX_V1))
        assertFalse("Ciphertext must not contain plaintext token", encrypted.contains(clean))

        val decrypted = AppSettingsManager.decryptGithubToken(encrypted, cipher)
        assertEquals(clean, decrypted.plaintext)
        assertFalse(decrypted.migratedFromLegacyPlaintext)

        val legacy = AppSettingsManager.decryptGithubToken(clean, cipher)
        assertEquals(clean, legacy.plaintext)
        assertTrue(legacy.migratedFromLegacyPlaintext)

        assertEquals("", AppSettingsManager.encryptGithubToken("   \n ", cipher))
    }
}
