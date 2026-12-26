package com.aliothmoon.maafw.log

import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import java.io.File
import java.nio.file.Files
import java.nio.file.Path
import java.util.Locale

/**
 * 空闲态本地诊断目录配额清理器（严格只删受控白名单叶目录内的陈旧普通文件）。
 *
 * 安全红线：
 * 1. 防上游 #631 SIGABRT：绝不创建、删除或重建任何目录；目录不存在直接跳过；
 * 2. 运行态零争抢：入口、进入每个目录前、每次 `delete()` 前均实时查 [isIdle]，变忙立刻中止；
 * 3. 新文件保护：`lastModified() <= 0L` 或 `ageMs < minFileAgeMs` 的文件计入总占用但不删，
 *    避免当轮刚落盘的 `on_error/` 证据图被抢删；
 * 4. 用户留念与账本绝对保护：叶目录名白名单 `{"on_error", "inspect"}` + 禁删路径段黑名单
 *    + 目录/条目双层 symlink 校验 + `toRealPath().startsWith(rootReal)` 越界拦截。
 */
object IdleStorageQuotaCleaner {

    const val DEFAULT_MAX_AGE_MS: Long = 7L * 24L * 60L * 60L * 1_000L
    const val DEFAULT_MAX_FILES: Int = 30
    const val DEFAULT_INSPECT_MAX_FILES: Int = 60
    const val DEFAULT_MAX_TOTAL_BYTES: Long = 32L * 1024L * 1024L
    const val DEFAULT_MIN_FILE_AGE_MS: Long = 60_000L

    val IMAGE_EXTENSIONS: Set<String> = setOf("png", "jpg", "jpeg", "webp", "bmp")
    val INSPECT_EXTENSIONS: Set<String> = IMAGE_EXTENSIONS + "json"

    val ON_ERROR_POLICY: QuotaPolicy = QuotaPolicy(
        maxAgeMs = DEFAULT_MAX_AGE_MS,
        maxFiles = DEFAULT_MAX_FILES,
        maxTotalBytes = DEFAULT_MAX_TOTAL_BYTES,
        minFileAgeMs = DEFAULT_MIN_FILE_AGE_MS,
        allowedExtensions = IMAGE_EXTENSIONS,
    )

    val INSPECT_POLICY: QuotaPolicy = QuotaPolicy(
        maxAgeMs = DEFAULT_MAX_AGE_MS,
        maxFiles = DEFAULT_INSPECT_MAX_FILES,
        maxTotalBytes = DEFAULT_MAX_TOTAL_BYTES,
        minFileAgeMs = DEFAULT_MIN_FILE_AGE_MS,
        allowedExtensions = INSPECT_EXTENSIONS,
    )

    private val ALLOWED_LEAF_DIR_NAMES: Set<String> = setOf(
        RunDiagnosticsStore.ON_ERROR_DIR_NAME,
        RunDiagnosticsStore.INSPECT_DIR_NAME,
    )

    private val FORBIDDEN_PATH_SEGMENTS: Set<String> = setOf(
        "overrides",
        "fishing_screenshots",
        "cooking_screenshots",
        "radiant",
        "account_stats",
        "fishing_stats",
        "harvest_stats",
        "blueprints",
        "custom_sequences",
        "datastore",
        "storage_meta",
    )

    data class QuotaPolicy(
        val maxAgeMs: Long = DEFAULT_MAX_AGE_MS,
        val maxFiles: Int = DEFAULT_MAX_FILES,
        val maxTotalBytes: Long = DEFAULT_MAX_TOTAL_BYTES,
        val minFileAgeMs: Long = DEFAULT_MIN_FILE_AGE_MS,
        val allowedExtensions: Set<String> = IMAGE_EXTENSIONS,
    )

    data class CleanupSummary(
        val deletedFiles: Int = 0,
        val freedBytes: Long = 0L,
        val skippedProtectedFiles: Int = 0,
        val skippedSymlinks: Int = 0,
        val skippedUnsafeDirs: Int = 0,
        val abortedBecauseBusy: Boolean = false,
    ) {
        operator fun plus(other: CleanupSummary): CleanupSummary = CleanupSummary(
            deletedFiles = deletedFiles + other.deletedFiles,
            freedBytes = freedBytes + other.freedBytes,
            skippedProtectedFiles = skippedProtectedFiles + other.skippedProtectedFiles,
            skippedSymlinks = skippedSymlinks + other.skippedSymlinks,
            skippedUnsafeDirs = skippedUnsafeDirs + other.skippedUnsafeDirs,
            abortedBecauseBusy = abortedBecauseBusy || other.abortedBecauseBusy,
        )
    }

    private data class ManagedCandidate(
        val file: File,
        val lastModifiedMs: Long,
        val sizeBytes: Long,
        val ageMs: Long,
    )

