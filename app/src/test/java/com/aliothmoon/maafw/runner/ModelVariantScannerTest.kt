package com.aliothmoon.maafw.runner

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class ModelVariantScannerTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun writeModel(file: File, sizeBytes: Int = 32) {
        file.parentFile?.mkdirs()
        file.writeBytes(ByteArray(sizeBytes) { idx -> (idx + 1).toByte() })
    }

    @Test
    fun `default single-precision resource pack exposes only fp32 without fake switches`() {
        val piRoot = temp.newFolder("pi_default")
        writeModel(File(piRoot, "resource/model/coastal/coastal_seg.onnx"))
        writeModel(File(piRoot, "resource/model/coastal/reticle_cls.onnx"))
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))

        val scanned = ModelVariantScanner.scanAll(piRoot).associateBy { it.spec.modelId }
        assertEquals(3, scanned.size)
        for (id in listOf(AiModelIds.COASTAL_SEG, AiModelIds.FISH_DET, AiModelIds.RETICLE_CLS)) {
            val item = scanned.getValue(id)
            assertTrue("$id should be installed", item.isInstalled)
            assertFalse("$id must not expose switch with single precision", item.isSwitchable)
            assertEquals(listOf(ModelPrecision.FP32), item.availablePrecisions)
        }
    }

    @Test
    fun `bundled fish_det fp32 and int8 variants in resource dir are both discoverable and switchable`() {
        val piRoot = temp.newFolder("pi_fish_dual")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det_int8.onnx"))

        val fish = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.FISH_DET)!!)
        assertTrue(fish.isInstalled)
        assertTrue(fish.isSwitchable)
        assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), fish.availablePrecisions)
        assertEquals("fish_det.onnx", fish.availableFiles[ModelPrecision.FP32])
        assertEquals("fish_det_int8.onnx", fish.availableFiles[ModelPrecision.INT8])
    }

    @Test
    fun `dropping qdq int8 model into overrides dynamically enables fp32 and int8 with priority rules`() {
        val piRoot = temp.newFolder("pi_overrides")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det_int8_qdq_fast.onnx"))
        writeModel(File(piRoot, "overrides/model/detect/fishing/fish_det_int8_qdq_balanced.onnx"))
        // 0 字节损坏文件必须被过滤，不产生伪变体
        File(piRoot, "overrides/model/detect/fishing/fish_det_fp16.onnx").apply {
            parentFile?.mkdirs()
            writeBytes(ByteArray(0))
        }

        val fishSpec = ModelVariantScanner.specFor(AiModelIds.FISH_DET)!!
        val scanned = ModelVariantScanner.scanModel(piRoot, fishSpec)
        assertTrue(scanned.isSwitchable)
        assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), scanned.availablePrecisions)
        assertEquals("fish_det_int8_qdq_balanced.onnx", scanned.availableFiles[ModelPrecision.INT8])
        assertNull(scanned.availableFiles[ModelPrecision.FP16])

        // 放进更高优先级的 fish_det_int8.onnx 后命中顺序与 C++ 一致
        writeModel(File(piRoot, "overrides/model/detect/fishing/fish_det_int8.onnx"))
        val rescanned = ModelVariantScanner.scanModel(piRoot, fishSpec)
        assertEquals("fish_det_int8.onnx", rescanned.availableFiles[ModelPrecision.INT8])
    }

    @Test
    fun `deleting override variant or switching pack automatically falls back to fp32 non-destructively`() {
        val piRoot = temp.newFolder("pi_fallback")
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        val overrideInt8 = File(piRoot, "overrides/model/detect/fishing/fish_det_int8_qdq_balanced.onnx")
        writeModel(overrideInt8)

        val storedPrefs = mapOf(AiModelIds.FISH_DET to ModelPrecision.INT8)
        val envWithInt8 = ModelVariantScanner.resolveEffectiveEnvMap(piRoot, storedPrefs)
        assertEquals("int8", envWithInt8[AiModelIds.FISH_DET])

        // 删除 overrides 中的 INT8 变体（模拟换包或清理 overrides）
        assertTrue(overrideInt8.delete())

        val fishScanned = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.FISH_DET)!!)
        assertFalse(fishScanned.isSwitchable)
        assertEquals(
            ModelPrecision.FP32,
            ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.INT8, fishScanned.availablePrecisions),
        )
        assertTrue(ModelVariantScanner.didFallback(ModelPrecision.INT8, fishScanned.availablePrecisions))

        val envAfterDelete = ModelVariantScanner.resolveEffectiveEnvMap(piRoot, storedPrefs)
        assertEquals("fp32", envAfterDelete[AiModelIds.FISH_DET])

        // 无模型包（-NoModels）下返回 null 且不注入悬空偏好
        val emptyRoot = temp.newFolder("pi_no_models")
        assertNull(ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.INT8, emptyList()))
        assertFalse(ModelVariantScanner.didFallback(ModelPrecision.INT8, emptyList()))
        assertTrue(ModelVariantScanner.resolveEffectiveEnvMap(emptyRoot, storedPrefs).isEmpty())
    }
}
