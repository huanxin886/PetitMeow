package com.aliothmoon.maafw.runner

import java.io.File
import java.util.Locale

/**
 * 本地视觉模型精度枚举，与 C++ `petit::ModelPrecision` 及 `PETIT_MODEL_PRECISION_*` 环境变量严格一致。
 */
enum class ModelPrecision(val wire: String) {
    AUTO("auto"),
    FP32("fp32"),
    FP16("fp16"),
    INT8("int8"),
    ;

    companion object {
        /** 实存模型文件的展示与回退顺位（不含 AUTO）。 */
        val CONCRETE_ORDER: List<ModelPrecision> = listOf(FP32, FP16, INT8)

        fun fromWire(raw: String?): ModelPrecision {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT) ?: return AUTO
            return entries.firstOrNull { it.wire == normalized } ?: AUTO
        }
    }
}

/** 受管本地模型规范标识（与 C++ 加载入口及资源包目录保持唯一命名）。 */
object AiModelIds {
    const val COASTAL_SEG = "coastal_seg"
    const val FISH_DET = "fish_det"
    const val RETICLE_CLS = "reticle_cls"
    const val INLAND_SEG = "inland_seg"
    const val BEACH_SEG = "beach_seg"
    const val BEACHCOMBING_DET = "beachcombing_det"
    const val BEACHCOMBING_DET_CROP = "beachcombing_det_crop"
    const val CHOP_TILE_SEG = "chop_tile_seg"
    const val CHOP_VIEWGEN_SEG = "chop_viewgen_seg"
}

/**
 * 单个受管模型的目录、主干名与环境变量契约。
 * [legacyRelativeDirs] 用于兼容历史 `overrides/model/fishing/` 目录。
 */
data class ManagedModelSpec(
    val modelId: String,
    val relativeDir: String,
    val stem: String,
    val envKey: String,
    val showOnlyWhenMultiple: Boolean = false,
    val legacyRelativeDirs: List<String> = emptyList(),
    val defaultVersionTag: String? = null,
    val fallbackStems: List<Pair<String, String>> = emptyList(),
) {
    val searchRelativeDirs: List<String>
        get() = listOf(relativeDir) + legacyRelativeDirs
}

/** 单个受管模型在当前已安装资源包 + `overrides/` 中的真实变体扫描结果。 */
data class ScannedModelVariants(
    val spec: ManagedModelSpec,
    val availableFiles: Map<ModelPrecision, String>,
    val activeVersionTag: String? = spec.defaultVersionTag,
    val versionFellBack: Boolean = false,
) {
    val availablePrecisions: List<ModelPrecision>
        get() = ModelPrecision.CONCRETE_ORDER.filter { it in availableFiles }

    val isInstalled: Boolean
        get() = availableFiles.isNotEmpty()

    /** 硬前提：仅当当前资源环境真实存在 >= 2 种精度变体时，UI 才允许展示精度切换选项。 */
    val isSwitchable: Boolean
        get() = availableFiles.size >= 2
}

/**
 * 本地资源包模型精度变体动态扫描器。
 *
 * 扫描层优先级与文件名候选序严格对齐 C++ `resolve_model_variant`：
 * - 层级：`overrides/model/<dir>` > `resource_1080p/model/<dir>` > `resource/model/<dir>`
 * - FP32：`<stem>.onnx` > `<stem>_fp32.onnx`
 * - FP16：`<stem>_fp16.onnx` > `<stem>_fp16_weights.onnx`
 * - INT8：`<stem>_int8.onnx` > `<stem>_int8_qdq_balanced.onnx` > `<stem>_int8_qdq_hiacc.onnx`
 *         > `<stem>_int8_qdq_fast.onnx` > 其余 `<stem>_int8*.onnx`（ASCII 字典序第一）
 */
object ModelVariantScanner {

    private const val MIN_VALID_ONNX_BYTES = 8L

    private val LAYER_ROOT_NAMES = listOf("overrides", "model-hotfix", "resource_1080p", "resource")

    /** 默认 AUTO / 回退顺位：优先主力 INT8 模型，缺失时依次回退 FP16 -> FP32。 */
    private val AUTO_PREFERENCE_ORDER: List<ModelPrecision> = listOf(
        ModelPrecision.INT8,
        ModelPrecision.FP16,
        ModelPrecision.FP32,
    )

