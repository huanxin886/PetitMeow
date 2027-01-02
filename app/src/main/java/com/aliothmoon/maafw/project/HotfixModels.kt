package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.BuildConfig
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import java.io.File
import java.io.IOException

/** 独立 Hotfix Overlay 常量与共享契约模型。 */
object HotfixConstants {
    /** `<piRoot>/hotfix/` 叠加层根目录名，受 [AppStorageRegistry.PROTECTED_PI_ROOT_ENTRIES] 保护。 */
    const val HOTFIX_DIR_NAME = AppStorageRegistry.DIR_PI_HOTFIX

    /** 安装后落盘于 `<piRoot>/hotfix/hotfix-meta.json` 的运行期元数据文件名。 */
    const val HOTFIX_META_FILE_NAME = "hotfix-meta.json"

    /** 热更补丁包内的打包清单文件名（由 `build-resource-pack.ps1 -Hotfix` 生成）。 */
    const val HOTFIX_MANIFEST_FILE_NAME = "hotfix.json"

    const val HOTFIX_SCHEMA_VERSION = 1

    /** 轻热更补丁包解压体积上限（256 MiB，排除 31 MiB ONNX 模型后仍有充足余量且防 zip-bomb）。 */
    const val DEFAULT_MAX_HOTFIX_BYTES = 256L * 1024L * 1024L

    /** 轻热更层严格禁止的二进制、脚本与模型扩展名（小写无前导点）。 */
    val FORBIDDEN_EXTENSIONS: Set<String> = setOf(
        "so",
        "dex",
        "jar",
        "apk",
        "exe",
        "sh",
        "bat",
        "cmd",
        "ps1",
        "onnx",
    )
}

/** 热更包安装来源。 */
enum class HotfixSource(val wire: String) {
    GITHUB("github"),
    LOCAL_ZIP("local_zip"),
    ;

    companion object {
        fun fromWire(raw: String?): HotfixSource = when (raw?.trim()?.lowercase()) {
            GITHUB.wire -> GITHUB
            else -> LOCAL_ZIP
        }
    }
}

/** 热更五重门禁的拒绝错误码，用于结构化断言与 UI 精细化错误提示。 */
enum class HotfixRejectionCode {
    EMPTY_ARCHIVE,
    UNSAFE_ZIP_ENTRY,
    FORBIDDEN_FILE_TYPE,
    ARCHIVE_SHA256_MISSING,
    ARCHIVE_SHA256_MISMATCH,
    INVALID_MANIFEST,
    FILE_MISSING_OR_HASH_MISMATCH,
    AGENT_ABI_TOO_OLD,
    UNSUPPORTED_CUSTOM_CAPABILITY,
    INVALID_INTERFACE_JSON,
    DISALLOWED_INTERFACE_URL,
    SIGNATURE_MISSING,
    SIGNATURE_INVALID,
}

