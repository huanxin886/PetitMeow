package com.aliothmoon.maafw.stats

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
 * 图鉴收集进度持久化文件（对齐上游 #717 存储格式，按物种 ID 集合落盘，
 * 并与 #748 游戏图鉴视图共享同一份收集态，同时扩展存储万象收藏其他大类同步进度）。
 */
@Serializable
data class AlbumProgressFile(
    val schemaVersion: Int = 1,
    val updatedAtMs: Long = 0L,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val collectedIds: List<String> = emptyList(),
    val checkpoint: AlbumSyncCheckpoint? = null,
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
)

enum class AlbumCollectionFilter {
    ALL,
    UNCOLLECTED,
    COLLECTED,
}

/** 单个游戏图鉴槽位（筛选时始终保留原始 1-based 槽位编号）。 */
data class AlbumHandbookSlot(
    val species: HarvestSpeciesSpec,
    val slotNumber: Int,
    val collected: Boolean,
)

/** 单个图鉴套分组（筛选时始终保留完整分组进度 collectedInSet / totalInSet）。 */
data class AlbumHandbookGroup(
    val set: HarvestSetSpec,
    val kind: HarvestKind,
    val totalInSet: Int,
    val collectedInSet: Int,
    val visibleSlots: List<AlbumHandbookSlot>,
)

data class AlbumKindProgress(
    val kind: HarvestKind,
    val collected: Int,
    val total: Int,
)

data class AlbumProgressSnapshot(
    val totalSpecies: Int = 0,
    val collectedCount: Int = 0,
    val collectedIds: Set<String> = emptySet(),
    val byKind: List<AlbumKindProgress> = emptyList(),
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
    val checkpoint: AlbumSyncCheckpoint? = null,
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
)
