package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import java.io.IOException
import java.util.Locale

/** 独立 ONNX 模型热更叠加层（`<piRoot>/model-hotfix/`）常量与安全上限。 */
object ModelHotfixConstants {
    const val MODEL_HOTFIX_DIR_NAME = AppStorageRegistry.DIR_PI_MODEL_HOTFIX
    const val MODEL_HOTFIX_META_FILE_NAME = "model-hotfix-meta.json"
    const val MODEL_PACK_MANIFEST_FILE_NAME = "model-pack.json"
    const val OCR_KEYS_RELATIVE_PATH = "model/ocr/keys.txt"
    const val SCHEMA_VERSION = 1

    const val MAX_SINGLE_MODEL_BYTES = 128L * 1024L * 1024L
    const val MAX_OCR_KEYS_BYTES = 4L * 1024L * 1024L
    const val MAX_MODEL_PACK_BYTES = 512L * 1024L * 1024L
}

/** 标准 4 组模型分类（与 `scripts/build-resource-pack.ps1 -ModelHotfix` 严格 1:1 对齐）。 */
enum class ModelHotfixGroup(val wire: String) {
    FISHING("fishing"),
    WOODCUTTING("woodcutting"),
    EXPLORE("explore"),
    OCR("ocr"),
    ;

    companion object {
        fun fromWire(raw: String?): ModelHotfixGroup? {
            val key = raw?.trim()?.lowercase(Locale.US) ?: return null
            return entries.firstOrNull { it.wire == key }
        }
    }
}

/** 模型热更拒绝原因码。 */
enum class ModelHotfixRejectionCode {
    EMPTY_ARCHIVE,
    UNSAFE_ZIP_ENTRY,
    INVALID_RELATIVE_PATH,
    FORBIDDEN_FILE_TYPE,
    INVALID_ONNX_HEADER,
    INVALID_KEYS_FILE,
    SHA256_MISSING,
    SHA256_MISMATCH,
    AGENT_ABI_TOO_OLD,
    INVALID_MANIFEST,
    MODEL_FILE_MISSING,
    IO_ERROR,
    SIGNATURE_MISSING,
    SIGNATURE_INVALID,
}

