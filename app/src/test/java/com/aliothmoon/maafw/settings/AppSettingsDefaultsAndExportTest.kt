package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.runner.AiModelIds
import com.aliothmoon.maafw.runner.CpuTopologyProbe
import com.aliothmoon.maafw.runner.ModelPrecision
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AppSettingsDefaultsAndExportTest {

    @Test
    fun `inference settings default to auto threads and auto per-model precision`() {
        val defaults = AppSettings()
        assertEquals("0", defaults.aiInferenceThreads)
        assertEquals("auto", defaults.aiPrecisionCoastalSeg)
        assertEquals("auto", defaults.aiPrecisionFishDet)
        assertEquals("auto", defaults.aiPrecisionReticleCls)
        assertEquals("false", defaults.suppressDeviceConfigWarning)
    }

    @Test
    fun `portable settings export strictly excludes hardware aiInferenceThreads and model precisions`() {
        val portableKeys = AppSettingsManager.portableSettingKeyNames()
        assertTrue("Portable export whitelist should remain populated", portableKeys.isNotEmpty())
        assertFalse(
            "aiInferenceThreads is hardware-specific and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.aiInferenceThreads.name in portableKeys,
        )
        assertFalse(AppSettingsSchema.aiPrecisionCoastalSeg.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionFishDet.name in portableKeys)
        assertFalse(AppSettingsSchema.aiPrecisionReticleCls.name in portableKeys)
        assertFalse(
            "suppressDeviceConfigWarning is device-specific and must NEVER be exported in PORTABLE_SETTINGS",
            AppSettingsSchema.suppressDeviceConfigWarning.name in portableKeys,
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
        assertEquals(ModelPrecision.INT8, gateway.aiPrecisionFishDet.value)
        assertEquals(ModelPrecision.FP16, gateway.aiPrecisionCoastalSeg.value)
        assertEquals(ModelPrecision.AUTO, gateway.aiPrecisionReticleCls.value)

        assertFalse(gateway.suppressDeviceConfigWarning.value)
        gateway.setSuppressDeviceConfigWarning(true)
        assertTrue(gateway.suppressDeviceConfigWarning.value)
        gateway.setSuppressDeviceConfigWarning(false)
        assertFalse(gateway.suppressDeviceConfigWarning.value)
    }
}
