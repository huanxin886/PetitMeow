package com.aliothmoon.maafw.gallery

import java.io.File

/** 本地相册截图来源分类（对齐本仓 `radiant_screenshot.cpp` 与上游 #1597/#1588）。 */
enum class GalleryCategory {
    RADIANT_FISH,
    MIRACLE_FEAST,
}

/** 本地相册时间筛选维度。 */
enum class GalleryTimeFilter {
    ALL,
    TODAY,
    LAST_7_DAYS,
    LAST_30_DAYS,
}

/** 本地相册排序方式。 */
enum class GallerySortMode {
    NEWEST_FIRST,
    OLDEST_FIRST,
    SIZE_DESC,
}

/** 单张已通过 canonical 路径安全校验的本地截图条目。 */
data class LocalScreenshotItem(
    val canonicalPath: String,
    val file: File,
    val fileName: String,
    val category: GalleryCategory,
    val modeTag: String,
    val speciesHint: String,
    val capturedAtMs: Long,
    val dayKey: String,
    val fileSizeBytes: Long,
    val sourceFolderKey: String,
)

/** 单个允许扫描的根目录描述（经 canonical 解析）。 */
data class AllowedGalleryRoot(
    val key: String,
    val canonicalDir: File,
    val defaultCategory: GalleryCategory,
)

/** 本地相册组合筛选条件。 */
data class GalleryFilterState(
    val category: GalleryCategory? = null,
    val modeTag: String? = null,
    val timeFilter: GalleryTimeFilter = GalleryTimeFilter.ALL,
    val dayKeyFilter: String? = null,
    val query: String = "",
    val sortMode: GallerySortMode = GallerySortMode.NEWEST_FIRST,
)

/** 相册扫描统计摘要。 */
data class GalleryScanSummary(
    val totalCount: Int = 0,
    val radiantCount: Int = 0,
    val feastCount: Int = 0,
    val availableModes: List<String> = emptyList(),
    val availableDays: List<String> = emptyList(),
    val scannedRootCount: Int = 0,
)