    /**
     * 按配额策略清理受控的 3 个诊断目录：
     * 1. `<logDir>/on_error`（图像，30 份，depth=1）
     * 2. `<debugDir>/inspect`（图像 + json，60 份，depth=2）
     * 3. `<piRoot>/debug/inspect`（图像 + json，60 份，depth=2）
     */
    fun cleanupAll(
        logDir: File,
        debugDir: File,
        piRoot: File?,
        isIdle: () -> Boolean,
        nowMs: Long = System.currentTimeMillis(),
        isSymlinkCheck: (File) -> Boolean = ::isSymbolicLinkSafe,
    ): CleanupSummary {
        if (!isIdle()) return CleanupSummary(abortedBecauseBusy = true)

        val targets = buildList {
            add(Triple(File(logDir, RunDiagnosticsStore.ON_ERROR_DIR_NAME), ON_ERROR_POLICY, 1))
            add(Triple(File(debugDir, RunDiagnosticsStore.INSPECT_DIR_NAME), INSPECT_POLICY, 2))
            if (piRoot != null) {
                add(Triple(File(File(piRoot, AppFiles.DEBUG_DIR), RunDiagnosticsStore.INSPECT_DIR_NAME), INSPECT_POLICY, 2))
            }
        }

        val visitedRealDirs = HashSet<Path>()
        var total = CleanupSummary()
        for ((dir, policy, maxDepth) in targets) {
            if (!isIdle()) {
                return total.copy(abortedBecauseBusy = true)
            }
            if (dir.exists() && !isSymlinkCheck(dir)) {
                val real = runCatching { dir.toPath().toRealPath() }.getOrNull()
                if (real != null && !visitedRealDirs.add(real)) {
                    continue
                }
            }
            val result = cleanupDirectory(
                dir = dir,
                policy = policy,
                isIdle = isIdle,
                nowMs = nowMs,
                maxDepth = maxDepth,
                isSymlinkCheck = isSymlinkCheck,
            )
            total += result
            if (result.abortedBecauseBusy) {
                return total
            }
        }
        return total
    }

