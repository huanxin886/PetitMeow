package com.aliothmoon.maafw.stats

import java.util.Base64
import kotlinx.serialization.Serializable

/** 图鉴同步断点（用于中断后续传，避免从头重复翻页）。 */
@Serializable
data class AlbumSyncCheckpoint(
    val category: String = "fish",
    val pageIndex: Int = 0,
    val collectedInRun: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
)

/** 万象收藏非生物大类（植物/家具/服饰/菜肴/杂物）下的单个子分类同步记录。 */
@Serializable
data class AlbumSubCategoryRecord(
    val subName: String,
    val collected: Int = 0,
    val total: Int = 0,
    val unlockedNames: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
)

/** 万象收藏非生物大类同步汇总（按子分类归档，支持套组总览与单品子分类共存）。 */
@Serializable
data class AlbumMajorCategoryRecord(
    val major: String,
    val subCategories: Map<String, AlbumSubCategoryRecord> = emptyMap(),
    val updatedAtMs: Long = 0L,
) {
    /** 优先采用「套组/套装」总览或单品子分类之和，避免套组/套装与单品重复累计。 */
    fun summaryProgress(): Pair<Int, Int> {
        val overview = subCategories.values.firstOrNull { isOverviewSubName(it.subName) }
        val detailSubs = subCategories.values.filterNot { isOverviewSubName(it.subName) }
        val detailCollected = detailSubs.sumOf { sub ->
            if (sub.total > 0) {
                sub.collected.coerceIn(0, sub.total)
            } else {
                maxOf(sub.collected.coerceAtLeast(0), sub.unlockedNames.size)
            }
        }
        val detailTotal = detailSubs.sumOf { sub ->
            if (sub.total > 0) {
                sub.total
            } else {
                maxOf(sub.collected.coerceAtLeast(0), sub.unlockedNames.size)
            }
        }
        if (overview != null && overview.total > 0) {
            return maxOf(overview.collected.coerceIn(0, overview.total), detailCollected) to
                maxOf(overview.total, detailTotal)
        }
        return detailCollected to detailTotal
    }

    fun allUnlockedNames(): List<String> = subCategories.values
        .flatMap { it.unlockedNames }
        .distinct()

    companion object {
        /** 判断子分类是否为「套组/套装」总览页，供统计汇总与 UI 子分类列表共用。 */
        fun isOverviewSubName(subName: String): Boolean =
            subName.contains("套组") || subName.contains("套組") ||
                subName.contains("套装") || subName.contains("套裝")
    }
}

/**
 * 单格裁剪 JPEG 与 Base64 安全校验器（对齐上游 PR #1917）：
 * - 使用 `java.util.Base64`（minSdk=28 原生支持），确保纯 JVM 单测稳定运行；
 * - 解码前先检查 Base64 字符上限防大载荷 OOM，解码后严格校验 JPEG SOI(`FF D8 FF`) / EOI(`FF D9`) 魔数与字节上限；
 * - 拒绝整屏尺寸与疑似含 9 位明文 UID 的异常文本载荷。
 */
object AlbumCropValidator {
    const val MAX_CROPS_PER_TAB = 32
    const val MIN_JPEG_BYTES = 16
    const val MAX_JPEG_BYTES = 24 * 1024
    const val MAX_BASE64_CHARS = 34_000
    const val MAX_CROP_DIMENSION = 256

    private val NINE_DIGIT_UID_REGEX = Regex("\\d{9,}")

    fun validateJpegBytes(bytes: ByteArray): Boolean {
        if (bytes.size < MIN_JPEG_BYTES || bytes.size > MAX_JPEG_BYTES) return false
        if (bytes[0] != 0xFF.toByte() || bytes[1] != 0xD8.toByte() || bytes[2] != 0xFF.toByte()) {
            return false
        }
        if (bytes[bytes.size - 2] != 0xFF.toByte() || bytes[bytes.size - 1] != 0xD9.toByte()) {
            return false
        }
        return true
    }

    fun validateAndDecodeJpegBase64(base64: String): ByteArray? {
        val trimmed = base64.trim()
        if (trimmed.isEmpty() || trimmed.length > MAX_BASE64_CHARS) return null
        val decoded = try {
            Base64.getDecoder().decode(trimmed)
        } catch (_: IllegalArgumentException) {
            return null
        }
        return if (validateJpegBytes(decoded)) decoded else null
    }

    fun isValidJpegBase64(base64: String): Boolean = validateAndDecodeJpegBase64(base64) != null

    fun isValidCropDimensions(width: Int, height: Int): Boolean {
        if (width == 0 && height == 0) return true
        return width in 8..MAX_CROP_DIMENSION && height in 8..MAX_CROP_DIMENSION
    }

    fun containsPlainNineDigitUid(text: String): Boolean = NINE_DIGIT_UID_REGEX.containsMatchIn(text)
}