    val MANAGED_MODELS: List<ManagedModelSpec> = listOf(
        ManagedModelSpec(
            modelId = AiModelIds.COASTAL_SEG,
            relativeDir = "coastal",
            stem = "coastal_seg",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_COASTAL_SEG,
        ),
        ManagedModelSpec(
            modelId = AiModelIds.FISH_DET,
            relativeDir = "detect/fishing",
            stem = "fish_det",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_FISH_DET,
            legacyRelativeDirs = listOf("fishing"),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.RETICLE_CLS,
            relativeDir = "coastal",
            stem = "reticle_cls",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_RETICLE_CLS,
        ),
        ManagedModelSpec(
            modelId = AiModelIds.INLAND_SEG,
            relativeDir = "inland",
            stem = "inland_seg_v7",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_INLAND_SEG,
            defaultVersionTag = "v7",
            fallbackStems = listOf(
                "v6" to "inland_seg",
                "v4" to "inland_seg_v4",
            ),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.BEACH_SEG,
            relativeDir = "coastal",
            stem = "beach_seg",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_BEACH_SEG,
            legacyRelativeDirs = listOf("beachcombing"),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.BEACHCOMBING_DET,
            relativeDir = "detect/beachcombing",
            stem = "beachcombing_det",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_BEACHCOMBING_DET,
            legacyRelativeDirs = listOf("beachcombing"),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.BEACHCOMBING_DET_CROP,
            relativeDir = "detect/beachcombing",
            stem = "beachcombing_det_crop",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_BEACHCOMBING_DET_CROP,
            legacyRelativeDirs = listOf("beachcombing"),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.CHOP_TILE_SEG,
            relativeDir = "tree",
            stem = "chop_tile_seg",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_CHOP_TILE_SEG,
        ),
        ManagedModelSpec(
            modelId = AiModelIds.CHOP_VIEWGEN_SEG,
            relativeDir = "tree",
            stem = "chop_viewgen_seg",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_CHOP_VIEWGEN_SEG,
        ),
    )

    private val SPEC_BY_ID: Map<String, ManagedModelSpec> = MANAGED_MODELS.associateBy { it.modelId }

    fun specFor(modelId: String): ManagedModelSpec? = SPEC_BY_ID[modelId]

    /** 扫描所有受管模型在 [piRoot] 下的实存变体清单。 */
    fun scanAll(piRoot: File): List<ScannedModelVariants> =
        MANAGED_MODELS.map { scanModel(piRoot, it) }

