package com.aliothmoon.maafw.gallery

import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 全岛拼图边缘陆地占比摘要（与 C++ `hd_stitch_only.cpp` `manifest.json` 1:1 对齐）。 */
@Serializable
data class HdStitchBorderRatios(
    val north: Double = 0.0,
    val south: Double = 0.0,
    val west: Double = 0.0,
    val east: Double = 0.0,
)

/**
 * 全岛高清「仅拼图」本地清单（位于 `cache/islands/_stitches/<stitch_id>/manifest.json`）。
 * 仅保留分辨率、拼接质量、透明像素与 SHA-256 摘要，绝不包含明文 UID、昵称或本机绝对路径。
 */
@Serializable
data class HdStitchManifest(
    @SerialName("schema_version") val schemaVersion: Int = 1,
    @SerialName("stitch_id") val stitchId: String = "",
    val mode: String = MODE_HD_DRAG,
    @SerialName("created_at_ms") val createdAtMs: Long = 0L,
    @SerialName("image_file") val imageFile: String = DEFAULT_IMAGE_FILE_NAME,
    val width: Int = 0,
    val height: Int = 0,
    @SerialName("file_size_bytes") val fileSizeBytes: Long = 0L,
    val sha256: String = "",
    @SerialName("tile_count") val tileCount: Int = 0,
    @SerialName("stitched_count") val stitchedCount: Int = 0,
    val rows: Int = 0,
    val cols: Int = 0,
    @SerialName("south_supplement_tiles") val southSupplementTiles: Int = 0,
    @SerialName("transparent_pixels") val transparentPixels: Long = 0L,
    @SerialName("min_pair_ncc") val minPairNcc: Double = 0.0,
    @SerialName("mean_pair_ncc") val meanPairNcc: Double = 0.0,
    @SerialName("median_residual_px") val medianResidualPx: Double = 0.0,
    @SerialName("dual_uid_masked") val dualUidMasked: Boolean = false,
    val border: HdStitchBorderRatios = HdStitchBorderRatios(),
    @SerialName("cropped_border") val croppedBorder: HdStitchBorderRatios = HdStitchBorderRatios(),
) {
    companion object {
        const val MODE_HD_DRAG = "hd_drag"
        const val MODE_PLANAR_GRID = "planar_grid"
        const val DEFAULT_IMAGE_FILE_NAME = "map.png"
        const val MANIFEST_FILE_NAME = "manifest.json"
    }
}

/** 单条已通过路径穿越与完整性校验的全岛高清拼图条目。 */
data class HdStitchItem(
    val stitchId: String,
    val canonicalPath: String,
    val imageFile: File,
    val manifestFile: File,
    val manifest: HdStitchManifest,
    val mode: String,
    val width: Int,
    val height: Int,
    val fileSizeBytes: Long,
    val createdAtMs: Long,
    val dayKey: String,
    val sha256: String,
    val tileCount: Int,
    val stitchedCount: Int,
    val southSupplementTiles: Int,
    val transparentPixels: Long,
    val meanPairNcc: Double,
    val medianResidualPx: Double,
    val dualUidMasked: Boolean,
) {
    /** 批量导出时使用的独立安全 PNG 文件名（不导出 manifest.json，清单留在本机原目录）。 */
    val exportFileName: String
        get() = "island_stitch_${stitchId}.png"
}

/**
 * 全岛高清「仅拼图」相册只读扫描仓库（Open #1896）。
 *
 * 安全不变量（Fail-Closed）：
 * 1. 仅只读扫描 `<piRoot>/cache/islands/_stitches/<stitch_id>/`，绝不主动创建空目录；
 * 2. 强制拒绝符号链接、非法 `stitch_id`、`..`/路径分隔符及兄弟前缀伪造（严格带 `File.separator` 边界校验）；
 * 3. 仅展示同时具备合法 `manifest.json` 与可读非空 PNG 成图的完整条目，采集中断遗留的半成品绝不曝光。
 */
