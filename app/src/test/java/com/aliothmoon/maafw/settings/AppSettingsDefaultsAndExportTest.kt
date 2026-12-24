package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.ModelPrecision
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
        assertFalse(defaults.aiInferenceEpAutoRestoredV043)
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
        assertEquals("true", defaults.volumeKeyEmergencyStop)
        assertEquals("false", defaults.blackScreensaverAutoEnabled)
        assertEquals("true", defaults.autoFetchAnnouncements)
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
        assertFalse(
            "aiInferenceEpAutoRestoredV043 is a local migration flag and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.aiInferenceEpAutoRestoredV043.name in portableKeys,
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
            "autoFetchAnnouncements is a local network/privacy preference and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.autoFetchAnnouncements.name in portableKeys,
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
        gateway.resetAllDefaults()
        assertEquals(InferenceEp.AUTO, gateway.aiInferenceEp.value)
        assertTrue(gateway.volumeKeyEmergencyStop.value)
        assertFalse(gateway.blackScreensaverAutoEnabled.value)
        assertTrue(gateway.autoFetchAnnouncements.value)
    }

    @Test
    fun `aiInferenceEp defaults to auto, exposes AUTO CPU NNAPI, self-heals retired values, and runs one-shot v042 CPU to AUTO restore`() {
        assertEquals("auto", AppSettings().aiInferenceEp)
        assertFalse(AppSettings().aiInferenceEpAutoRestoredV043)
        assertEquals(listOf(InferenceEp.AUTO, InferenceEp.CPU, InferenceEp.NNAPI), InferenceEp.SELECTABLE_OPTIONS)
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(null))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire(""))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("auto"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("xnnpack"))
        assertEquals(InferenceEp.AUTO, InferenceEp.fromWire("ncnn"))
        assertEquals(InferenceEp.CPU, InferenceEp.fromWire("cpu"))
        assertEquals(InferenceEp.NNAPI, InferenceEp.fromWire("nnapi"))
        assertEquals(InferenceEp.NNAPI, InferenceEp.fromWire(" NNAPI "))

        // 自愈写回：有效规范值（auto/cpu/nnapi）或空串无需写回，历史下线值或非规范大小写自动规整
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget(""))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("auto"))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("cpu"))
        assertNull(AppSettingsManager.inferenceEpSelfHealTarget("nnapi"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("AUTO"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("xnnpack"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("ncnn"))
        assertEquals("cpu", AppSettingsManager.inferenceEpSelfHealTarget("CPU"))
        assertEquals("auto", AppSettingsManager.inferenceEpSelfHealTarget("cuda"))
        assertEquals("nnapi", AppSettingsManager.inferenceEpSelfHealTarget(" NNAPI "))

        // 一次性 0.4.2 CPU -> AUTO 自动恢复矩阵
        val migratedFromV042Cpu = AppSettingsManager.resolveStoredInferenceEp(
            stored = "cpu",
            autoRestoredV043 = false,
        )
        assertEquals(InferenceEp.AUTO, migratedFromV042Cpu.effectiveEp)
        assertEquals("auto", migratedFromV042Cpu.writeBackEp)
        assertTrue(migratedFromV042Cpu.markAutoRestoredV043)

        // 标记置 true 后永久尊重用户主动选定的 CPU，不写回不覆盖
        val keptManualCpu = AppSettingsManager.resolveStoredInferenceEp(
            stored = "cpu",
            autoRestoredV043 = true,
        )
        assertEquals(InferenceEp.CPU, keptManualCpu.effectiveEp)
        assertNull(keptManualCpu.writeBackEp)
        assertFalse(keptManualCpu.markAutoRestoredV043)
        assertFalse(keptManualCpu.needsPersist)

        // 历史 xnnpack / ncnn 无论标记真假均自愈为 AUTO
        val healedXnnpack = AppSettingsManager.resolveStoredInferenceEp(
            stored = "xnnpack",
            autoRestoredV043 = false,
        )
        assertEquals(InferenceEp.AUTO, healedXnnpack.effectiveEp)
        assertEquals("auto", healedXnnpack.writeBackEp)
        assertTrue(healedXnnpack.markAutoRestoredV043)

        val healedNcnn = AppSettingsManager.resolveStoredInferenceEp(
            stored = "ncnn",
            autoRestoredV043 = true,
        )
        assertEquals(InferenceEp.AUTO, healedNcnn.effectiveEp)
        assertEquals("auto", healedNcnn.writeBackEp)
        assertFalse(healedNcnn.markAutoRestoredV043)

        // 原有 nnapi / auto / 空值首次加载保持生效档位不变，并顺手置位迁移完成标记
        val keptNnapiFirstLoad = AppSettingsManager.resolveStoredInferenceEp(
            stored = "nnapi",
            autoRestoredV043 = false,
        )
        assertEquals(InferenceEp.NNAPI, keptNnapiFirstLoad.effectiveEp)
        assertNull(keptNnapiFirstLoad.writeBackEp)
        assertTrue(keptNnapiFirstLoad.markAutoRestoredV043)
    }
}
