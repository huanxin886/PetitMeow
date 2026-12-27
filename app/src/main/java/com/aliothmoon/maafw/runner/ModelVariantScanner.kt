package com.aliothmoon.maafw.runner

import android.os.Build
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
    const val BACKPACK_ITEM = "backpack_item"
    const val HUD_ICON_TINY = "hud_icon_tiny"
}

/** 手机极速模型（`mobile_exp/`）在不同执行后端下的实际生效运行时。 */
enum class MobileExpRuntimeKind {
    /** ARM64 自动模式或显式 NCNN 模式下优先启用 NCNN 移动端极速模型（`.ncnn.param` + `.ncnn.bin` 或 `.param` + `.bin`）。 */
    NCNN,
    /** 非 ARM64（如 x86_64 模拟器）自动模式、CPU 模式或 NCNN 缺失时走 `mobile_exp/<stem>_int8.onnx`。 */
    ORT_INT8,
    /** NCNN 与 INT8 均缺失时走 `mobile_exp/<stem>.onnx`。 */
    ORT_FP32,
}

/** 单个模型在 `mobile_exp/` 目录中的极速变体扫描结果，与 C++ `mobile_exp_models.cpp` 规则对齐。 */
data class ScannedMobileExpVariant(
    val stem: String,
    val ncnnParamFile: String? = null,
    val onnxFiles: Map<ModelPrecision, String> = emptyMap(),
    val missingRequiredFiles: List<String> = emptyList(),
) {
    val hasNcnnPair: Boolean get() = ncnnParamFile != null

    val isAvailable: Boolean
        get() = missingRequiredFiles.isEmpty() && (hasNcnnPair || onnxFiles.isNotEmpty())

    /**
     * 按 C++ `try_load_mobile_exp_slot` 优先级推导当前执行后端实际生效的极速运行时：
     * - `InferenceEp.NCNN`：全架构优先 NCNN；
     * - `InferenceEp.AUTO`：ARM64 真机优先 NCNN，非 ARM64（如 x86_64 模拟器）优先 ORT `U8S7` INT8；
     * - `InferenceEp.CPU`：强制走 ORT（INT8 -> FP32）。
     */
    fun resolveRuntime(
        ep: InferenceEp,
        isArm64: Boolean = ModelVariantScanner.isDeviceArm64(),
    ): MobileExpRuntimeKind? {
        if (!isAvailable) return null
        val normalized = ep.toSelectable()
        val preferNcnn = normalized == InferenceEp.NCNN || (normalized == InferenceEp.AUTO && isArm64)
        if (preferNcnn && hasNcnnPair) {
            return MobileExpRuntimeKind.NCNN
        }
        return when {
            ModelPrecision.INT8 in onnxFiles -> MobileExpRuntimeKind.ORT_INT8
            ModelPrecision.FP32 in onnxFiles -> MobileExpRuntimeKind.ORT_FP32
            normalized == InferenceEp.AUTO && hasNcnnPair -> MobileExpRuntimeKind.NCNN
            else -> null
        }
    }
}

