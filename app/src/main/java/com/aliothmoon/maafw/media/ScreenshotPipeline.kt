package com.aliothmoon.maafw.media

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.constant.AppPaths
import io.github.huanxin886.petitmeow.core.media.UidMaskSpec
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.File
import kotlin.math.max
import kotlin.math.roundToInt

/**
 * 统一截图处理分场景预设：集中收口诊断失败截图、遥测优化采样图与通知完成附图的长边、体积与脱敏契约。
 */
enum class ScreenshotProfile(
    val maxLongSidePx: Int,
    val maxBytes: Int,
    val qualitySteps: IntArray,
    val emergencyQualitySteps: IntArray,
    val defaultMaskUid: Boolean,
    val failClosedOnMaskError: Boolean,
) {
    /** 本地离线诊断报告、错误快照导出与 Sentry 失败单图附件：严格 UID 涂黑 fail-closed，上限 250 KiB。 */
    DIAGNOSTIC_FAILURE(
        maxLongSidePx = 1280,
        maxBytes = 250 * 1024,
        qualitySteps = intArrayOf(82, 68, 52),
        emergencyQualitySteps = intArrayOf(40, 30),
        defaultMaskUid = true,
        failClosedOnMaskError = true,
    ),

    /** 运行期二级优化采样直传：最长边 <= 960px、阶梯画质 78->66->54->42、目标 <= 112 KiB、强制 UID 涂黑。 */
    TELEMETRY_OPTIMIZE(
        maxLongSidePx = 960,
        maxBytes = 112 * 1024,
        qualitySteps = intArrayOf(78, 66, 54, 42),
        emergencyQualitySteps = intArrayOf(36, 30),
        defaultMaskUid = true,
        failClosedOnMaskError = true,
    ),

    /** 通知完成附图：最长边 <= 1280px、上限 512 KiB；是否涂黑由用户开关决定，开启时 fail-closed 绝不外发原图。 */
    NOTIFICATION_ATTACHMENT(
        maxLongSidePx = 1280,
        maxBytes = 512 * 1024,
        qualitySteps = intArrayOf(84, 72, 60, 48),
        emergencyQualitySteps = intArrayOf(38, 28),
        defaultMaskUid = true,
        failClosedOnMaskError = true,
    ),
}

/** 过期临时截图缓存清理配额策略。 */
data class ScreenshotCleanupPolicy(
    val maxFiles: Int = DEFAULT_MAX_CACHE_FILES,
    val maxTotalBytes: Long = DEFAULT_MAX_CACHE_BYTES,
    val maxAgeMs: Long = DEFAULT_MAX_CACHE_AGE_MS,
    val tmpMaxAgeMs: Long = DEFAULT_TMP_MAX_AGE_MS,
) {
    companion object {
        const val DEFAULT_MAX_CACHE_FILES: Int = 16
        const val DEFAULT_MAX_CACHE_BYTES: Long = 8L * 1024L * 1024L
        const val DEFAULT_MAX_CACHE_AGE_MS: Long = 24L * 60L * 60L * 1000L
        const val DEFAULT_TMP_MAX_AGE_MS: Long = 10L * 60L * 1000L
    }
}

/** 临时截图缓存清理结果统计（便于观测与单测断言边界防护）。 */
data class ScreenshotCleanupReport(
    val deletedFiles: Int = 0,
    val freedBytes: Long = 0L,
    val remainingFiles: Int = 0,
    val remainingBytes: Long = 0L,
    val skippedSymlinks: Int = 0,
    val skippedUnsafeDir: Boolean = false,
)

/**
 * 全 App 统一截图处理与临时缓存清理管线：
 * - OOM 安全二次解码（`inJustDecodeBounds` + `inSampleSize` + 等比缩放 + `try/finally` `recycle()`）；
 * - 复用 [UidMasker.maskBottomRightUid]（底层 [UidMaskSpec] 单一权威几何）执行右下角 UID 涂黑，缩放后复涂黑防双线性渗漏；
 * - 阶梯画质 + 0.75x 渐进降采严格满足 `<= maxBytes`；
 * - 复用 [AtomicFileStore.writeBytesAtomic] 原子落盘，并委托 [ScreenshotCacheCleaner] 清理过期临时缓存。
 */
object ScreenshotPipeline {

    const val NOTIFICATION_CACHE_DIR_NAME = ScreenshotCacheCleaner.NOTIFICATION_CACHE_DIR_NAME