/** 模型热更校验异常。 */
class ModelHotfixValidationException(
    val code: ModelHotfixRejectionCode,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

/** 内置标准模型目录项（对齐 `resource/manifest.json` 全部 21 项：11 标准 INT8/OCR + keys.txt + 9 可选 FP32）。 */
data class BuiltInModelCatalogEntry(
    val id: String,
    val role: String,
    val group: ModelHotfixGroup,
    val relativePath: String,
    val precision: String,
    val isOptionalFp32: Boolean = false,
) {
    val fileName: String
        get() = relativePath.substringAfterLast('/')
}

/** 落盘于 `<piRoot>/model-hotfix/model-hotfix-meta.json` 的单个已热更模型记录。 */
@Serializable
data class InstalledHotfixModelEntry(
    val id: String,
    val role: String,
    val group: String,
    val relativePath: String,
    val precision: String,
    val version: String,
    val sizeBytes: Long,
    val sha256: String,
    val source: String,
    val installedAtUtc: String,
) {
    val parsedGroup: ModelHotfixGroup
        get() = ModelHotfixGroup.fromWire(group) ?: BuiltInModelCatalog.inferGroup(relativePath)
}

/** 落盘于 `<piRoot>/model-hotfix/model-hotfix-meta.json` 的聚合元数据。 */
@Serializable
data class ModelHotfixInstalledMeta(
    val schemaVersion: Int = ModelHotfixConstants.SCHEMA_VERSION,
    val updatedAtUtc: String,
    val installedModels: Map<String, InstalledHotfixModelEntry> = emptyMap(),
)

/** `model-pack.json` 与远端 `petitmeow-models-manifest-v*.json` 共享的单模型清单项。 */
@Serializable
data class ModelPackManifestEntry(
    val id: String = "",
    val role: String = "",
    val group: String = "",
    val path: String = "",
    val precision: String = "",
    val version: String = "",
    val size: Long = -1L,
    val sha256: String = "",
    @SerialName("min_agent_abi_rev")
    val minAgentAbiRev: Long = 0L,
    @SerialName("asset_name")
    val assetName: String? = null,
    val url: String? = null,
)

/** `model-pack.json` 与远端 `petitmeow-models-manifest-v*.json` 共享的顶层清单模型。 */
@Serializable
data class ModelPackManifest(
    @SerialName("schema_version")
    val schemaVersion: Int = ModelHotfixConstants.SCHEMA_VERSION,
    val version: String = "",
    @SerialName("min_agent_abi_rev")
    val minAgentAbiRev: Long = 0L,
    val scope: String = "",
    val models: List<ModelPackManifestEntry> = emptyList(),
    val signature: ManifestSignatureDto? = null,
)

/** 模型安装前策略（可注入 ABI 版本与 Ed25519 公钥环用于离线单测）。 */
data class ModelHotfixInstallPolicy(
    val currentAgentAbiRev: Long = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
    val requireSha256: Boolean = false,
    val maxSingleModelBytes: Long = ModelHotfixConstants.MAX_SINGLE_MODEL_BYTES,
    val maxPackBytes: Long = ModelHotfixConstants.MAX_MODEL_PACK_BYTES,
    val trustedPublicKeysSpec: String = BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS,
)

/** 分批安装中单条失败明细（部分失败隔离：不影响同批已提交的其余模型）。 */
data class FailedModelInstall(
    val modelId: String,
    val relativePath: String?,
    val code: ModelHotfixRejectionCode,
    val message: String,
)

/** 单包或分批模型安装汇总报告。 */
data class BatchModelInstallReport(
    val succeeded: List<InstalledHotfixModelEntry>,
    val failed: List<FailedModelInstall>,
    val skipped: List<String> = emptyList(),
) {
    val hasFailures: Boolean get() = failed.isNotEmpty()
    val allSucceeded: Boolean get() = failed.isEmpty() && succeeded.isNotEmpty()
}

/**
 * PetitMeow 标准模型注册目录：
 * - 11 个标准 INT8 / OCR 模型 + `model/ocr/keys.txt`
 * - 9 个可选高精度 FP32 模型
 * 与 `resource/manifest.json` 及 `scripts/build-resource-pack.ps1 -ModelHotfix` 逐项对齐。
 */
object BuiltInModelCatalog {
    val ENTRIES: List<BuiltInModelCatalogEntry> = listOf(
        // OCR 组（标准）
        BuiltInModelCatalogEntry("ocr_det", "ocr_det", ModelHotfixGroup.OCR, "model/ocr/det.onnx", "fp16"),
        BuiltInModelCatalogEntry("ocr_rec", "ocr_rec", ModelHotfixGroup.OCR, "model/ocr/rec.onnx", "fp16"),
        BuiltInModelCatalogEntry("ocr_keys", "ocr_dict", ModelHotfixGroup.OCR, "model/ocr/keys.txt", "dict"),
        // 钓鱼组（标准 INT8）
        BuiltInModelCatalogEntry("fish_det_int8", "fish_shadow_detector_int8", ModelHotfixGroup.FISHING, "model/detect/fishing/fish_det_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("reticle_cls_int8", "reticle_classifier_int8", ModelHotfixGroup.FISHING, "model/coastal/reticle_cls_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("coastal_seg_int8", "coastal_pier_segmenter_int8", ModelHotfixGroup.FISHING, "model/coastal/coastal_seg_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("inland_seg_v7_int8", "inland_water_line_segmenter_v7_int8", ModelHotfixGroup.FISHING, "model/inland/inland_seg_v7_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("beach_seg_int8", "beach_shoal_segmenter_int8", ModelHotfixGroup.FISHING, "model/coastal/beach_seg_int8.onnx", "int8"),
        // 砍树组（标准 INT8）
        BuiltInModelCatalogEntry("chop_tile_seg_int8", "chop_tile_segmenter_int8", ModelHotfixGroup.WOODCUTTING, "model/tree/chop_tile_seg_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("chop_viewgen_seg_int8", "chop_viewgen_segmenter_int8", ModelHotfixGroup.WOODCUTTING, "model/tree/chop_viewgen_seg_int8.onnx", "int8"),
        // 探索/赶海组（标准 INT8）
        BuiltInModelCatalogEntry("beachcombing_det_int8", "beachcombing_detector_int8", ModelHotfixGroup.EXPLORE, "model/detect/beachcombing/beachcombing_det_int8.onnx", "int8"),
        BuiltInModelCatalogEntry("beachcombing_det_crop_int8", "beachcombing_crop_detector_int8", ModelHotfixGroup.EXPLORE, "model/detect/beachcombing/beachcombing_det_crop_int8.onnx", "int8"),
        // 可选 FP32 视觉模型（9 项）
        BuiltInModelCatalogEntry("fish_det", "fish_shadow_detector", ModelHotfixGroup.FISHING, "model/detect/fishing/fish_det.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("reticle_cls", "reticle_classifier", ModelHotfixGroup.FISHING, "model/coastal/reticle_cls.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("coastal_seg", "coastal_pier_segmenter", ModelHotfixGroup.FISHING, "model/coastal/coastal_seg.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("inland_seg_v7", "inland_water_line_segmenter_v7", ModelHotfixGroup.FISHING, "model/inland/inland_seg_v7.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("beach_seg", "beach_shoal_segmenter", ModelHotfixGroup.FISHING, "model/coastal/beach_seg.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("chop_tile_seg", "chop_tile_segmenter", ModelHotfixGroup.WOODCUTTING, "model/tree/chop_tile_seg.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("chop_viewgen_seg", "chop_viewgen_segmenter", ModelHotfixGroup.WOODCUTTING, "model/tree/chop_viewgen_seg.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("beachcombing_det", "beachcombing_detector", ModelHotfixGroup.EXPLORE, "model/detect/beachcombing/beachcombing_det.onnx", "fp32", isOptionalFp32 = true),
        BuiltInModelCatalogEntry("beachcombing_det_crop", "beachcombing_crop_detector", ModelHotfixGroup.EXPLORE, "model/detect/beachcombing/beachcombing_det_crop.onnx", "fp32", isOptionalFp32 = true),
    )

    val STANDARD_ENTRIES: List<BuiltInModelCatalogEntry> = ENTRIES.filterNot { it.isOptionalFp32 }

    private val BY_ID = ENTRIES.associateBy { it.id.lowercase(Locale.US) }
    private val BY_ROLE = ENTRIES.associateBy { it.role.lowercase(Locale.US) }
    private val BY_PATH = ENTRIES.associateBy { it.relativePath.lowercase(Locale.US) }
    private val BY_FILENAME = ENTRIES.associateBy { it.fileName.lowercase(Locale.US) }

    fun findById(id: String?): BuiltInModelCatalogEntry? = id?.trim()?.lowercase(Locale.US)?.let(BY_ID::get)

    fun findByRole(role: String?): BuiltInModelCatalogEntry? = role?.trim()?.lowercase(Locale.US)?.let(BY_ROLE::get)

    fun findByRelativePath(path: String?): BuiltInModelCatalogEntry? =
        path?.trim()?.replace('\\', '/')?.lowercase(Locale.US)?.let(BY_PATH::get)

    /** 供本地导入单个 `.onnx` 或 `keys.txt` 时按文件名自动匹配标准目录落点。 */
    fun findByFileName(fileName: String?): BuiltInModelCatalogEntry? {
        val raw = fileName?.trim()?.substringAfterLast('/')?.substringAfterLast('\\') ?: return null
        val lower = raw.lowercase(Locale.US)
        BY_FILENAME[lower]?.let { return it }
        // 兼容 Release 单模型命名：petitmeow-model-<id>-v<ver>.onnx
        val releaseMatch = RELEASE_SINGLE_MODEL_REGEX.matchEntire(raw)
        if (releaseMatch != null) {
            findById(releaseMatch.groupValues[1])?.let { return it }
        }
        return null
    }

    fun inferGroup(relativePath: String): ModelHotfixGroup {
        val lower = relativePath.replace('\\', '/').lowercase(Locale.US)
        return when {
            lower.startsWith("model/ocr/") -> ModelHotfixGroup.OCR
            lower.startsWith("model/tree/") -> ModelHotfixGroup.WOODCUTTING
            lower.startsWith("model/detect/beachcombing/") -> ModelHotfixGroup.EXPLORE
            else -> ModelHotfixGroup.FISHING
        }
    }

    fun inferPrecision(relativePath: String, group: ModelHotfixGroup): String {
        val lower = relativePath.replace('\\', '/').lowercase(Locale.US)
        return when {
            lower.endsWith("_int8.onnx") -> "int8"
            lower.endsWith(".txt") -> "dict"
            group == ModelHotfixGroup.OCR -> "fp16"
            else -> "fp32"
        }
    }

    fun inferModelId(relativePath: String): String {
        findByRelativePath(relativePath)?.let { return it.id }
        val clean = relativePath.replace('\\', '/')
        val stem = clean.substringAfterLast('/').substringBeforeLast('.')
        return if (clean.startsWith("model/ocr/", ignoreCase = true)) "ocr_$stem" else stem
    }

    private val RELEASE_SINGLE_MODEL_REGEX = Regex(
        """^petitmeow-model-([A-Za-z0-9_]+)-v.+\.(onnx|txt)$""",
        RegexOption.IGNORE_CASE,
    )
}