/**
 * 单个受管模型的目录、主干名与环境变量契约。
 * - [legacyRelativeDirs] 用于兼容历史 `overrides/model/fishing/` 目录。
 * - [builtInNative] 标记已完全内嵌至 C++ 二进制的模型（如 `reticle_cls`、`hud_icon_tiny`），零磁盘 `.onnx` 依赖，恒就绪且不可切换精度。
 * - [resident] 标记全局常驻且永不卸载的模型（如纯 C++ 25 类 HUD 与全工具图标分类器 `hud_icon_tiny`）。
 * - [mobileExpOnly] 标记仅存在于 `mobile_exp/` 的专属模型（如 `backpack_item`），不暴露经典精度开关。
 * - [mobileExpSupersededByModelId] 标记开启极速模型且对应合并模型就绪时会被一并接管的槽位（如 `beach_seg` -> `coastal_seg`）。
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
    val builtInNative: Boolean = false,
    val resident: Boolean = false,
    val mobileExpOnly: Boolean = false,
    val mobileExpStem: String? = null,
    val mobileExpRequiredFiles: List<String> = emptyList(),
    val mobileExpSupersededByModelId: String? = null,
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
    val mobileExp: ScannedMobileExpVariant? = null,
) {
    val availablePrecisions: List<ModelPrecision>
        get() = ModelPrecision.CONCRETE_ORDER.filter { it in availableFiles }

    val isInstalled: Boolean
        get() = when {
            spec.builtInNative -> true
            spec.mobileExpOnly -> mobileExp?.isAvailable == true
            else -> availableFiles.isNotEmpty()
        }

    /** 硬前提：仅当当前资源环境真实存在 >= 2 种经典精度变体且非内嵌/极速专属模型时，UI 才允许展示精度切换选项。 */
    val isSwitchable: Boolean
        get() = !spec.builtInNative && !spec.mobileExpOnly && availableFiles.size >= 2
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
    private const val MOBILE_EXP_RELATIVE_DIR = "mobile_exp"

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
            mobileExpStem = "coastal_unified_seg",
        ),
        ManagedModelSpec(
            modelId = AiModelIds.FISH_DET,
            relativeDir = "detect/fishing",
            stem = "fish_det",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_FISH_DET,
            legacyRelativeDirs = listOf("fishing"),
            mobileExpStem = "fish_det_mobile",
        ),
        ManagedModelSpec(
            modelId = AiModelIds.RETICLE_CLS,
            relativeDir = "coastal",
            stem = "reticle_cls",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_RETICLE_CLS,
            builtInNative = true,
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
            mobileExpStem = "inland_seg_lite",
        ),
        ManagedModelSpec(
            modelId = AiModelIds.BEACH_SEG,
            relativeDir = "coastal",
            stem = "beach_seg",
            envKey = PetitAgentEnv.KEY_MODEL_PRECISION_BEACH_SEG,
            legacyRelativeDirs = listOf("beachcombing"),
            mobileExpSupersededByModelId = AiModelIds.COASTAL_SEG,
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
        ManagedModelSpec(
            modelId = AiModelIds.BACKPACK_ITEM,
            relativeDir = MOBILE_EXP_RELATIVE_DIR,
            stem = "backpack_item",
            envKey = "",
            mobileExpOnly = true,
            mobileExpStem = "backpack_item",
            mobileExpRequiredFiles = listOf("backpack_item_bank.bin"),
        ),
        ManagedModelSpec(
            modelId = AiModelIds.HUD_ICON_TINY,
            relativeDir = "hud",
            stem = "hud_icon_tiny",
            envKey = "",
            builtInNative = true,
            resident = true,
        ),
    )

    private val SPEC_BY_ID: Map<String, ManagedModelSpec> = MANAGED_MODELS.associateBy { it.modelId }

    fun specFor(modelId: String): ManagedModelSpec? = SPEC_BY_ID[modelId]

    /**
     * 判断设备主 ABI 是否为 ARM64：
     * - 以首选主 ABI 为准，避免带 ARM 转译层的 x86_64 模拟器（`["x86_64", "arm64-v8a"]`）被误判为 ARM64；
     * - 纯 JVM 单测环境无 `Build.SUPPORTED_ABIS` 时默认回退 `true`（移动端 ARM64 基准）。
     */
    internal fun isArm64Abi(supportedAbis: Collection<String>): Boolean {
        val primary = supportedAbis
            .asSequence()
            .map { it.trim().lowercase(Locale.ROOT) }
            .firstOrNull { it.isNotEmpty() }
            ?: return true
        return primary == "arm64-v8a" || primary == "arm64" || primary == "aarch64"
    }

    fun isDeviceArm64(): Boolean {
        val abis = runCatching { Build.SUPPORTED_ABIS?.toList().orEmpty() }.getOrDefault(emptyList())
        return isArm64Abi(abis)
    }

    /** 扫描所有受管模型在 [piRoot] 下的实存变体清单。 */
    fun scanAll(piRoot: File): List<ScannedModelVariants> =
        MANAGED_MODELS.map { scanModel(piRoot, it) }

    /** 扫描单个受管模型在 [piRoot] 各层目录中的经典精度变体与 `mobile_exp/` 极速模型变体。 */
    fun scanModel(piRoot: File, spec: ManagedModelSpec): ScannedModelVariants {
        if (spec.builtInNative) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = emptyMap(),
                activeVersionTag = null,
                versionFellBack = false,
                mobileExp = null,
            )
        }
        val mobileExp = scanMobileExp(piRoot, spec)
        if (spec.mobileExpOnly) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = emptyMap(),
                activeVersionTag = null,
                versionFellBack = false,
                mobileExp = mobileExp,
            )
        }
        val searchDirs = collectSearchDirs(piRoot, spec)
        if (searchDirs.isEmpty()) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = emptyMap(),
                activeVersionTag = null,
                versionFellBack = false,
                mobileExp = mobileExp,
            )
        }
        val primary = scanStem(searchDirs, spec.stem)
        if (primary.isNotEmpty() || spec.fallbackStems.isEmpty()) {
            return ScannedModelVariants(
                spec = spec,
                availableFiles = primary,
                activeVersionTag = if (primary.isNotEmpty()) spec.defaultVersionTag else null,
                versionFellBack = false,
                mobileExp = mobileExp,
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
                    mobileExp = mobileExp,
                )
            }
        }
        return ScannedModelVariants(
            spec = spec,
            availableFiles = emptyMap(),
            activeVersionTag = null,
            versionFellBack = false,
            mobileExp = mobileExp,
        )
    }

    /** 扫描 `mobile_exp/` 目录中的 NCNN 成对权重、同构 ONNX 与强依赖伴随文件（对齐 C++ `mobile_exp_models.cpp`）。 */
    private fun scanMobileExp(piRoot: File, spec: ManagedModelSpec): ScannedMobileExpVariant? {
        val stem = spec.mobileExpStem ?: return null
        val mobileExpDirs = collectRelativeDirs(piRoot, MOBILE_EXP_RELATIVE_DIR)
        if (mobileExpDirs.isEmpty()) {
            return ScannedMobileExpVariant(
                stem = stem,
                missingRequiredFiles = spec.mobileExpRequiredFiles,
            )
        }

        val missingRequired = spec.mobileExpRequiredFiles.filter { requiredName ->
            val resolved = findFirstExistingFile(mobileExpDirs, requiredName)
            resolved == null || !isNonEmptyRegularFile(resolved)
        }

        val ncnnPatterns = listOf(
            "$stem.ncnn.param" to "$stem.ncnn.bin",
            "$stem.param" to "$stem.bin",
        )
        var ncnnParamFile: String? = null
        for ((paramName, binName) in ncnnPatterns) {
            val paramFile = findFirstExistingFile(mobileExpDirs, paramName)
            val binFile = findFirstExistingFile(mobileExpDirs, binName)
            if (paramFile == null || binFile == null) continue
            // 严格对齐 C++：要求 .param 与 .bin 来自同一层目录，防止 overlay 与 base 跨版本单文件混搭。
            if (paramFile.parentFile != binFile.parentFile) continue
            if (!isNonEmptyRegularFile(paramFile) || !isNonEmptyRegularFile(binFile)) continue
            ncnnParamFile = paramName
            break
        }

        val onnxFiles = LinkedHashMap<ModelPrecision, String>()
        val onnxPatterns = listOf(
            ModelPrecision.INT8 to "${stem}_int8.onnx",
            ModelPrecision.FP32 to "$stem.onnx",
        )
        for ((precision, fname) in onnxPatterns) {
            val resolved = findFirstExistingFile(mobileExpDirs, fname)
            if (resolved != null && isValidOnnxFile(resolved)) {
                onnxFiles[precision] = resolved.name
            }
        }

        return ScannedMobileExpVariant(
            stem = stem,
            ncnnParamFile = ncnnParamFile,
            onnxFiles = onnxFiles,
            missingRequiredFiles = missingRequired,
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
                if (item.spec.builtInNative || item.spec.mobileExpOnly || item.spec.envKey.isBlank()) continue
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
            dirs.addAll(collectRelativeDirs(piRoot, relDir))
        }
        return dirs
    }

    private fun collectRelativeDirs(piRoot: File, relDir: String): List<File> {
        val dirs = ArrayList<File>(LAYER_ROOT_NAMES.size)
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
        return dirs
    }

    private fun findFirstExistingFile(searchDirs: List<File>, filename: String): File? {
        for (dir in searchDirs) {
            val file = File(dir, filename)
            if (file.exists()) {
                return file
            }
        }
        return null
    }

    private fun isNonEmptyRegularFile(file: File): Boolean =
        file.isFile && file.length() > 0L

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