class HdStitchGalleryRepository(
    private val piRoot: File,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {

    /** 解析规范化的 `_stitches` 根目录；若解析越界或为符号链接则返回 null。 */
    fun stitchesRootOrNull(): File? {
        val canonicalBase = try {
            piRoot.canonicalFile
        } catch (err: IOException) {
            Timber.w(err, "HdStitchGallery failed to canonicalize piRoot")
            return null
        }
        val candidate = File(File(File(canonicalBase, "cache"), "islands"), STITCHES_SUBDIR)
        if (isSymbolicLinkSafe(candidate)) {
            Timber.w("HdStitchGallery rejected symlink _stitches root")
            return null
        }
        val canonicalRoot = try {
            candidate.canonicalFile
        } catch (err: IOException) {
            Timber.w(err, "HdStitchGallery failed to canonicalize _stitches root")
            return null
        }
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalRoot, canonicalBase)) {
            Timber.w("HdStitchGallery rejected escaped _stitches root")
            return null
        }
        return canonicalRoot
    }

    /** 只读扫描全部完整落盘的全岛高清拼图，按创建时间倒序排列。 */
    fun scanAll(): List<HdStitchItem> {
        val root = stitchesRootOrNull() ?: return emptyList()
        if (!root.exists() || !root.isDirectory) return emptyList()
        if (isSymbolicLinkSafe(root)) return emptyList()

        val dirs = root.listFiles() ?: return emptyList()
        val dedup = LinkedHashMap<String, HdStitchItem>()

        for (child in dirs) {
            val stitchId = child.name
            if (!isSafeStitchId(stitchId)) {
                Timber.w("HdStitchGallery skipped unsafe stitch dir name: %s", stitchId)
                continue
            }
            if (isSymbolicLinkSafe(child)) {
                Timber.w("HdStitchGallery skipped symlink stitch dir: %s", stitchId)
                continue
            }
            val canonicalDir = try {
                child.canonicalFile
            } catch (err: IOException) {
                Timber.w(err, "HdStitchGallery failed to canonicalize stitch dir: %s", stitchId)
                continue
            }
            if (!canonicalDir.isDirectory ||
                !LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalDir, root)
            ) {
                continue
            }

            val item = loadValidatedStitchDir(canonicalDir, root, stitchId) ?: continue
            dedup.putIfAbsent(item.canonicalPath, item)
        }

        return dedup.values.sortedWith(
            compareByDescending<HdStitchItem> { it.createdAtMs }
                .thenByDescending { it.stitchId },
        )
    }

    /** 大图 1:1 预览、系统分享或批量导出前复检目标 PNG 仍严格位于 `_stitches` 目录内且非符号链接。 */
    fun validateContainedImageFile(targetFile: File): Result<File> {
        val root = stitchesRootOrNull()
            ?: return Result.failure(SecurityException("Unable to resolve safe stitches root"))
        if (!targetFile.exists()) {
            return Result.failure(IOException("Stitch image file does not exist"))
        }
        if (isSymbolicLinkSafe(targetFile)) {
            return Result.failure(SecurityException("Refused symbolic link stitch image"))
        }
        if (!targetFile.isFile || !targetFile.name.lowercase(Locale.ROOT).endsWith(".png")) {
            return Result.failure(SecurityException("Target is not a valid PNG stitch image"))
        }
        val canonicalTarget = try {
            targetFile.canonicalFile
        } catch (err: IOException) {
            return Result.failure(err)
        }
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalTarget, root)) {
            return Result.failure(SecurityException("Refused stitch image path outside _stitches root"))
        }
        if (canonicalTarget.length() <= 0L) {
            return Result.failure(IOException("Stitch image file is empty"))
        }
        return Result.success(canonicalTarget)
    }

    /** 校验落盘 PNG 的 SHA-256 与清单摘要是否一致。 */
    fun verifyIntegrity(item: HdStitchItem): Boolean {
        val expected = item.sha256.trim().lowercase(Locale.ROOT)
        if (expected.length != 64) return false
        val safeImage = validateContainedImageFile(item.imageFile).getOrNull() ?: return false
        val actual = runCatching { sha256Hex(safeImage) }.getOrNull() ?: return false
        return actual.equals(expected, ignoreCase = true)
    }

    /**
     * 安全删除单条全岛拼图产物：仅删除受校验 `<stitch_id>` 目录内的 PNG 与 `manifest.json` 及其空目录，
     * 绝不跟随符号链接，也绝不影响同级 `cache/islands/<island_id>/` 地形导航缓存。
     */
    fun deleteStitchSafely(item: HdStitchItem): Result<Unit> {
        val root = stitchesRootOrNull()
            ?: return Result.failure(SecurityException("Unable to resolve safe stitches root"))
        if (!isSafeStitchId(item.stitchId)) {
            return Result.failure(SecurityException("Refused unsafe stitchId for deletion"))
        }
        val validImg = validateContainedImageFile(item.imageFile).getOrElse { return Result.failure(it) }
        val stitchDir = validImg.parentFile
            ?: return Result.failure(SecurityException("Invalid stitch parent directory"))
        if (isSymbolicLinkSafe(stitchDir)) {
            return Result.failure(SecurityException("Refused symbolic link stitch directory"))
        }
        val canonicalDir = try {
            stitchDir.canonicalFile
        } catch (err: IOException) {
            return Result.failure(err)
        }
        if (canonicalDir == root ||
            !LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalDir, root)
        ) {
            return Result.failure(SecurityException("Refused stitch directory outside _stitches root"))
        }
        return try {
            val imgDeleted = !validImg.exists() || validImg.delete()
            val manifestFile = File(canonicalDir, HdStitchManifest.MANIFEST_FILE_NAME)
            val manifestDeleted = if (manifestFile.exists() && !isSymbolicLinkSafe(manifestFile)) {
                manifestFile.delete()
            } else {
                true
            }
            if (canonicalDir.listFiles().orEmpty().isEmpty()) {
                canonicalDir.delete()
            }
            if (!imgDeleted || !manifestDeleted) {
                Result.failure(IOException("Failed to remove stitch files for ${item.stitchId}"))
            } else {
                Result.success(Unit)
            }
        } catch (err: Exception) {
            Result.failure(err)
        }
    }

    private fun loadValidatedStitchDir(
        canonicalDir: File,
        canonicalRoot: File,
        stitchId: String,
    ): HdStitchItem? {
        val manifestFile = File(canonicalDir, HdStitchManifest.MANIFEST_FILE_NAME)
        if (!manifestFile.exists() || !manifestFile.isFile || isSymbolicLinkSafe(manifestFile)) {
            return null
        }
        val canonicalManifest = runCatching { manifestFile.canonicalFile }.getOrNull() ?: return null
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalManifest, canonicalDir)) {
            return null
        }
        if (canonicalManifest.length() <= 0L || canonicalManifest.length() > MAX_MANIFEST_BYTES) {
            Timber.w("HdStitchGallery skipped oversized or empty manifest for %s", stitchId)
            return null
        }

        val manifest = runCatching {
            ManifestJson.decodeFromString<HdStitchManifest>(canonicalManifest.readText(Charsets.UTF_8))
        }.getOrElse { err ->
            Timber.w(err, "HdStitchGallery failed to parse manifest for %s", stitchId)
            return null
        }

        val imageFileName = manifest.imageFile.ifBlank { HdStitchManifest.DEFAULT_IMAGE_FILE_NAME }
        if (!isSafeBarePngFileName(imageFileName)) {
            Timber.w("HdStitchGallery rejected unsafe image_file in manifest for %s", stitchId)
            return null
        }

        val imageFile = File(canonicalDir, imageFileName)
        if (!imageFile.exists() || !imageFile.isFile || isSymbolicLinkSafe(imageFile)) {
            return null
        }
        val canonicalImage = runCatching { imageFile.canonicalFile }.getOrNull() ?: return null
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalImage, canonicalDir) ||
            !LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalImage, canonicalRoot)
        ) {
            return null
        }
        val sizeBytes = canonicalImage.length()
        if (sizeBytes <= 0L) return null

        val effectiveId = manifest.stitchId.takeIf(::isSafeStitchId) ?: stitchId
        val createdAtMs = if (manifest.createdAtMs > 0L) {
            manifest.createdAtMs
        } else {
            canonicalImage.lastModified().coerceAtLeast(0L)
        }
        val dayKey = if (createdAtMs > 0L) {
            Instant.ofEpochMilli(createdAtMs)
                .atZone(zoneId)
                .toLocalDate()
                .format(DateTimeFormatter.ISO_LOCAL_DATE)
        } else {
            ""
        }

        return HdStitchItem(
            stitchId = effectiveId,
            canonicalPath = canonicalImage.path,
            imageFile = canonicalImage,
            manifestFile = canonicalManifest,
            manifest = manifest,
            mode = normalizeMode(manifest.mode),
            width = manifest.width.coerceAtLeast(0),
            height = manifest.height.coerceAtLeast(0),
            fileSizeBytes = sizeBytes,
            createdAtMs = createdAtMs,
            dayKey = dayKey,
            sha256 = manifest.sha256.trim().lowercase(Locale.ROOT),
            tileCount = manifest.tileCount.coerceAtLeast(0),
            stitchedCount = manifest.stitchedCount.coerceAtLeast(0),
            southSupplementTiles = manifest.southSupplementTiles.coerceAtLeast(0),
            transparentPixels = manifest.transparentPixels.coerceAtLeast(0L),
            meanPairNcc = if (manifest.meanPairNcc.isFinite()) manifest.meanPairNcc else 0.0,
            medianResidualPx = if (manifest.medianResidualPx.isFinite()) manifest.medianResidualPx else 0.0,
            dualUidMasked = manifest.dualUidMasked,
        )
    }

    companion object {
        const val STITCHES_SUBDIR = "_stitches"
        private const val MAX_MANIFEST_BYTES = 256L * 1024L
        private val ManifestJson = AppJson.Lenient
        private val SAFE_STITCH_ID_REGEX = Regex("^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$")
        private val SAFE_BARE_PNG_REGEX = Regex("^[A-Za-z0-9][A-Za-z0-9._-]{0,120}\\.png$", RegexOption.IGNORE_CASE)

        /** 校验 stitch_id 仅由安全 ASCII 字符组成，拒绝 `..`、斜杠、隐藏点名与控制字符。 */
        fun isSafeStitchId(id: String?): Boolean =
            id != null && SAFE_STITCH_ID_REGEX.matches(id)

        /** 校验清单中引用的图片文件名仅为单层安全 PNG 文件名，杜绝路径穿越。 */
        fun isSafeBarePngFileName(name: String?): Boolean =
            name != null &&
                !name.contains("..") &&
                SAFE_BARE_PNG_REGEX.matches(name)

        private fun normalizeMode(raw: String): String = when (raw.trim().lowercase(Locale.ROOT)) {
            HdStitchManifest.MODE_PLANAR_GRID -> HdStitchManifest.MODE_PLANAR_GRID
            HdStitchManifest.MODE_HD_DRAG -> HdStitchManifest.MODE_HD_DRAG
            else -> HdStitchManifest.MODE_HD_DRAG
        }

        private fun isSymbolicLinkSafe(file: File): Boolean =
            runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(true)
    }
}
