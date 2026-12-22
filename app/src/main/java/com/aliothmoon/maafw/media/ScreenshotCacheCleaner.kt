package com.aliothmoon.maafw.media

import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.nio.file.Files
import java.util.Locale
import java.util.UUID

/**
 * 过期临时截图缓存清理引擎（仅限白名单临时目录 + 受保护用户路径黑名单 + 双层 symlink 防护）。
 *
 * 从 [ScreenshotPipeline] 拆分出缓存路径安全边界与配额淘汰逻辑，
 * 保证主处理管线文件精简且绝不触碰用户的焕彩纪念图与账本数据。
 */
internal object ScreenshotCacheCleaner {

    const val NOTIFICATION_CACHE_DIR_NAME = "notification_screenshots"
    private const val EPHEMERAL_FRAME_DIR_NAME = ".ephemeral_frame"
    private const val SCREENSHOT_TMP_DIR_NAME = "screenshot_tmp"
    private const val END_SCREENSHOT_CACHE_DIR_NAME = "end_screenshot_cache"
    private const val SAFE_FILENAME_MAX_LEN = 64

    private val SAFE_TOKEN_RE = Regex("""[^A-Za-z0-9._-]""")

    /** 允许执行自动清理的临时缓存目录名白名单。 */
    private val ALLOWED_CLEANUP_DIR_NAMES: Set<String> = setOf(
        NOTIFICATION_CACHE_DIR_NAME,
        EPHEMERAL_FRAME_DIR_NAME,
        SCREENSHOT_TMP_DIR_NAME,
        END_SCREENSHOT_CACHE_DIR_NAME,
    )

    /** 路径中若出现任一受保护用户数据段（焕彩相册、账本、配置覆盖、蓝图等），直接拒绝触碰。 */
    private val FORBIDDEN_PATH_SEGMENTS: Set<String> = setOf(
        "account_stats",
        "fishing_stats",
        "harvest_stats",
        "overrides",
        "radiant",
        "pictures",
        "dcim",
        "custom_sequences",
        "storage_meta",
        "datastore",
        "blueprints",
        "ledger",
        "accounts",
    )

    private val ALLOWED_TEMP_PREFIXES = listOf(
        "end_screenshot_",
        "notif_shot_",
        "ephemeral_",
        ".masked_",
    )

    private val ALLOWED_IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png", "tmp")

    fun stageNotificationBytes(
        rawBytes: ByteArray,
        executionId: String,
        cacheDir: File,
        nowMs: Long,
    ): File? {
        if (rawBytes.isEmpty()) return null
        if (!isSafeCleanupDirectory(cacheDir, allowedParentRoot = null, isSymlinkCheck = ::isSymbolicLinkSafe)) {
            return null
        }
        if (!cacheDir.isDirectory && !cacheDir.mkdirs()) return null
        val safeExec = executionId.trim().replace(SAFE_TOKEN_RE, "_").take(32).ifBlank { "run" }
        val nonce = UUID.randomUUID().toString().take(8)
        val file = File(cacheDir, "end_screenshot_${safeExec}_${nowMs}_$nonce.jpg.tmp")
        val ok = AtomicFileStore.writeBytesAtomic(
            target = file,
            bytes = rawBytes,
            maintainBackup = false,
            rejectSymlink = true,
        ).ok
        return if (ok) file else null
    }