/** 热更包未通过五重安全与兼容性门禁时抛出（继承 [IOException] 保持存储边界兼容）。 */
class HotfixValidationException(
    val code: HotfixRejectionCode,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

/** 热更新清单 Ed25519 分离签名块（由 `scripts/sign_manifest.py` 生成，供配置与模型热更共享）。 */
@Serializable
data class ManifestSignatureDto(
    val alg: String = "",
    @SerialName("key_id")
    val keyId: String = "",
    val value: String = "",
)

/** 热更清单或已安装元数据中的单个文件校验记录。 */
@Serializable
data class HotfixFileEntry(
    val path: String,
    val size: Long,
    val sha256: String,
)

/** 热更压缩包内 `hotfix.json` 的序列化模型。 */
@Serializable
data class HotfixPackageManifest(
    @SerialName("schema_version")
    val schemaVersion: Int = HotfixConstants.HOTFIX_SCHEMA_VERSION,
    @SerialName("hotfix_version")
    val hotfixVersion: String = "",
    @SerialName("min_agent_abi_rev")
    val minAgentAbiRev: Long = 0L,
    @SerialName("required_custom_actions")
    val requiredCustomActions: List<String> = emptyList(),
    @SerialName("required_custom_recognitions")
    val requiredCustomRecognitions: List<String> = emptyList(),
    val files: List<HotfixFileEntry> = emptyList(),
    val signature: ManifestSignatureDto? = null,
)

/** 落盘于 `<piRoot>/hotfix/hotfix-meta.json` 的已安装热更元数据。 */
@Serializable
data class HotfixInstalledMeta(
    val schemaVersion: Int = HotfixConstants.HOTFIX_SCHEMA_VERSION,
    val hotfixVersion: String,
    val minAgentAbiRev: Long = 0L,
    val requiredCustomActions: List<String> = emptyList(),
    val requiredCustomRecognitions: List<String> = emptyList(),
    val source: String,
    val archiveSha256: String,
    val baseBundledManifestSha256: String? = null,
    val installedAtUtc: String,
    val fileCount: Int,
    val files: List<HotfixFileEntry> = emptyList(),
) {
    val parsedSource: HotfixSource
        get() = HotfixSource.fromWire(source)
}

/** 热更安装成功结果。 */
data class HotfixInstallResult(
    val meta: HotfixInstalledMeta,
    val hotfixDir: File,
)

/** 热更安装前 ABI、签名与自定义能力门禁策略（允许单测注入公钥环、能力白名单与 ABI 版本）。 */
data class HotfixInstallPolicy(
    val currentAgentAbiRev: Long = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
    val supportedCustomActions: Set<String> = HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS,
    val supportedCustomRecognitions: Set<String> = HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS,
    val requireArchiveSha256: Boolean = false,
    val maxEntries: Int = ZipSafety.DEFAULT_MAX_ENTRIES,
    val maxTotalBytes: Long = HotfixConstants.DEFAULT_MAX_HOTFIX_BYTES,
    val trustedPublicKeysSpec: String = BuildConfig.HOTFIX_ED25519_PUBLIC_KEYS,
)

/**
 * 当前版本 C++ Agent（`agent/src/maa_agent_actions.cpp` 与自定义识别器注册表）已注册的自定义能力白名单。
 *
 * 热更包声明 `required_custom_actions` / `required_custom_recognitions` 时必须在集合内，
 * 避免新版脚本引用尚未编译进当前 APK 的原生算子导致运行期全部节点失败。
 */
object HotfixRuntimeCapabilities {
    val DEFAULT_SUPPORTED_CUSTOM_ACTIONS: Set<String> = setOf(
        "PetitStartGame",
        "PetitClaimMail",
        "PetitClaimEvents",
        "PetitClaimFootprints",
        "PetitClaimEncyclopedia",
        "PetitAlbumSync",
        "PetitClaimBazaarDaily",
        "PetitExtendedDaily",
        "PetitVisitStarCode",
        "PetitRedeemCodes",
        "PetitOpenMeteors",
        "PetitDailyFriendChat",
        "PetitDailyNeighbor",
        "PetitNeighborPreferenceScan",
        "PetitBackpackScan",
        "PetitFurnitureDyeing",
        "PetitNpcChat",
        "PetitFixedFishing",
        "PetitCoastalFishing",
        "PetitRiverFishing",
        "PetitInlandLakeFishing",
        "PetitBazaarBridgeFishing",
        "PetitSixPondFishing",
        "PetitCoastalPickup",
        "PetitExplorationAssist",
        "PetitAutoCooking",
        "PetitValueCook",
        "PetitCookingInventoryScan",
        "PetitCookingRecipeScan",
        "PetitRecipeExplore",
        "PetitAssistCrafting",
        "PetitCraftQueue",
        "PetitShopBulkBuy",
        "PetitShopItemScan",
        "PetitGlenSellDailyFish",
        "PetitGlenSellDishes",
        "PetitPortableApplianceDeploy",
        "PetitPortableApplianceStow",
        "PetitStaminaResupply",
        "PetitAutoPickup",
        "PetitAutoBugCatch",
        "PetitAutoTongs",
        "PetitAutoRhythm",
        "PetitRhythmChallenge",
        "PetitMusicPlay",
        "PetitAutoReel",
        "PetitAutoEat",
        "PetitAutoDialogue",
        "PetitAutoNavigate",
        "PetitAutoRecovery",
        "PetitInspectUI",
        "PetitIslandMapInit",
        "PetitIslandMapUpdate",
        "PetitIslandHdStitch",
        "PetitAutoWoodcutting",
        "PetitWoodcutPickup",
        "PetitAutoFlowerPicking",
        "PetitPlanetBlueprintBuild",
        "PetitCustomSequence",
        "maapetit.flower_placement",
        "PetitGuardInterruptAction",
        "PetitMaskedInputAction",
    )

    val DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS: Set<String> = setOf(
        "PetitSafeClaimButtonReco",
        "PetitGiftBadgeReco",
        "PetitMeteorItemReco",
    )
}
