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
        writeModel(File(piRoot, "resource/model/detect/fishing/fish_det.onnx"))
        writeModel(File(piRoot, "resource/model/inland/inland_seg.onnx"))
        writeModel(File(piRoot, "resource/model/coastal/beach_seg.onnx"))
        writeModel(File(piRoot, "resource/model/detect/beachcombing/beachcombing_det.onnx"))
        writeModel(File(piRoot, "resource/model/detect/beachcombing/beachcombing_det_crop.onnx"))
        writeModel(File(piRoot, "resource/model/tree/chop_tile_seg.onnx"))
        writeModel(File(piRoot, "resource/model/tree/chop_viewgen_seg.onnx"))

        val scanned = ModelVariantScanner.scanAll(piRoot).associateBy { it.spec.modelId }
        assertEquals(11, scanned.size)
        for (id in listOf(
            AiModelIds.COASTAL_SEG,
            AiModelIds.FISH_DET,
            AiModelIds.INLAND_SEG,
            AiModelIds.BEACH_SEG,
            AiModelIds.BEACHCOMBING_DET,
            AiModelIds.BEACHCOMBING_DET_CROP,
            AiModelIds.CHOP_TILE_SEG,
            AiModelIds.CHOP_VIEWGEN_SEG,
        )) {
            val item = scanned.getValue(id)
            assertTrue("$id should be installed", item.isInstalled)
            assertFalse("$id must not expose switch with single precision", item.isSwitchable)
            assertEquals(listOf(ModelPrecision.FP32), item.availablePrecisions)
        }
        val reticle = scanned.getValue(AiModelIds.RETICLE_CLS)
        assertTrue("reticle_cls must be built-in pure C++", reticle.spec.builtInNative)
        assertFalse("reticle_cls is not marked as globally resident", reticle.spec.resident)
        assertTrue("reticle_cls must stay installed with zero on-disk onnx files", reticle.isInstalled)
        assertFalse("reticle_cls must not expose precision switch", reticle.isSwitchable)
        assertTrue(reticle.availablePrecisions.isEmpty())

        val hudIcon = scanned.getValue(AiModelIds.HUD_ICON_TINY)
        assertTrue("hud_icon_tiny must be built-in pure C++", hudIcon.spec.builtInNative)
        assertTrue("hud_icon_tiny must be marked resident", hudIcon.spec.resident)
        assertTrue("hud_icon_tiny must stay installed with zero on-disk onnx files", hudIcon.isInstalled)
        assertFalse("hud_icon_tiny must not expose precision switch", hudIcon.isSwitchable)
        assertTrue(hudIcon.availablePrecisions.isEmpty())

        val backpack = scanned.getValue(AiModelIds.BACKPACK_ITEM)
        assertTrue(backpack.spec.mobileExpOnly)
        assertFalse("backpack_item without mobile_exp assets must be absent", backpack.isInstalled)
        assertFalse(backpack.isSwitchable)
    }

    @Test
    fun `bundled all 8 disk models with fp32 and int8 variants are discoverable and switchable while reticle_cls stays built-in`() {
        val piRoot = temp.newFolder("pi_all_8_dual")
        val pairs = listOf(
            "resource/model/coastal/coastal_seg",
            "resource/model/detect/fishing/fish_det",
            "resource/model/inland/inland_seg_v7",
            "resource/model/coastal/beach_seg",
            "resource/model/detect/beachcombing/beachcombing_det",
            "resource/model/detect/beachcombing/beachcombing_det_crop",
            "resource/model/tree/chop_tile_seg",
            "resource/model/tree/chop_viewgen_seg",
        )
        for (base in pairs) {
            writeModel(File(piRoot, "$base.onnx"))
            writeModel(File(piRoot, "${base}_int8.onnx"))
        }

        val scanned = ModelVariantScanner.scanAll(piRoot)
        assertEquals(11, scanned.size)
        val classic = scanned.filter { !it.spec.mobileExpOnly && !it.spec.builtInNative }
        assertEquals(8, classic.size)
        for (item in classic) {
            assertTrue("${item.spec.modelId} should be installed", item.isInstalled)
            assertTrue("${item.spec.modelId} should be switchable", item.isSwitchable)
            assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), item.availablePrecisions)
            assertEquals("${item.spec.stem}.onnx", item.availableFiles[ModelPrecision.FP32])
            assertEquals("${item.spec.stem}_int8.onnx", item.availableFiles[ModelPrecision.INT8])
        }
        val reticle = scanned.first { it.spec.modelId == AiModelIds.RETICLE_CLS }
        assertTrue(reticle.spec.builtInNative)
        assertTrue(reticle.isInstalled)
        assertFalse(reticle.isSwitchable)
        val hudIcon = scanned.first { it.spec.modelId == AiModelIds.HUD_ICON_TINY }
        assertTrue(hudIcon.spec.builtInNative)
        assertTrue(hudIcon.spec.resident)
        assertTrue(hudIcon.isInstalled)
        assertFalse(hudIcon.isSwitchable)

        // 同时验证兼容旧 beachcombing 目录扫描
        val legacyRoot = temp.newFolder("pi_legacy_beachcombing")
        writeModel(File(legacyRoot, "overrides/model/beachcombing/beach_seg.onnx"))
        writeModel(File(legacyRoot, "overrides/model/beachcombing/beach_seg_int8.onnx"))
        writeModel(File(legacyRoot, "overrides/model/beachcombing/beachcombing_det.onnx"))
        writeModel(File(legacyRoot, "overrides/model/beachcombing/beachcombing_det_crop_int8.onnx"))
        val beachSeg = ModelVariantScanner.scanModel(legacyRoot, ModelVariantScanner.specFor(AiModelIds.BEACH_SEG)!!)
        assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), beachSeg.availablePrecisions)
        val beachDet =
            ModelVariantScanner.scanModel(legacyRoot, ModelVariantScanner.specFor(AiModelIds.BEACHCOMBING_DET)!!)
        assertEquals(listOf(ModelPrecision.FP32), beachDet.availablePrecisions)
        val beachCrop =
            ModelVariantScanner.scanModel(legacyRoot, ModelVariantScanner.specFor(AiModelIds.BEACHCOMBING_DET_CROP)!!)
        assertEquals(listOf(ModelPrecision.INT8), beachCrop.availablePrecisions)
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

    @Test
    fun `repository bundled resource pack discovers all 11 models including mobile_exp, backpack_item, and resident hud_icon_tiny`() {
        val repoResourceDir = listOf(File("../resource"), File("resource"))
            .firstOrNull { File(it, "resource/model").isDirectory }
            ?: return
        val scanned = ModelVariantScanner.scanAll(repoResourceDir)
        assertEquals(11, scanned.size)
        val byId = scanned.associateBy { it.spec.modelId }
        for (item in scanned.filter { !it.spec.mobileExpOnly && !it.spec.builtInNative }) {
            assertTrue("${item.spec.modelId} should be installed in repo resource", item.isInstalled)
            assertTrue("${item.spec.modelId} should be switchable in repo resource", item.isSwitchable)
            assertEquals(
                "${item.spec.modelId} available precisions",
                listOf(ModelPrecision.FP32, ModelPrecision.INT8),
                item.availablePrecisions,
            )
        }
        val reticle = byId.getValue(AiModelIds.RETICLE_CLS)
        assertTrue(reticle.spec.builtInNative)
        assertTrue(reticle.isInstalled)
        assertFalse(reticle.isSwitchable)
        val hudIcon = byId.getValue(AiModelIds.HUD_ICON_TINY)
        assertTrue(hudIcon.spec.builtInNative)
        assertTrue(hudIcon.spec.resident)
        assertTrue(hudIcon.isInstalled)
        assertFalse(hudIcon.isSwitchable)
        for (id in listOf(
            AiModelIds.COASTAL_SEG,
            AiModelIds.FISH_DET,
            AiModelIds.INLAND_SEG,
            AiModelIds.BACKPACK_ITEM,
        )) {
            val mobileExp = byId.getValue(id).mobileExp
            assertTrue("$id mobile_exp should be available in repo resource", mobileExp?.isAvailable == true)
            assertEquals(MobileExpRuntimeKind.NCNN, mobileExp?.resolveRuntime(InferenceEp.AUTO, isArm64 = true))
            assertEquals(MobileExpRuntimeKind.ORT_INT8, mobileExp?.resolveRuntime(InferenceEp.AUTO, isArm64 = false))
            assertEquals(MobileExpRuntimeKind.NCNN, mobileExp?.resolveRuntime(InferenceEp.NCNN, isArm64 = false))
            assertEquals(MobileExpRuntimeKind.ORT_INT8, mobileExp?.resolveRuntime(InferenceEp.CPU, isArm64 = true))
        }
        val backpack = byId.getValue(AiModelIds.BACKPACK_ITEM)
        assertTrue(backpack.isInstalled)
        assertFalse(backpack.isSwitchable)
    }

    @Test
    fun `standard int8-only pack resolves to int8 seamlessly and auto prefers int8 when fp32 override exists`() {
        val piRoot = temp.newFolder("pi_int8_only")
        val int8RelPaths = listOf(
            "resource/model/coastal/coastal_seg_int8.onnx",
            "resource/model/detect/fishing/fish_det_int8.onnx",
            "resource/model/inland/inland_seg_int8.onnx",
            "resource/model/coastal/beach_seg_int8.onnx",
            "resource/model/detect/beachcombing/beachcombing_det_int8.onnx",
            "resource/model/detect/beachcombing/beachcombing_det_crop_int8.onnx",
            "resource/model/tree/chop_tile_seg_int8.onnx",
            "resource/model/tree/chop_viewgen_seg_int8.onnx",
        )
        for (rel in int8RelPaths) {
            writeModel(File(piRoot, rel))
        }

        val scanned = ModelVariantScanner.scanAll(piRoot)
        assertEquals(11, scanned.size)
        for (item in scanned.filter { !it.spec.mobileExpOnly && !it.spec.builtInNative }) {
            assertTrue("${item.spec.modelId} should be installed", item.isInstalled)
            assertFalse("${item.spec.modelId} must not expose switch with single int8 precision", item.isSwitchable)
            assertEquals(listOf(ModelPrecision.INT8), item.availablePrecisions)
            assertEquals(
                ModelPrecision.INT8,
                ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.AUTO, item.availablePrecisions),
            )
            assertEquals(
                ModelPrecision.INT8,
                ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.FP32, item.availablePrecisions),
            )
            assertTrue(ModelVariantScanner.didFallback(ModelPrecision.FP32, item.availablePrecisions))
        }

        val envAuto = ModelVariantScanner.resolveEffectiveEnvMap(piRoot, emptyMap())
        assertEquals(8, envAuto.size)
        assertFalse("Built-in reticle_cls must stay out of env precision map", AiModelIds.RETICLE_CLS in envAuto)
        assertFalse("Resident hud_icon_tiny must stay out of env precision map", AiModelIds.HUD_ICON_TINY in envAuto)
        assertTrue(envAuto.values.all { it == "int8" })

        // 用户按需导入高精度 FP32 扩展包至 overrides/model/ 后：变为可切换，AUTO 默认仍优先 INT8，显式 FP32 则生效 FP32
        writeModel(File(piRoot, "overrides/model/detect/fishing/fish_det.onnx"))
        val fishAfterExt = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.FISH_DET)!!)
        assertTrue(fishAfterExt.isSwitchable)
        assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), fishAfterExt.availablePrecisions)
        assertEquals(
            ModelPrecision.INT8,
            ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.AUTO, fishAfterExt.availablePrecisions),
        )
        assertEquals(
            ModelPrecision.FP32,
            ModelVariantScanner.resolveEffectivePrecision(ModelPrecision.FP32, fishAfterExt.availablePrecisions),
        )
    }

    @Test
    fun `inland_seg prefers v7 and falls back to v6 then v4 with version tag and fallback flag`() {
        val spec = ModelVariantScanner.specFor(AiModelIds.INLAND_SEG)!!

        val v7Root = temp.newFolder("pi_inland_v7")
        writeModel(File(v7Root, "resource/model/inland/inland_seg_v7_int8.onnx"))
        writeModel(File(v7Root, "resource/model/inland/inland_seg_int8.onnx"))
        val v7 = ModelVariantScanner.scanModel(v7Root, spec)
        assertEquals("v7", v7.activeVersionTag)
        assertFalse(v7.versionFellBack)
        assertEquals("inland_seg_v7_int8.onnx", v7.availableFiles[ModelPrecision.INT8])

        val v6Root = temp.newFolder("pi_inland_v6_fallback")
        writeModel(File(v6Root, "resource/model/inland/inland_seg_int8.onnx"))
        val v6 = ModelVariantScanner.scanModel(v6Root, spec)
        assertEquals("v6", v6.activeVersionTag)
        assertTrue(v6.versionFellBack)
        assertEquals("inland_seg_int8.onnx", v6.availableFiles[ModelPrecision.INT8])

        val v4Root = temp.newFolder("pi_inland_v4_fallback")
        writeModel(File(v4Root, "resource/model/inland/inland_seg_v4_int8.onnx"))
        val v4 = ModelVariantScanner.scanModel(v4Root, spec)
        assertEquals("v4", v4.activeVersionTag)
        assertTrue(v4.versionFellBack)
        assertEquals("inland_seg_v4_int8.onnx", v4.availableFiles[ModelPrecision.INT8])
    }

    @Test
    fun `woodcutting models chop_tile_seg and chop_viewgen_seg match C++ registry contract`() {
        val tileSpec = ModelVariantScanner.specFor(AiModelIds.CHOP_TILE_SEG)!!
        assertEquals("tree", tileSpec.relativeDir)
        assertEquals("chop_tile_seg", tileSpec.stem)
        assertEquals("PETIT_MODEL_PRECISION_CHOP_TILE_SEG", tileSpec.envKey)

        val viewgenSpec = ModelVariantScanner.specFor(AiModelIds.CHOP_VIEWGEN_SEG)!!
        assertEquals("tree", viewgenSpec.relativeDir)
        assertEquals("chop_viewgen_seg", viewgenSpec.stem)
        assertEquals("PETIT_MODEL_PRECISION_CHOP_VIEWGEN_SEG", viewgenSpec.envKey)

        val piRoot = temp.newFolder("pi_woodcutting_hotfix")
        writeModel(File(piRoot, "resource/model/tree/chop_tile_seg_int8.onnx"))
        writeModel(File(piRoot, "model-hotfix/model/tree/chop_tile_seg.onnx"))
        writeModel(File(piRoot, "resource/model/tree/chop_viewgen_seg_int8.onnx"))

        val tile = ModelVariantScanner.scanModel(piRoot, tileSpec)
        assertTrue(tile.isSwitchable)
        assertEquals(listOf(ModelPrecision.FP32, ModelPrecision.INT8), tile.availablePrecisions)

        val viewgen = ModelVariantScanner.scanModel(piRoot, viewgenSpec)
        assertTrue(viewgen.isInstalled)
        assertFalse(viewgen.isSwitchable)
        assertEquals(listOf(ModelPrecision.INT8), viewgen.availablePrecisions)
    }

    @Test
    fun `mobile_exp scanner enforces backpack bank requirement, same-dir ncnn pair, and ep runtime selection`() {
        val piRoot = temp.newFolder("pi_mobile_exp_contract")
        // 1. backpack_item 缺少 backpack_item_bank.bin 时必须视为未安装，补齐后可用且不进经典精度 envMap
        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item.ncnn.param"))
        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item.ncnn.bin"))
        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item_int8.onnx"))
        val backpackSpec = ModelVariantScanner.specFor(AiModelIds.BACKPACK_ITEM)!!
        val withoutBank = ModelVariantScanner.scanModel(piRoot, backpackSpec)
        assertFalse(withoutBank.isInstalled)
        assertEquals(listOf("backpack_item_bank.bin"), withoutBank.mobileExp?.missingRequiredFiles)
        assertNull(withoutBank.mobileExp?.resolveRuntime(InferenceEp.AUTO))

        writeModel(File(piRoot, "resource/model/mobile_exp/backpack_item_bank.bin"))
        val withBank = ModelVariantScanner.scanModel(piRoot, backpackSpec)
        assertTrue(withBank.isInstalled)
        assertFalse(withBank.isSwitchable)
        assertEquals(MobileExpRuntimeKind.NCNN, withBank.mobileExp?.resolveRuntime(InferenceEp.AUTO))
        assertEquals(MobileExpRuntimeKind.ORT_INT8, withBank.mobileExp?.resolveRuntime(InferenceEp.CPU))
        assertTrue(
            "backpack_item has no PETIT_MODEL_PRECISION_* env key and must stay out of resolveEffectiveEnvMap",
            ModelVariantScanner.resolveEffectiveEnvMap(piRoot, emptyMap()).isEmpty(),
        )

        // 2. NCNN .param 与 .bin 跨目录混搭必须拒绝，优雅回退至 ORT INT8（对齐 C++ mobile_exp_models.cpp）
        writeModel(File(piRoot, "overrides/model/mobile_exp/fish_det_mobile.ncnn.param"))
        writeModel(File(piRoot, "resource/model/mobile_exp/fish_det_mobile.ncnn.bin"))
        writeModel(File(piRoot, "resource/model/mobile_exp/fish_det_mobile_int8.onnx"))
        val fishMixed = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.FISH_DET)!!)
        assertFalse(fishMixed.mobileExp?.hasNcnnPair == true)
        assertEquals(MobileExpRuntimeKind.ORT_INT8, fishMixed.mobileExp?.resolveRuntime(InferenceEp.AUTO))

        // 3. 仅有 NCNN（无 ONNX）时：AUTO 走 NCNN，CPU 返回 null（回退经典模型）
        writeModel(File(piRoot, "resource/model/mobile_exp/inland_seg_lite.ncnn.param"))
        writeModel(File(piRoot, "resource/model/mobile_exp/inland_seg_lite.ncnn.bin"))
        val inlandNcnnOnly = ModelVariantScanner.scanModel(piRoot, ModelVariantScanner.specFor(AiModelIds.INLAND_SEG)!!)
        assertEquals(MobileExpRuntimeKind.NCNN, inlandNcnnOnly.mobileExp?.resolveRuntime(InferenceEp.AUTO))
        assertNull(inlandNcnnOnly.mobileExp?.resolveRuntime(InferenceEp.CPU))
    }

    @Test
    fun `resolveRuntime aligns x86_64 AUTO to ORT_INT8, ARM64 AUTO to NCNN, and explicit NCNN across all ABIs`() {
        assertTrue(ModelVariantScanner.isArm64Abi(listOf("arm64-v8a", "armeabi-v7a")))
        assertTrue(ModelVariantScanner.isArm64Abi(emptyList()))
        assertFalse(ModelVariantScanner.isArm64Abi(listOf("x86_64", "x86")))
        assertFalse(
            "x86_64 emulator with ARM translation layer must still be classified as non-ARM64",
            ModelVariantScanner.isArm64Abi(listOf("x86_64", "arm64-v8a", "x86")),
        )

        val dualVariant = ScannedMobileExpVariant(
            stem = "coastal_unified_seg",
            ncnnParamFile = "coastal_unified_seg.ncnn.param",
            onnxFiles = mapOf(
                ModelPrecision.INT8 to "coastal_unified_seg_int8.onnx",
                ModelPrecision.FP32 to "coastal_unified_seg.onnx",
            ),
        )
        // ARM64 真机：AUTO 优先 NCNN，NCNN 走 NCNN，CPU 走 ORT_INT8
        assertEquals(MobileExpRuntimeKind.NCNN, dualVariant.resolveRuntime(InferenceEp.AUTO, isArm64 = true))
        assertEquals(MobileExpRuntimeKind.NCNN, dualVariant.resolveRuntime(InferenceEp.NCNN, isArm64 = true))
        assertEquals(MobileExpRuntimeKind.ORT_INT8, dualVariant.resolveRuntime(InferenceEp.CPU, isArm64 = true))

        // x86_64 模拟器：AUTO 优先 ORT_INT8，显式 NCNN 仍走 NCNN，CPU 走 ORT_INT8
        assertEquals(MobileExpRuntimeKind.ORT_INT8, dualVariant.resolveRuntime(InferenceEp.AUTO, isArm64 = false))
        assertEquals(MobileExpRuntimeKind.NCNN, dualVariant.resolveRuntime(InferenceEp.NCNN, isArm64 = false))
        assertEquals(MobileExpRuntimeKind.ORT_INT8, dualVariant.resolveRuntime(InferenceEp.CPU, isArm64 = false))

        // x86_64 仅有 FP32 ONNX + NCNN 时，AUTO 优先 ORT_FP32，显式 NCNN 仍走 NCNN
        val fp32OnlyOnnx = dualVariant.copy(onnxFiles = mapOf(ModelPrecision.FP32 to "coastal_unified_seg.onnx"))
        assertEquals(MobileExpRuntimeKind.ORT_FP32, fp32OnlyOnnx.resolveRuntime(InferenceEp.AUTO, isArm64 = false))
        assertEquals(MobileExpRuntimeKind.NCNN, fp32OnlyOnnx.resolveRuntime(InferenceEp.NCNN, isArm64 = false))
    }
}