/** 万象收藏同步产出的单格原图纠错条目（每页签最多保留 32 张，随最近一次同步报告重放）。 */
@Serializable
data class AlbumReviewCropRecord(
    val id: String,
    val tab: String,
    val rawText: String,
    val suggestedName: String = "",
    val guessed: Boolean = false,
    val lowConfidence: Boolean = false,
    val hasMaxBadge: Boolean = false,
    val width: Int = 0,
    val height: Int = 0,
    val jpegBase64: String,
    val prefilledHistoryName: String? = null,
    val requiresMaxReview: Boolean = false,
    val capturedAtMs: Long = 0L,
)

/** 最近一次万象收藏同步的焕彩增量、按数跳过提醒与待核对单格数摘要。 */
@Serializable
data class AlbumLastSyncSummary(
    val syncedAtMs: Long = 0L,
    val addedCollectedCount: Int = 0,
    val addedRadiantCount: Int = 0,
    val skippedTabs: List<String> = emptyList(),
    val pendingReviewCropCount: Int = 0,
    val pendingMaxReviewCount: Int = 0,
)

/** 取消已收集生物时的焕彩保护判定结果（对齐上游 PR #1898 + #1917）。 */
sealed interface AlbumUncollectGuardResult {
    data class Applied(val removedCount: Int) : AlbumUncollectGuardResult
    data class BlockedByRadiant(val protectedSpeciesIds: Set<String>) : AlbumUncollectGuardResult
}

/** 对照单格原图更正名称的校验与落盘结果（对齐上游 PR #1917）。 */
sealed interface AlbumCropCorrectionResult {
    data class Applied(
        val speciesId: String,
        val speciesName: String,
        val addedCollected: Boolean,
        val addedRadiant: Boolean,
        val historySaved: Boolean,
    ) : AlbumCropCorrectionResult

    data object Skipped : AlbumCropCorrectionResult
    data class NotFound(val inputName: String) : AlbumCropCorrectionResult
    data class DuplicateInBatch(val speciesId: String, val speciesName: String) : AlbumCropCorrectionResult
    data object CropNotFound : AlbumCropCorrectionResult

    /** 历史纠错遇原图 MAX 时必须由用户显式复核确认后才能补记焕彩。 */
    data class RequiresMaxReviewConfirmation(
        val cropId: String,
        val prefilledName: String,
        val speciesId: String,
    ) : AlbumCropCorrectionResult
}

/**
 * 图鉴收集进度持久化文件（对齐上游 #717 存储格式，按物种 ID 集合落盘，
 * 并与 #748 游戏图鉴视图共享同一份收集态，同时扩展存储生物焕彩与万象收藏其他大类同步进度）。
 */
@Serializable
data class AlbumProgressFile(
    val schemaVersion: Int = 1,
    val updatedAtMs: Long = 0L,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val collectedIds: List<String> = emptyList(),
    val radiantSpeciesIds: List<String> = emptyList(),
    val checkpoint: AlbumSyncCheckpoint? = null,
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
)

enum class AlbumCollectionFilter {
    ALL,
    UNCOLLECTED,
    COLLECTED,
}

enum class AlbumRadiantFilter {
    ALL,
    RADIANT,
    NON_RADIANT,
}

/** 单个游戏图鉴槽位（筛选时始终保留原始 1-based 槽位编号）。 */
data class AlbumHandbookSlot(
    val species: HarvestSpeciesSpec,
    val slotNumber: Int,
    val collected: Boolean,
    val radiant: Boolean = false,
)

/** 单个图鉴套分组（筛选时始终保留完整分组进度 collectedInSet / totalInSet）。 */
data class AlbumHandbookGroup(
    val set: HarvestSetSpec,
    val kind: HarvestKind,
    val totalInSet: Int,
    val collectedInSet: Int,
    val visibleSlots: List<AlbumHandbookSlot>,
    val radiantInSet: Int = 0,
)

data class AlbumKindProgress(
    val kind: HarvestKind,
    val collected: Int,
    val total: Int,
    val radiant: Int = 0,
)

data class AlbumProgressSnapshot(
    val totalSpecies: Int = 0,
    val collectedCount: Int = 0,
    val collectedIds: Set<String> = emptySet(),
    val radiantCount: Int = 0,
    val radiantSpeciesIds: Set<String> = emptySet(),
    val radiantGlowEnabled: Boolean = true,
    val byKind: List<AlbumKindProgress> = emptyList(),
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
    val checkpoint: AlbumSyncCheckpoint? = null,
    val recentReviewCrops: List<AlbumReviewCropRecord> = emptyList(),
    val ocrCorrections: Map<String, String> = emptyMap(),
    val lastSyncSummary: AlbumLastSyncSummary? = null,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val updatedAtMs: Long = 0L,
) {
    companion object {
        val EMPTY = AlbumProgressSnapshot()
    }
}

data class AlbumSyncApplyResult(
    val matchedCount: Int,
    val addedCount: Int,
    val removedCount: Int,
    val unmatchedNames: List<String>,
    val addedRadiantCount: Int = 0,
)