    private const val MIN_DOWNSCALE_SIDE_PX = 320
    private const val DOWNSCALE_FACTOR = 0.75
    private const val MAX_DOWNSCALE_ROUNDS = 5
    private const val MAX_DECODE_CAP_PX = 2560

    /** 计算 2 的幂次 `inSampleSize`，使采样后长边不超过 [maxSidePx]。 */
    fun computeInSampleSize(rawWidth: Int, rawHeight: Int, maxSidePx: Int): Int {
        if (rawWidth <= 0 || rawHeight <= 0) return 1
        val cap = maxSidePx.coerceAtLeast(128)
        var sample = 1
        while (max(rawWidth / sample, rawHeight / sample) > cap) {
            sample *= 2
        }
        return sample
    }

    /** 将 `(width, height)` 等比缩放到最长边不超过 [maxLongSidePx]。 */
    fun scaleDimensionsToMaxLongSide(width: Int, height: Int, maxLongSidePx: Int): Pair<Int, Int> {
        if (width <= 0 || height <= 0) return 0 to 0
        val cap = maxLongSidePx.coerceAtLeast(1)
        val longSide = max(width, height)
        if (longSide <= cap) return width to height
        val scale = cap.toDouble() / longSide.toDouble()
        return max(1, (width * scale).roundToInt()) to max(1, (height * scale).roundToInt())
    }

    /** 纯 JVM 可测的阶梯画质 + 0.75x 渐进缩放体积选择器，保证产出字节严格 `<= effectiveMaxBytes`。 */
    fun selectCompressedPayload(
        width: Int,
        height: Int,
        profile: ScreenshotProfile,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
        capInitialLongSide: Boolean = true,
        encode: (targetW: Int, targetH: Int, quality: Int) -> ByteArray?,
    ): ByteArray? {
        val capBytes = maxBytesOverride ?: profile.maxBytes
        if (width <= 0 || height <= 0 || capBytes <= 0) return null
        val targetLongSide = (maxLongSideOverride ?: profile.maxLongSidePx).coerceAtLeast(1)
        var (curW, curH) = if (capInitialLongSide) {
            scaleDimensionsToMaxLongSide(width, height, targetLongSide)
        } else {
            width to height
        }
        if (curW <= 0 || curH <= 0) return null

        for (round in 0..MAX_DOWNSCALE_ROUNDS) {
            for (q in profile.qualitySteps) {
                val bytes = encode(curW, curH, q) ?: continue
                if (bytes.isNotEmpty() && bytes.size <= capBytes) return bytes
            }
            if (minOf(curW, curH) <= MIN_DOWNSCALE_SIDE_PX) break
            val nextW = max(1, (curW * DOWNSCALE_FACTOR).roundToInt())
            val nextH = max(1, (curH * DOWNSCALE_FACTOR).roundToInt())
            if (nextW == curW && nextH == curH) break
            curW = nextW
            curH = nextH
        }
        for (q in profile.emergencyQualitySteps) {
            val bytes = encode(curW, curH, q) ?: continue
            if (bytes.isNotEmpty() && bytes.size <= capBytes) return bytes
        }
        return null
    }

    /** 纯 JVM ARGB 像素处理入口：按 [maskUid] 涂黑右下角并经 [selectCompressedPayload] 校验体积上限。 */
    fun processArgbPixelsToBytes(
        pixels: IntArray,
        width: Int,
        height: Int,
        profile: ScreenshotProfile,
        maskUid: Boolean = profile.defaultMaskUid,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
        encode: (maskedPixels: IntArray, targetW: Int, targetH: Int, quality: Int) -> ByteArray?,
    ): ByteArray? {
        if (width <= 0 || height <= 0 || pixels.size.toLong() < width.toLong() * height.toLong()) return null
        val prepared = if (maskUid) UidMaskSpec.maskArgbPixels(pixels, width, height) else pixels.copyOf()
        return selectCompressedPayload(
            width = width,
            height = height,
            profile = profile,
            maxBytesOverride = maxBytesOverride,
            maxLongSideOverride = maxLongSideOverride,
            capInitialLongSide = true,
        ) { targetW, targetH, quality ->
            encode(prepared, targetW, targetH, quality)
        }
    }