    /**
     * 按 [policy] 清理单个受控白名单目录内的普通文件（永不创建或删除任何目录）。
     *
     * @param maxDepth `1` 表示仅扫描直接子文件，`2` 表示额外进入一层普通子目录并仅清理其中文件。
     */
    fun cleanupDirectory(
        dir: File,
        policy: QuotaPolicy,
        isIdle: () -> Boolean,
        nowMs: Long = System.currentTimeMillis(),
        maxDepth: Int = 1,
        isSymlinkCheck: (File) -> Boolean = ::isSymbolicLinkSafe,
    ): CleanupSummary {
        if (!isIdle()) return CleanupSummary(abortedBecauseBusy = true)
        if (isSymlinkCheck(dir)) return CleanupSummary(skippedSymlinks = 1, skippedUnsafeDirs = 1)
        if (!dir.exists()) return CleanupSummary()
        if (!dir.isDirectory) return CleanupSummary(skippedUnsafeDirs = 1)

        val rootReal = validateTargetDirectory(dir) ?: return CleanupSummary(skippedUnsafeDirs = 1)

        val allowedExts = policy.allowedExtensions.mapTo(HashSet()) { it.trim().lowercase(Locale.ROOT) }
        if (allowedExts.isEmpty()) return CleanupSummary()

        val safeMaxDepth = maxDepth.coerceAtLeast(1)
        val safeMaxAgeMs = policy.maxAgeMs.coerceAtLeast(0L)
        val safeMaxFiles = policy.maxFiles.coerceAtLeast(0)
        val safeMaxBytes = policy.maxTotalBytes.coerceAtLeast(0L)
        val safeMinAgeMs = policy.minFileAgeMs.coerceAtLeast(0L)

        var deletedFiles = 0
        var freedBytes = 0L
        var skippedProtectedFiles = 0
        var skippedSymlinks = 0
        var protectedBytes = 0L
        val candidates = ArrayList<ManagedCandidate>()

        val queue = ArrayDeque<Pair<File, Int>>()
        queue.addLast(dir to 1)
        val visitedDirs = HashSet<Path>()
        visitedDirs.add(rootReal)

        while (queue.isNotEmpty()) {
            if (!isIdle()) {
                return CleanupSummary(
                    deletedFiles = deletedFiles,
                    freedBytes = freedBytes,
                    skippedProtectedFiles = skippedProtectedFiles,
                    skippedSymlinks = skippedSymlinks,
                    abortedBecauseBusy = true,
                )
            }
            val (currentDir, depth) = queue.removeFirst()
            val children = currentDir.listFiles() ?: continue
            for (entry in children) {
                if (!isIdle()) {
                    return CleanupSummary(
                        deletedFiles = deletedFiles,
                        freedBytes = freedBytes,
                        skippedProtectedFiles = skippedProtectedFiles,
                        skippedSymlinks = skippedSymlinks,
                        abortedBecauseBusy = true,
                    )
                }
                if (isSymlinkCheck(entry)) {
                    skippedSymlinks++
                    continue
                }
                val entryReal = runCatching { entry.toPath().toRealPath() }.getOrNull()
                if (entryReal == null || !entryReal.startsWith(rootReal)) {
                    skippedSymlinks++
                    continue
                }
                if (containsForbiddenSegment(entryReal)) {
                    continue
                }
                if (entry.isDirectory) {
                    if (depth < safeMaxDepth && visitedDirs.add(entryReal)) {
                        queue.addLast(entry to (depth + 1))
                    }
                    continue
                }
                if (!entry.isFile) continue

                val ext = entry.extension.lowercase(Locale.ROOT)
                if (ext !in allowedExts) continue

                val mtime = entry.lastModified()
                val size = entry.length().coerceAtLeast(0L)
                val ageMs = nowMs - mtime
                if (mtime <= 0L || ageMs < safeMinAgeMs) {
                    skippedProtectedFiles++
                    protectedBytes += size
                    continue
                }
                candidates += ManagedCandidate(
                    file = entry,
                    lastModifiedMs = mtime,
                    sizeBytes = size,
                    ageMs = ageMs,
                )
            }
        }

        val survivors = ArrayList<ManagedCandidate>(candidates.size)
        for (candidate in candidates) {
            if (candidate.ageMs > safeMaxAgeMs) {
                if (!isIdle()) {
                    return CleanupSummary(
                        deletedFiles = deletedFiles,
                        freedBytes = freedBytes,
                        skippedProtectedFiles = skippedProtectedFiles,
                        skippedSymlinks = skippedSymlinks,
                        abortedBecauseBusy = true,
                    )
                }
                if (!isSymlinkCheck(candidate.file) && runCatching { candidate.file.delete() }.getOrDefault(false)) {
                    deletedFiles++
                    freedBytes += candidate.sizeBytes
                } else {
                    survivors += candidate
                }
            } else {
                survivors += candidate
            }
        }

        survivors.sortWith(
            compareBy<ManagedCandidate> { it.lastModifiedMs }
                .thenBy { it.file.invariantSeparatorsPath },
        )
        // 受保护的新文件仍计入总占用配额，优先淘汰最旧可删文件
        var remainingFiles = skippedProtectedFiles + survivors.size
        var remainingBytes = protectedBytes + survivors.sumOf { it.sizeBytes }

        for (candidate in survivors) {
            if (remainingFiles <= safeMaxFiles && remainingBytes <= safeMaxBytes) break
            if (!isIdle()) {
                return CleanupSummary(
                    deletedFiles = deletedFiles,
                    freedBytes = freedBytes,
                    skippedProtectedFiles = skippedProtectedFiles,
                    skippedSymlinks = skippedSymlinks,
                    abortedBecauseBusy = true,
                )
            }
            if (!isSymlinkCheck(candidate.file) && runCatching { candidate.file.delete() }.getOrDefault(false)) {
                deletedFiles++
                freedBytes += candidate.sizeBytes
                remainingFiles--
                remainingBytes = (remainingBytes - candidate.sizeBytes).coerceAtLeast(0L)
            }
        }

        return CleanupSummary(
            deletedFiles = deletedFiles,
            freedBytes = freedBytes,
            skippedProtectedFiles = skippedProtectedFiles,
            skippedSymlinks = skippedSymlinks,
        )
    }

    private fun validateTargetDirectory(dir: File): Path? {
        val rawLeaf = dir.name.lowercase(Locale.ROOT)
        if (rawLeaf !in ALLOWED_LEAF_DIR_NAMES) return null

        val rawPath = dir.absoluteFile.toPath().normalize()
        if (containsForbiddenSegment(rawPath)) return null

        val realPath = runCatching { dir.toPath().toRealPath() }.getOrNull() ?: return null
        val realLeaf = realPath.fileName?.toString()?.lowercase(Locale.ROOT) ?: return null
        if (realLeaf !in ALLOWED_LEAF_DIR_NAMES) return null
        if (containsForbiddenSegment(realPath)) return null
        return realPath
    }

    private fun containsForbiddenSegment(path: Path): Boolean {
        for (segment in path) {
            if (segment.toString().lowercase(Locale.ROOT) in FORBIDDEN_PATH_SEGMENTS) {
                return true
            }
        }
        return false
    }

    internal fun isSymbolicLinkSafe(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(true)
}