    /** 扫描单个受管模型在 [piRoot] 三层目录中的实存精度变体与最高优先级命中文件名。 */
    fun scanModel(piRoot: File, spec: ManagedModelSpec): ScannedModelVariants {
        val searchDirs = collectSearchDirs(piRoot, spec)
        if (searchDirs.isEmpty()) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = emptyMap(),
                activeVersionTag = null,
                versionFellBack = false,
            )
        }
        val primary = scanStem(searchDirs, spec.stem)
        if (primary.isNotEmpty() || spec.fallbackStems.isEmpty()) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = primary,
                activeVersionTag = if (primary.isNotEmpty()) spec.defaultVersionTag else null,
                versionFellBack = false,
            )
        }
        for ((versionTag, fbStem) in spec.fallbackStems) {
            val fallback = scanStem(searchDirs, fbStem)
            if (fallback.isNotEmpty()) {
                return ScannedModelVariants(
                    spec = spec,
                    availableFiles = fallback,
                    activeVersionTag = versionTag,
                    versionFellBack = true,
                )
            }
        }
        return ScannedModelVariants(
            spec = spec,
            availableFiles = emptyMap(),
            activeVersionTag = null,
            versionFellBack = false,
        )
    }

    private fun scanStem(
        searchDirs: List<File>,
        stem: String,
    ): LinkedHashMap<ModelPrecision, String> {
        val available = LinkedHashMap<ModelPrecision, String>()
        for (precision in ModelPrecision.CONCRETE_ORDER) {
            val candidates = buildCandidates(stem, precision, searchDirs)
            val matched = findFirstValidCandidate(searchDirs, candidates)
            if (matched != null) {
                available[precision] = matched
            }
        }
        return available
    }

    /**
     * 非破坏解析当前生效精度：
     * - 包内无任何模型文件 -> `null`
     * - 持久化偏好在实存集合内且非 `AUTO` -> 直接生效
     * - 否则按默认主力顺位 `INT8 -> FP16 -> FP32` 自动优雅回退，兼容仅内置 INT8 的标准包与换包场景。
     */
    fun resolveEffectivePrecision(
        stored: ModelPrecision,
        available: Collection<ModelPrecision>,
    ): ModelPrecision? {
        if (available.isEmpty()) return null
        if (stored != ModelPrecision.AUTO && stored in available) {
            return stored
        }
        return AUTO_PREFERENCE_ORDER.firstOrNull { it in available } ?: available.firstOrNull()
    }

    /** 判断持久化偏好是否因资源包切换或 `overrides/` 文件移除发生了自动回退。 */
    fun didFallback(
        stored: ModelPrecision,
        available: Collection<ModelPrecision>,
    ): Boolean = stored != ModelPrecision.AUTO && available.isNotEmpty() && stored !in available

    /** 结合当前已安装资源包扫描结果，生成下发给 `PetitAgentEnv.build` 的生效精度映射。 */
    fun resolveEffectiveEnvMap(
        piRoot: File,
        storedByModelId: Map<String, ModelPrecision>,
    ): Map<String, String> {
        val scanned = scanAll(piRoot)
        return buildMap {
            for (item in scanned) {
                val stored = storedByModelId[item.spec.modelId] ?: ModelPrecision.AUTO
                val effective = resolveEffectivePrecision(stored, item.availablePrecisions)
                if (effective != null) {
                    put(item.spec.modelId, effective.wire)
                }
            }
        }
    }

    private fun collectSearchDirs(piRoot: File, spec: ManagedModelSpec): List<File> {
        val dirs = ArrayList<File>(LAYER_ROOT_NAMES.size * spec.searchRelativeDirs.size)
        for (relDir in spec.searchRelativeDirs) {
            val normalizedRel = relDir.trim('/').replace('\\', '/')
            for (layer in LAYER_ROOT_NAMES) {
                val dir = if (normalizedRel.isEmpty()) {
                    File(File(piRoot, layer), "model")
                } else {
                    File(File(File(piRoot, layer), "model"), normalizedRel)
                }
                if (dir.isDirectory) {
                    dirs.add(dir)
                }
            }
        }
        return dirs
    }

    private fun buildCandidates(
        stem: String,
        precision: ModelPrecision,
        searchDirs: List<File>,
    ): List<String> = when (precision) {
        ModelPrecision.FP32, ModelPrecision.AUTO -> listOf(
            "$stem.onnx",
            "${stem}_fp32.onnx",
        )
        ModelPrecision.FP16 -> listOf(
            "${stem}_fp16.onnx",
            "${stem}_fp16_weights.onnx",
        )
        ModelPrecision.INT8 -> {
            val fixed = listOf(
                "${stem}_int8.onnx",
                "${stem}_int8_qdq_balanced.onnx",
                "${stem}_int8_qdq_hiacc.onnx",
                "${stem}_int8_qdq_fast.onnx",
            )
            val knownLower = fixed.map { it.lowercase(Locale.ROOT) }.toSet()
            val prefixLower = "${stem}_int8".lowercase(Locale.ROOT)
            val extras = sortedSetOf<String>()
            for (dir in searchDirs) {
                dir.listFiles()?.forEach { file ->
                    if (!isValidOnnxFile(file)) return@forEach
                    val name = file.name
                    val lower = name.lowercase(Locale.ROOT)
                    if (lower.length > prefixLower.length + 5 &&
                        lower.startsWith(prefixLower) &&
                        lower.endsWith(".onnx") &&
                        lower !in knownLower
                    ) {
                        extras.add(name)
                    }
                }
            }
            fixed + extras
        }
    }

    private fun findFirstValidCandidate(searchDirs: List<File>, candidates: List<String>): String? {
        for (candidate in candidates) {
            for (dir in searchDirs) {
                val file = File(dir, candidate)
                if (isValidOnnxFile(file)) {
                    return file.name
                }
            }
        }
        return null
    }

    private fun isValidOnnxFile(file: File): Boolean =
        file.isFile && file.length() >= MIN_VALID_ONNX_BYTES
}