    fun cleanup(
        cacheDir: File,
        policy: ScreenshotCleanupPolicy,
        nowMs: Long,
        allowedParentRoot: File?,
        isSymlinkCheck: (File) -> Boolean = ::isSymbolicLinkSafe,
    ): ScreenshotCleanupReport {
        if (!cacheDir.exists()) return ScreenshotCleanupReport()
        if (!isSafeCleanupDirectory(cacheDir, allowedParentRoot, isSymlinkCheck)) {
            return ScreenshotCleanupReport(skippedUnsafeDir = true)
        }
        val rootReal = runCatching { cacheDir.toPath().toRealPath() }.getOrNull()
            ?: return ScreenshotCleanupReport(skippedUnsafeDir = true)
        val entries = cacheDir.listFiles() ?: return ScreenshotCleanupReport()

        var deletedFiles = 0
        var freedBytes = 0L
        var skippedSymlinks = 0
        val survivors = ArrayList<File>()

        for (entry in entries) {
            if (isSymlinkCheck(entry)) {
                skippedSymlinks++
                continue
            }
            if (!entry.isFile) continue
            val entryReal = runCatching { entry.toPath().toRealPath() }.getOrNull()
            if (entryReal == null || !entryReal.startsWith(rootReal)) {
                skippedSymlinks++
                continue
            }
            if (!isManagedTempScreenshotName(entry.name)) continue

            val size = entry.length().coerceAtLeast(0L)
            val ageMs = (nowMs - entry.lastModified()).coerceAtLeast(0L)
            val isTmp = entry.name.endsWith(".tmp", ignoreCase = true)
            val limitAgeMs = if (isTmp) policy.tmpMaxAgeMs.coerceAtLeast(0L) else policy.maxAgeMs.coerceAtLeast(0L)
            if (ageMs > limitAgeMs) {
                if (entry.delete()) {
                    deletedFiles++
                    freedBytes += size
                } else {
                    survivors += entry
                }
            } else {
                survivors += entry
            }
        }

        val maxFiles = policy.maxFiles.coerceAtLeast(0)
        val maxBytes = policy.maxTotalBytes.coerceAtLeast(0L)
        survivors.sortWith(compareBy<File> { it.lastModified() }.thenBy { it.name })
        var remainingFiles = survivors.size
        var remainingBytes = survivors.sumOf { it.length().coerceAtLeast(0L) }

        for (candidate in survivors) {
            if (remainingFiles <= maxFiles && remainingBytes <= maxBytes) break
            val size = candidate.length().coerceAtLeast(0L)
            if (candidate.delete()) {
                deletedFiles++
                freedBytes += size
                remainingFiles--
                remainingBytes = (remainingBytes - size).coerceAtLeast(0L)
            }
        }

        return ScreenshotCleanupReport(
            deletedFiles = deletedFiles,
            freedBytes = freedBytes,
            remainingFiles = remainingFiles,
            remainingBytes = remainingBytes,
            skippedSymlinks = skippedSymlinks,
            skippedUnsafeDir = false,
        )
    }

    internal fun isSafeCleanupDirectory(
        cacheDir: File,
        allowedParentRoot: File?,
        isSymlinkCheck: (File) -> Boolean,
    ): Boolean {
        if (isSymlinkCheck(cacheDir)) return false
        if (cacheDir.exists() && !cacheDir.isDirectory) return false
        val leafName = cacheDir.name.lowercase(Locale.ROOT)
        if (leafName !in ALLOWED_CLEANUP_DIR_NAMES) return false

        val normalizedSegments = runCatching { cacheDir.canonicalFile.toPath() }
            .getOrElse { cacheDir.absoluteFile.toPath().normalize() }
            .asSequence()
            .map { it.toString().lowercase(Locale.ROOT) }
            .toList()
        if (normalizedSegments.any { it in FORBIDDEN_PATH_SEGMENTS }) return false

        if (allowedParentRoot != null) {
            if (isSymlinkCheck(allowedParentRoot)) return false
            val parentReal = runCatching { allowedParentRoot.toPath().toRealPath() }.getOrNull() ?: return false
            val targetReal = runCatching {
                if (cacheDir.exists()) cacheDir.toPath().toRealPath()
                else cacheDir.canonicalFile.toPath()
            }.getOrNull() ?: return false
            if (!targetReal.startsWith(parentReal)) return false
        }
        return true
    }

    private fun isManagedTempScreenshotName(name: String): Boolean {
        if (name.isBlank() || name.length > SAFE_FILENAME_MAX_LEN * 2) return false
        if (name.contains("..") || '/' in name || '\\' in name) return false
        val lower = name.lowercase(Locale.ROOT)
        if (lower.endsWith(".tmp")) return true
        val ext = lower.substringAfterLast('.', missingDelimiterValue = "")
        if (ext !in ALLOWED_IMAGE_EXTENSIONS) return false
        return ALLOWED_TEMP_PREFIXES.any { lower.startsWith(it) }
    }

    internal fun isSymbolicLinkSafe(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(true)
}