    /** OOM 安全文件解码：拒绝 symlink，先探尺寸再采样，按 [maskUid] 涂黑并在异常路径立即 recycle。 */
    fun decodeBitmapOomSafe(
        file: File,
        maxSidePx: Int = ScreenshotProfile.DIAGNOSTIC_FAILURE.maxLongSidePx,
        maskUid: Boolean = true,
    ): Bitmap? {
        if (!file.isFile || ScreenshotCacheCleaner.isSymbolicLinkSafe(file)) return null
        return decodeTwoPassOomSafe(
            maxSidePx = maxSidePx,
            maskUid = maskUid,
            sourceLabel = file.name,
            decodeWithOptions = { opts -> BitmapFactory.decodeFile(file.absolutePath, opts) },
        )
    }

    /** OOM 安全纯内存字节数组解码并按 [maskUid] 涂黑。 */
    fun decodeBytesOomSafe(
        rawBytes: ByteArray,
        maxSidePx: Int = ScreenshotProfile.TELEMETRY_OPTIMIZE.maxLongSidePx * 2,
        maskUid: Boolean = true,
    ): Bitmap? {
        if (rawBytes.isEmpty()) return null
        return decodeTwoPassOomSafe(
            maxSidePx = maxSidePx,
            maskUid = maskUid,
            sourceLabel = "bytes(${rawBytes.size})",
            decodeWithOptions = { opts -> BitmapFactory.decodeByteArray(rawBytes, 0, rawBytes.size, opts) },
        )
    }

