package com.aliothmoon.maafw.gallery

import com.aliothmoon.maafw.stats.serverGameDate
import timber.log.Timber
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.time.Instant
import java.time.LocalDate
import java.time.LocalDateTime
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/**
 * 本地焕彩鱼获与奇迹盛宴截图相册只读扫描与安全管理仓库（语义移植 #1597/#1588）。
 *
 * 安全不变量（Fail-Closed）：
 * 1. 所有允许扫描的根目录必须由合法基准目录（`piRoot`）与受校验相对子目录解析得到，拒绝 `..`、控制字符、UNC 与系统敏感路径；
 * 2. 扫描、大图预览、系统分享与安全删除前均强制校验 `canonicalFile` 位于允许根目录边界内（严格带 `File.separator` 前缀判定），
 *    并拒绝符号链接逃逸；
 * 3. 兼容本仓 `radiant_screenshot.cpp` 当前默认目录（`overrides/fishing_screenshots`、`overrides/cooking_screenshots/miracle_feast`）
 *    以及上游 #1588 迁移后的 `screenshots/fishing`、`screenshots/cooking/miracle_feast` 等新目录，按 canonicalPath 自动去重。
 */
class LocalScreenshotGalleryRepository(
    private val piRoot: File,
    private val extraRelativeSubdirs: List<Pair<String, GalleryCategory>> = emptyList(),
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {

    fun allowedRoots(): List<AllowedGalleryRoot> =
        resolveAllowedRoots(piRoot = piRoot, extraRelativeSubdirs = extraRelativeSubdirs)

    /** 只读扫描全部已存在的合法截图目录（绝不主动创建空目录），按 canonicalPath 严格去重。 */
    fun scanAll(): List<LocalScreenshotItem> {
        val roots = allowedRoots()
        val dedupByCanonical = LinkedHashMap<String, LocalScreenshotItem>()

        for (root in roots) {
            val dir = root.canonicalDir
            if (!dir.exists() || !dir.isDirectory) continue
            if (isSymbolicLinkSafe(dir)) {
                Timber.w("LocalGallery skipped symlink root: %s", dir.path)
                continue
            }
            scanDirectoryRecursive(
                currentDir = dir,
                root = root,
                depth = 0,
                out = dedupByCanonical,
            )
        }
        return dedupByCanonical.values.sortedWith(
            compareByDescending<LocalScreenshotItem> { it.capturedAtMs }
                .thenByDescending { it.fileName },
        )
    }

    fun buildSummary(items: List<LocalScreenshotItem>): GalleryScanSummary {
        var radiant = 0
        var feast = 0
        val modes = LinkedHashSet<String>()
        val days = LinkedHashSet<String>()
        for (item in items) {
            when (item.category) {
                GalleryCategory.RADIANT_FISH -> radiant += 1
                GalleryCategory.MIRACLE_FEAST -> feast += 1
            }
            if (item.modeTag.isNotBlank()) modes.add(item.modeTag)
            if (item.dayKey.isNotBlank()) days.add(item.dayKey)
        }
        return GalleryScanSummary(
            totalCount = items.size,
            radiantCount = radiant,
            feastCount = feast,
            availableModes = modes.sorted(),
            availableDays = days.sortedDescending(),
            scannedRootCount = allowedRoots().count { it.canonicalDir.isDirectory },
        )
    }

    fun filterItems(
        items: List<LocalScreenshotItem>,
        filter: GalleryFilterState,
        nowMs: Long = System.currentTimeMillis(),
    ): List<LocalScreenshotItem> {
        val today = serverGameDate(nowMs, zoneId)
        val queryLower = filter.query.trim().lowercase()

        val matched = items.filter { item ->
            if (filter.category != null && item.category != filter.category) return@filter false
            if (!filter.modeTag.isNullOrBlank() && !item.modeTag.equals(filter.modeTag, ignoreCase = true)) {
                return@filter false
            }
            if (!filter.dayKeyFilter.isNullOrBlank() && item.dayKey != filter.dayKeyFilter) {
                return@filter false
            }
            if (!matchesTimeFilter(item.dayKey, filter.timeFilter, today)) {
                return@filter false
            }
            if (queryLower.isNotEmpty()) {
                val hitSpecies = queryLower in item.speciesHint.lowercase()
                val hitName = queryLower in item.fileName.lowercase()
                val hitMode = queryLower in item.modeTag.lowercase()
                val hitDay = queryLower in item.dayKey.lowercase()
                if (!hitSpecies && !hitName && !hitMode && !hitDay) return@filter false
            }
            true
        }

        return when (filter.sortMode) {
            GallerySortMode.NEWEST_FIRST -> matched.sortedWith(
                compareByDescending<LocalScreenshotItem> { it.capturedAtMs }
                    .thenByDescending { it.fileName },
            )
            GallerySortMode.OLDEST_FIRST -> matched.sortedWith(
                compareBy<LocalScreenshotItem> { it.capturedAtMs }
                    .thenBy { it.fileName },
            )
            GallerySortMode.SIZE_DESC -> matched.sortedWith(
                compareByDescending<LocalScreenshotItem> { it.fileSizeBytes }
                    .thenByDescending { it.capturedAtMs },
            )
        }
    }

    /**
     * 安全删除单张本地截图：
     * 删除前二次执行 canonical 路径边界校验、符号链接校验与常规文件校验，越界路径一律拒绝。
     */
    fun deleteSafely(targetFile: File): Result<Unit> {
        val validated = validateContainedImageFile(targetFile).getOrElse { err ->
            return Result.failure(err)
        }
        return try {
            if (!validated.delete()) {
                Result.failure(IOException("Failed to delete screenshot: ${validated.name}"))
            } else {
                Result.success(Unit)
            }
        } catch (err: Exception) {
            Result.failure(err)
        }
    }

    /** 系统分享或大图解码前复检目标文件仍严格位于允许根目录内且非符号链接。 */
    fun validateShareableFile(targetFile: File): Result<File> =
        validateContainedImageFile(targetFile)

    private fun validateContainedImageFile(targetFile: File): Result<File> {
        if (!targetFile.exists()) {
            return Result.failure(IOException("Screenshot file does not exist"))
        }
        if (isSymbolicLinkSafe(targetFile)) {
            return Result.failure(SecurityException("Refused symbolic link screenshot target"))
        }
        if (!targetFile.isFile || !isSupportedImageFile(targetFile)) {
            return Result.failure(SecurityException("Target is not a supported screenshot image file"))
        }
        val canonicalTarget = try {
            targetFile.canonicalFile
        } catch (err: IOException) {
            return Result.failure(err)
        }
        val roots = allowedRoots()
        val contained = roots.any { root -> isStrictlyWithinDirectory(canonicalTarget, root.canonicalDir) }
        if (!contained) {
            return Result.failure(SecurityException("Refused screenshot path outside allowed roots"))
        }
        return Result.success(canonicalTarget)
    }

    private fun scanDirectoryRecursive(
        currentDir: File,
        root: AllowedGalleryRoot,
        depth: Int,
        out: MutableMap<String, LocalScreenshotItem>,
    ) {
        if (depth > MAX_SCAN_DEPTH) return
        val children = currentDir.listFiles() ?: return
        for (child in children) {
            if (isSymbolicLinkSafe(child)) {
                Timber.w("LocalGallery skipped symlink entry: %s", child.name)
                continue
            }
            val canonicalChild = try {
                child.canonicalFile
            } catch (err: IOException) {
                Timber.w(err, "LocalGallery canonicalize failed for %s", child.name)
                continue
            }
            if (!isStrictlyWithinDirectory(canonicalChild, root.canonicalDir)) {
                Timber.w("LocalGallery blocked escaped entry: %s", child.name)
                continue
            }
            if (canonicalChild.isDirectory) {
                scanDirectoryRecursive(
                    currentDir = canonicalChild,
                    root = root,
                    depth = depth + 1,
                    out = out,
                )
            } else if (canonicalChild.isFile && canonicalChild.canRead() && isSupportedImageFile(canonicalChild)) {
                val size = canonicalChild.length()
                if (size <= 0L) continue
                val key = canonicalChild.path
                if (key in out) continue
                val parsed = parseScreenshotMetadata(
                    file = canonicalChild,
                    defaultCategory = root.defaultCategory,
                    sourceFolderKey = root.key,
                    zoneId = zoneId,
                )
                out[key] = parsed
            }
        }
    }

    private fun matchesTimeFilter(
        dayKey: String,
        filter: GalleryTimeFilter,
        today: LocalDate,
    ): Boolean {
        if (filter == GalleryTimeFilter.ALL) return true
        val date = runCatching { LocalDate.parse(dayKey) }.getOrNull() ?: return false
        return when (filter) {
            GalleryTimeFilter.ALL -> true
            GalleryTimeFilter.TODAY -> date == today
            GalleryTimeFilter.LAST_7_DAYS -> !date.isBefore(today.minusDays(6)) && !date.isAfter(today.plusDays(1))
            GalleryTimeFilter.LAST_30_DAYS -> !date.isBefore(today.minusDays(29)) && !date.isAfter(today.plusDays(1))
        }
    }

    companion object {
        const val MAX_SCAN_DEPTH = 3

        /** 本仓 `radiant_screenshot.cpp` 与上游 #1588 迁移目录双兼容默认清单。 */
        val DEFAULT_RELATIVE_ROOTS: List<Triple<String, String, GalleryCategory>> = listOf(
            Triple("overrides_fishing", "overrides/fishing_screenshots", GalleryCategory.RADIANT_FISH),
            Triple("screenshots_fishing", "screenshots/fishing", GalleryCategory.RADIANT_FISH),
            Triple("screenshots_fishing_legacy", "screenshots/fishing_screenshots", GalleryCategory.RADIANT_FISH),
            Triple("overrides_feast", "overrides/cooking_screenshots/miracle_feast", GalleryCategory.MIRACLE_FEAST),
            Triple("overrides_cooking", "overrides/cooking_screenshots", GalleryCategory.MIRACLE_FEAST),
            Triple("screenshots_feast", "screenshots/cooking/miracle_feast", GalleryCategory.MIRACLE_FEAST),
            Triple("screenshots_feast_alt", "screenshots/miracle_feast", GalleryCategory.MIRACLE_FEAST),
        )

        private val SUPPORTED_EXTENSIONS: Set<String> = setOf("png", "jpg", "jpeg", "webp")

        private val BLOCKED_PREFIXES: List<String> = listOf(
            "/system",
            "/vendor",
            "/product",
            "/apex",
            "/proc",
            "/sys",
            "/dev",
            "/etc",
            "/bin",
            "/sbin",
            "/root",
            "/boot",
            "c:/windows",
            "c:/program files",
        )

        /** 匹配 `radiant_<mode>_YYYYMMDD-HHMMSS-mmm_<seq>[_<attempt>].<ext>`（本仓 `radiant_screenshot.cpp`）。 */
        private val NATIVE_RADIANT_REGEX = Regex(
            "^radiant_([a-z0-9_-]+)_(\\d{4})(\\d{2})(\\d{2})-(\\d{2})(\\d{2})(\\d{2})-(\\d{3})_\\d+(?:_\\d+)?\\.(?:png|jpe?g|webp)$",
            RegexOption.IGNORE_CASE,
        )

        /** 匹配带鱼种标签 `radiant_<mode>__<species>__YYYYMMDD-HHMMSS-mmm_<seq>.<ext>` 扩展格式。 */
        private val SPECIES_TAGGED_REGEX = Regex(
            "^radiant_([a-z0-9_-]+)__([^/\\\\]+?)__(\\d{4})(\\d{2})(\\d{2})-(\\d{2})(\\d{2})(\\d{2})-(\\d{3})(?:_\\d+)?\\.(?:png|jpe?g|webp)$",
            RegexOption.IGNORE_CASE,
        )

        /** 匹配上游 #1597 格式 `YYYYMMDD-HHMMSS-mmmmmm-<8hex>.<ext>`。 */
        private val UPSTREAM_STAMP_REGEX = Regex(
            "^(\\d{4})(\\d{2})(\\d{2})-(\\d{2})(\\d{2})(\\d{2})-(\\d{3})\\d{3}-[a-f0-9]{8}\\.(?:png|jpe?g|webp)$",
            RegexOption.IGNORE_CASE,
        )

        fun isSupportedImageFile(file: File): Boolean =
            file.extension.lowercase() in SUPPORTED_EXTENSIONS

        /**
         * 校验相对子目录规范（对齐 `radiant_screenshot.cpp::is_safe_radiant_screenshot_dir_spec`）：
         * 拒绝绝对路径、UNC、控制字符、通配符、`..` 分段与受限系统前缀。
         */
        fun isSafeRelativeSubdirSpec(rawSubdir: String): Boolean {
            val trimmed = rawSubdir.trim()
            if (trimmed.isEmpty() || trimmed.length > 200) return false
            if (trimmed.startsWith("/") || trimmed.startsWith("\\")) return false
            if (trimmed.length >= 2 && trimmed[1] == ':') return false
            for (ch in trimmed) {
                val code = ch.code
                if (code < 0x20 || code == 0x7F) return false
                if (ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|' || ch == ':') {
                    return false
                }
            }
            val normalized = trimmed.replace('\\', '/')
            for (segment in normalized.split('/')) {
                if (segment == "." || segment == "..") return false
            }
            val lower = normalized.lowercase().trimEnd('/')
            for (blocked in BLOCKED_PREFIXES) {
                if (lower == blocked || lower.startsWith("$blocked/")) return false
            }
            return true
        }

        /** 解析并去重全部允许的 canonical 根目录，严禁越出 [piRoot]。 */
        fun resolveAllowedRoots(
            piRoot: File,
            extraRelativeSubdirs: List<Pair<String, GalleryCategory>> = emptyList(),
        ): List<AllowedGalleryRoot> {
            val canonicalBase = try {
                piRoot.canonicalFile
            } catch (err: IOException) {
                Timber.w(err, "LocalGallery failed to canonicalize piRoot")
                return emptyList()
            }
            val seen = LinkedHashSet<String>()
            val result = ArrayList<AllowedGalleryRoot>()

            fun tryAdd(key: String, relativeSpec: String, category: GalleryCategory) {
                if (!isSafeRelativeSubdirSpec(relativeSpec)) {
                    Timber.w("LocalGallery rejected unsafe subdir spec: %s", relativeSpec)
                    return
                }
                val candidate = File(canonicalBase, relativeSpec)
                if (isSymbolicLinkSafe(candidate)) {
                    Timber.w("LocalGallery rejected symlink subdir: %s", relativeSpec)
                    return
                }
                val canonical = try {
                    candidate.canonicalFile
                } catch (err: IOException) {
                    Timber.w(err, "LocalGallery failed to canonicalize subdir: %s", relativeSpec)
                    return
                }
                if (!isStrictlyWithinDirectory(canonical, canonicalBase)) {
                    Timber.w("LocalGallery rejected escaped subdir: %s", relativeSpec)
                    return
                }
                if (seen.add(canonical.path)) {
                    result.add(
                        AllowedGalleryRoot(
                            key = key,
                            canonicalDir = canonical,
                            defaultCategory = category,
                        ),
                    )
                }
            }

            for ((key, rel, cat) in DEFAULT_RELATIVE_ROOTS) {
                tryAdd(key, rel, cat)
            }
            extraRelativeSubdirs.forEachIndexed { idx, (rel, cat) ->
                tryAdd("custom_$idx", rel, cat)
            }
            return result
        }

        /**
         * 严格目录包含判定（防 `/dir` 误放行 `/dir_evil` 兄弟前缀漏洞）。
         */
        fun isStrictlyWithinDirectory(canonicalTarget: File, canonicalRoot: File): Boolean {
            val rootPath = canonicalRoot.path
            val targetPath = canonicalTarget.path
            if (targetPath == rootPath) return true
            val prefix = if (rootPath.endsWith(File.separator)) rootPath else rootPath + File.separator
            return targetPath.startsWith(prefix)
        }

        fun parseScreenshotMetadata(
            file: File,
            defaultCategory: GalleryCategory,
            sourceFolderKey: String,
            zoneId: ZoneId = ZoneId.systemDefault(),
        ): LocalScreenshotItem {
            val name = file.name
            var modeTag = ""
            var speciesHint = ""
            var parsedTimeMs: Long? = null

            val speciesMatch = SPECIES_TAGGED_REGEX.matchEntire(name)
            if (speciesMatch != null) {
                modeTag = speciesMatch.groupValues[1].lowercase()
                speciesHint = speciesMatch.groupValues[2].trim()
                parsedTimeMs = parseLocalEpochMs(
                    year = speciesMatch.groupValues[3],
                    month = speciesMatch.groupValues[4],
                    day = speciesMatch.groupValues[5],
                    hour = speciesMatch.groupValues[6],
                    minute = speciesMatch.groupValues[7],
                    second = speciesMatch.groupValues[8],
                    millis = speciesMatch.groupValues[9],
                    zoneId = zoneId,
                )
            } else {
                val nativeMatch = NATIVE_RADIANT_REGEX.matchEntire(name)
                if (nativeMatch != null) {
                    modeTag = nativeMatch.groupValues[1].lowercase()
                    parsedTimeMs = parseLocalEpochMs(
                        year = nativeMatch.groupValues[2],
                        month = nativeMatch.groupValues[3],
                        day = nativeMatch.groupValues[4],
                        hour = nativeMatch.groupValues[5],
                        minute = nativeMatch.groupValues[6],
                        second = nativeMatch.groupValues[7],
                        millis = nativeMatch.groupValues[8],
                        zoneId = zoneId,
                    )
                } else {
                    val upstreamMatch = UPSTREAM_STAMP_REGEX.matchEntire(name)
                    if (upstreamMatch != null) {
                        modeTag = if (defaultCategory == GalleryCategory.MIRACLE_FEAST) "miracle_feast" else "catch"
                        parsedTimeMs = parseLocalEpochMs(
                            year = upstreamMatch.groupValues[1],
                            month = upstreamMatch.groupValues[2],
                            day = upstreamMatch.groupValues[3],
                            hour = upstreamMatch.groupValues[4],
                            minute = upstreamMatch.groupValues[5],
                            second = upstreamMatch.groupValues[6],
                            millis = upstreamMatch.groupValues[7],
                            zoneId = zoneId,
                        )
                    }
                }
            }

            val resolvedCategory = when {
                modeTag == "miracle_feast" -> GalleryCategory.MIRACLE_FEAST
                defaultCategory == GalleryCategory.MIRACLE_FEAST -> GalleryCategory.MIRACLE_FEAST
                else -> GalleryCategory.RADIANT_FISH
            }
            if (modeTag.isBlank()) {
                modeTag = if (resolvedCategory == GalleryCategory.MIRACLE_FEAST) "miracle_feast" else "catch"
            }

            val capturedAtMs = parsedTimeMs ?: file.lastModified().coerceAtLeast(0L)
            val dayKey = if (capturedAtMs > 0L) {
                Instant.ofEpochMilli(capturedAtMs)
                    .atZone(zoneId)
                    .toLocalDate()
                    .format(DateTimeFormatter.ISO_LOCAL_DATE)
            } else {
                ""
            }

            return LocalScreenshotItem(
                canonicalPath = file.path,
                file = file,
                fileName = name,
                category = resolvedCategory,
                modeTag = modeTag,
                speciesHint = speciesHint,
                capturedAtMs = capturedAtMs,
                dayKey = dayKey,
                fileSizeBytes = file.length().coerceAtLeast(0L),
                sourceFolderKey = sourceFolderKey,
            )
        }

        private fun parseLocalEpochMs(
            year: String,
            month: String,
            day: String,
            hour: String,
            minute: String,
            second: String,
            millis: String,
            zoneId: ZoneId,
        ): Long? = runCatching {
            val dt = LocalDateTime.of(
                year.toInt(),
                month.toInt(),
                day.toInt(),
                hour.toInt(),
                minute.toInt(),
                second.toInt(),
                millis.toInt() * 1_000_000,
            )
            dt.atZone(zoneId).toInstant().toEpochMilli()
        }.getOrNull()

        private fun isSymbolicLinkSafe(file: File): Boolean =
            runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(true)
    }
}