    private fun decodeTwoPassOomSafe(
        maxSidePx: Int,
        maskUid: Boolean,
        sourceLabel: String,
        decodeWithOptions: (BitmapFactory.Options) -> Bitmap?,
    ): Bitmap? {
        val safeMax = maxSidePx.coerceIn(128, MAX_DECODE_CAP_PX)
        return runCatching {
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            decodeWithOptions(bounds)
            val rawW = bounds.outWidth
            val rawH = bounds.outHeight
            if (rawW <= 0 || rawH <= 0) return@runCatching null
            val opts = BitmapFactory.Options().apply {
                inSampleSize = computeInSampleSize(rawW, rawH, safeMax)
                inMutable = true
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
            val decoded = decodeWithOptions(opts) ?: return@runCatching null
            if (!maskUid) return@runCatching decoded
            val masked = try {
                UidMasker.maskBottomRightUid(decoded)
            } catch (err: Throwable) {
                decoded.recycle()
                throw err
            }
            if (masked !== decoded) decoded.recycle()
            masked
        }.onFailure {
            Timber.w(it, "ScreenshotPipeline: failed to decode %s", sourceLabel)
        }.getOrNull()
    }

    /**
     * 对已解码 [bitmap] 执行隐私涂黑、等比缩放（缩放后复涂黑防双线性渗漏）与阶梯 JPEG 压缩。
     * 绝不修改或回收调用方原始 [bitmap]。
     */
    fun processBitmapToJpegBytes(
        bitmap: Bitmap,
        profile: ScreenshotProfile,
        maskUid: Boolean = profile.defaultMaskUid,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
    ): ByteArray? {
        if (bitmap.width <= 0 || bitmap.height <= 0) return null
        val workingCopy = runCatching { bitmap.copy(Bitmap.Config.ARGB_8888, true) }.getOrNull() ?: return null
        val prepared = if (maskUid) {
            try {
                UidMasker.maskBottomRightUid(workingCopy)
            } catch (err: Throwable) {
                workingCopy.recycle()
                Timber.w(err, "ScreenshotPipeline: UID masking failed (fail-closed)")
                return null
            }
        } else {
            workingCopy
        }
        return try {
            compressPreparedBitmapToJpegBytes(
                prepared = prepared,
                profile = profile,
                maskUid = maskUid,
                maxBytesOverride = maxBytesOverride,
                maxLongSideOverride = maxLongSideOverride,
            )
        } finally {
            if (prepared !== workingCopy) prepared.recycle()
            workingCopy.recycle()
        }
    }

    /**
     * 原地压缩独占已就绪位图 [prepared]（由调用方负责回收 [prepared]；开启 [maskUid] 时已预先完成全尺寸涂黑），
     * 避免从文件/字节解码路径额外 `bitmap.copy()` 造成双倍峰值内存与二次涂黑；缩放后的新位图在异常时即时回收并防二次 recycle。
     */
    private fun compressPreparedBitmapToJpegBytes(
        prepared: Bitmap,
        profile: ScreenshotProfile,
        maskUid: Boolean,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
    ): ByteArray? {
        if (prepared.width <= 0 || prepared.height <= 0) return null
        val capBytes = (maxBytesOverride ?: profile.maxBytes).coerceAtLeast(1)
        var cachedScaleW = prepared.width
        var cachedScaleH = prepared.height
        var cachedScaled: Bitmap? = null
        return try {
            selectCompressedPayload(
                width = prepared.width,
                height = prepared.height,
                profile = profile,
                maxBytesOverride = capBytes,
                maxLongSideOverride = maxLongSideOverride,
                capInitialLongSide = true,
            ) { targetW, targetH, quality ->
                val target: Bitmap = if (targetW == prepared.width && targetH == prepared.height) {
                    prepared
                } else {
                    val existing = cachedScaled
                    if (existing != null && cachedScaleW == targetW && cachedScaleH == targetH) {
                        existing
                    } else {
                        existing?.recycle()
                        cachedScaled = null
                        val scaled = Bitmap.createScaledBitmap(prepared, targetW, targetH, true)
                        val next = if (maskUid) {
                            try {
                                val reMasked = UidMasker.maskBottomRightUid(scaled)
                                if (reMasked !== scaled) scaled.recycle()
                                reMasked
                            } catch (err: Throwable) {
                                scaled.recycle()
                                throw err
                            }
                        } else {
                            scaled
                        }
                        cachedScaled = next
                        cachedScaleW = targetW
                        cachedScaleH = targetH
                        next
                    }
                }
                ByteArrayOutputStream(minOf(capBytes, 64 * 1024)).use { out ->
                    if (target.compress(Bitmap.CompressFormat.JPEG, quality, out)) out.toByteArray() else null
                }
            }
        } catch (err: Throwable) {
            Timber.w(err, "ScreenshotPipeline: bitmap compression failed for profile=%s", profile.name)
            null
        } finally {
            cachedScaled?.recycle()
        }
    }

    /** OOM 安全从文件处理为合规 JPEG 字节；独占复用解码位图零二次全尺寸拷贝，开启 [maskUid] 时 fail-closed。 */
    fun processFileToJpegBytes(
        file: File,
        profile: ScreenshotProfile,
        maskUid: Boolean = profile.defaultMaskUid,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
    ): ByteArray? {
        val targetLongSide = (maxLongSideOverride ?: profile.maxLongSidePx).coerceAtLeast(MIN_DOWNSCALE_SIDE_PX)
        val decoded = decodeBitmapOomSafe(
            file = file,
            maxSidePx = minOf(targetLongSide * 2, MAX_DECODE_CAP_PX),
            maskUid = maskUid,
        ) ?: return null
        return try {
            compressPreparedBitmapToJpegBytes(decoded, profile, maskUid, maxBytesOverride, targetLongSide)
        } finally {
            decoded.recycle()
        }
    }

    /** 纯内存字节处理为合规 JPEG 字节（零磁盘原图停留、零双倍全尺寸拷贝）。 */
    fun processBytesToJpegBytes(
        rawBytes: ByteArray,
        profile: ScreenshotProfile,
        maskUid: Boolean = profile.defaultMaskUid,
        maxBytesOverride: Int? = null,
        maxLongSideOverride: Int? = null,
    ): ByteArray? {
        val targetLongSide = (maxLongSideOverride ?: profile.maxLongSidePx).coerceAtLeast(MIN_DOWNSCALE_SIDE_PX)
        val decoded = decodeBytesOomSafe(
            rawBytes = rawBytes,
            maxSidePx = minOf(targetLongSide * 2, MAX_DECODE_CAP_PX),
            maskUid = maskUid,
        ) ?: return null
        return try {
            compressPreparedBitmapToJpegBytes(decoded, profile, maskUid, maxBytesOverride, targetLongSide)
        } finally {
            decoded.recycle()
        }
    }

    /** 诊断失败截图与导出红线入口：强制 UID 涂黑 fail-closed，`<= 250 KiB`、`<= 1280px`。 */
    fun processForDiagnosticFailure(
        file: File,
        maxBytes: Int = ScreenshotProfile.DIAGNOSTIC_FAILURE.maxBytes,
    ): ByteArray? = processFileToJpegBytes(file, ScreenshotProfile.DIAGNOSTIC_FAILURE, maskUid = true, maxBytes)

    /** 遥测二级优化采样图入口：纯内存强制 UID 涂黑，`<= 960px`、`<= 112 KiB`、画质 `78->66->54->42`。 */
    fun processForTelemetryOptimize(
        rawBytes: ByteArray,
        maxBytes: Int = ScreenshotProfile.TELEMETRY_OPTIMIZE.maxBytes,
        maxLongSidePx: Int = ScreenshotProfile.TELEMETRY_OPTIMIZE.maxLongSidePx,
    ): ByteArray? = processBytesToJpegBytes(
        rawBytes = rawBytes,
        profile = ScreenshotProfile.TELEMETRY_OPTIMIZE,
        maskUid = true,
        maxBytesOverride = maxBytes,
        maxLongSideOverride = maxLongSidePx,
    )

    /**
     * 通知结束附图处理入口：开启 [maskUid] 时 fail-closed 绝不外发脱敏失败原图，关闭时按 `<= 1280px / <= 512 KiB` 输出。
     */
    fun processForNotification(
        file: File,
        maskUid: Boolean = true,
        maxBytes: Int = ScreenshotProfile.NOTIFICATION_ATTACHMENT.maxBytes,
        maxLongSidePx: Int = ScreenshotProfile.NOTIFICATION_ATTACHMENT.maxLongSidePx,
    ): ByteArray? {
        if (!file.isFile || file.length() <= 0L || ScreenshotCacheCleaner.isSymbolicLinkSafe(file)) return null
        val processed = processFileToJpegBytes(
            file = file,
            profile = ScreenshotProfile.NOTIFICATION_ATTACHMENT,
            maskUid = maskUid,
            maxBytesOverride = maxBytes,
            maxLongSideOverride = maxLongSidePx,
        )
        if (processed == null && maskUid) {
            Timber.w("ScreenshotPipeline: notification UID masking failed (fail-closed), dropping attachment")
        }
        return processed
    }

    /** 通过 [AtomicFileStore.writeBytesAtomic] 原子写入截图字节（拒绝 symlink 劫持）。 */
    fun writeJpegAtomic(target: File, jpegBytes: ByteArray, rejectSymlink: Boolean = true): Boolean =
        jpegBytes.isNotEmpty() && AtomicFileStore.writeBytesAtomic(
            target = target,
            bytes = jpegBytes,
            maintainBackup = false,
            rejectSymlink = rejectSymlink,
        ).ok

    /** 通知结束截图专用隔离临时缓存目录（独立于 `overrides/`、`Pictures/` 与 `account_stats/`）。 */
    fun defaultNotificationCacheDir(): File {
        val updatesCacheParent = runCatching { AppPaths.UPDATES_CACHE_DIR.parentFile }.getOrNull()
        if (updatesCacheParent != null) {
            val dir = File(updatesCacheParent, NOTIFICATION_CACHE_DIR_NAME)
            if (dir.isDirectory || dir.mkdirs()) return dir
        }
        return File(System.getProperty("java.io.tmpdir") ?: ".", NOTIFICATION_CACHE_DIR_NAME).apply { mkdirs() }
    }

    /** 将本轮 `endScreenshot` 原始字节原子暂存至隔离缓存目录，供 [processForNotification] 处理并在收尾销毁。 */
    fun stageNotificationScreenshotBytes(
        rawBytes: ByteArray,
        executionId: String,
        cacheDir: File = defaultNotificationCacheDir(),
        nowMs: Long = System.currentTimeMillis(),
    ): File? = ScreenshotCacheCleaner.stageNotificationBytes(rawBytes, executionId, cacheDir, nowMs)

    /** 统一过期截图缓存与瞬时 `.tmp` 清理（白名单目录边界 + symlink 防护，绝不触碰焕彩纪念图与账本数据）。 */
    fun cleanupExpiredScreenshots(
        cacheDir: File,
        policy: ScreenshotCleanupPolicy = ScreenshotCleanupPolicy(),
        nowMs: Long = System.currentTimeMillis(),
        allowedParentRoot: File? = null,
    ): ScreenshotCleanupReport = ScreenshotCacheCleaner.cleanup(
        cacheDir = cacheDir,
        policy = policy,
        nowMs = nowMs,
        allowedParentRoot = allowedParentRoot,
    )

    internal fun cleanupExpiredScreenshotsInternal(
        cacheDir: File,
        policy: ScreenshotCleanupPolicy = ScreenshotCleanupPolicy(),
        nowMs: Long = System.currentTimeMillis(),
        allowedParentRoot: File? = null,
        isSymlinkCheck: (File) -> Boolean,
    ): ScreenshotCleanupReport = ScreenshotCacheCleaner.cleanup(
        cacheDir = cacheDir,
        policy = policy,
        nowMs = nowMs,
        allowedParentRoot = allowedParentRoot,
        isSymlinkCheck = isSymlinkCheck,
    )
}
