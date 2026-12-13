package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.constant.AppFiles
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.StandardOpenOption
import java.security.MessageDigest
import java.util.Locale
import java.util.UUID
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/** 镜像归档触发安全防线（路径穿越、符号链接、重复条目、超限或缺失入口）时抛出 */
internal class PiMirrorSecurityException(message: String) : IOException(message)

/**
 * 受控隔离 PI 镜像工具（仅在 `REMOTE_ONLY_PI_UNAVAILABLE` 兜底路径使用）。
 *
 * 设计约束：
 * 1. 仅同步运行必需文件（`interface.json`、资源、`custom`、`overrides/` 等），显式跳过大体积纯输出/缓存目录
 *    （`debug/`、`logs/`、`cache/` 等），并在解包后预建空 `debug/` 供特权进程与 agent 落日志；
 * 2. 指纹涵盖相对路径、大小、mtime 及关键/小文件真实内容摘要（`interface.json` 与 `overrides/` 恒做内容摘要），
 *    避免同秒同长改写漏检；指纹印章绑定当前 `uid`，命中时 0 拷贝直接复用；
 * 3. 解包端执行全量安全校验（防 Zip Slip / `..` / 绝对路径 / 符号链接 / 重复条目 / 单文件与总量及条目上限），
 *    先落同级 staging 目录校验通过再原子切换，任何失败自动清理暂存不留脏目录。
 */
internal object PiMirror {

    const val ACTIVE_DIR_NAME = "pi"
    const val FINGERPRINT_FILE_NAME = "mirror.fingerprint"
    const val INTERFACE_JSON = "interface.json"

    const val DEFAULT_MAX_ENTRIES = 20_000
    const val DEFAULT_MAX_SINGLE_FILE_BYTES = 128L * 1024L * 1024L
    const val DEFAULT_MAX_TOTAL_BYTES = 512L * 1024L * 1024L

    /** 协议版本前缀：调整过滤规则或打包格式时升版本即可自动失效旧镜像 */
    private const val FINGERPRINT_VERSION_PREFIX = "v1:"
    private const val CONTENT_HASH_THRESHOLD_BYTES = 256L * 1024L
    private const val BUFFER_SIZE = 64 * 1024
    private const val MAX_FINGERPRINT_LENGTH = 128

    private const val STAGING_PREFIX = "pi.staging."
    private const val BACKUP_PREFIX = "pi.old."
    private const val MARKER_TMP_PREFIX = "mirror.fingerprint.tmp."

    /** Info-ZIP ASi Unix extra field id，用于识别携带 S_IFLNK 的恶意压缩条目 */
    private const val EXTRA_ID_ASI_UNIX = 0x756E
    private const val UNIX_FILE_TYPE_MASK = 0xF000
    private const val UNIX_SYMLINK_MODE = 0xA000

    private val FINGERPRINT_REGEX = Regex("""^[A-Za-z0-9:_-]+$""")
    private val DRIVE_PREFIX_REGEX = Regex("""^[A-Za-z]:.*""")

    private val EXCLUDED_TOP_LEVEL_DIRS = setOf("debug", "logs", "log", "cache", "tmp", "temp")
    private val EXCLUDED_FILE_NAMES = setOf(".ds_store", "thumbs.db", ".nomedia")

    private val mirrorLock = Any()

    data class Limits(
        val maxEntries: Int = DEFAULT_MAX_ENTRIES,
        val maxSingleFileBytes: Long = DEFAULT_MAX_SINGLE_FILE_BYTES,
        val maxTotalBytes: Long = DEFAULT_MAX_TOTAL_BYTES,
    )

    internal data class SyncFile(
        val relativePath: String,
        val file: File,
    )

    fun isValidFingerprint(fingerprint: String?): Boolean {
        if (fingerprint.isNullOrBlank()) return false
        return fingerprint.length <= MAX_FINGERPRINT_LENGTH && FINGERPRINT_REGEX.matches(fingerprint)
    }

    /**
     * 计算本地 [piRoot] 的确定性内容指纹。
     * 大模型文件走元数据（路径+大小+mtime）保持毫秒级开销，`interface.json`、`overrides/` 全量及
     * `<= 256 KiB` 小文件额外计入真实字节摘要，确保校准与蓝图改写 100% 触发刷新。
     */
    fun computeFingerprint(piRoot: File): String {
        val files = collectSyncFiles(piRoot)
        if (files.none { it.relativePath == INTERFACE_JSON }) {
            throw IOException("PI root is missing $INTERFACE_JSON")
        }
        val digest = MessageDigest.getInstance("SHA-256")
        digest.update("pi-mirror-v1\n".toByteArray(Charsets.UTF_8))
        val buffer = ByteArray(BUFFER_SIZE)
        for (entry in files) {
            val size = entry.file.length()
            val mtime = entry.file.lastModified()
            val header = "${entry.relativePath}\u0000$size\u0000$mtime\u0000"
            digest.update(header.toByteArray(Charsets.UTF_8))
            if (shouldHashContent(entry.relativePath, size)) {
                digest.update("C:".toByteArray(Charsets.UTF_8))
                entry.file.inputStream().use { input ->
                    while (true) {
                        val read = input.read(buffer)
                        if (read <= 0) break
                        digest.update(buffer, 0, read)
                    }
                }
                digest.update('\u0000'.code.toByte())
            }
        }
        return FINGERPRINT_VERSION_PREFIX + digest.digest().toLowerHex()
    }

    /**
     * 将 [piRoot] 所需运行文件以无压缩 Zip 流式写入 [output]（本地管道免去无谓的压缩 CPU 开销）。
     * 返回实际写入的文件数量；自动关闭 [output] 以向管道对端发出 EOF。
     */
    fun writeArchive(piRoot: File, output: OutputStream): Int {
        val files = collectSyncFiles(piRoot)
        if (files.none { it.relativePath == INTERFACE_JSON }) {
            throw IOException("PI root is missing $INTERFACE_JSON")
        }
        val buffer = ByteArray(BUFFER_SIZE)
        var count = 0
        ZipOutputStream(BufferedOutputStream(output, BUFFER_SIZE)).use { zip ->
            zip.setLevel(Deflater.NO_COMPRESSION)
            for (entry in files) {
                val zipEntry = ZipEntry(entry.relativePath).apply {
                    time = entry.file.lastModified()
                }
                zip.putNextEntry(zipEntry)
                entry.file.inputStream().use { input ->
                    while (true) {
                        val read = input.read(buffer)
                        if (read <= 0) break
                        zip.write(buffer, 0, read)
                    }
                }
                zip.closeEntry()
                count++
            }
            zip.finish()
        }
        return count
    }

    /**
     * 检查特权侧受控镜像是否已完整落盘且与 [fingerprint] + [currentUid] 匹配。
     * 命中时直接返回生效镜像目录（0 拷贝复用），否则返回 null。
     */
    fun findMatchingMirror(
        mirrorBaseDir: File,
        fingerprint: String?,
        currentUid: Int,
    ): File? = synchronized(mirrorLock) {
        if (!isValidFingerprint(fingerprint)) return null
        if (!mirrorBaseDir.isDirectory || isSymlink(mirrorBaseDir)) return null
        cleanupStaleTempEntriesLocked(mirrorBaseDir)

        val activeDir = File(mirrorBaseDir, ACTIVE_DIR_NAME)
        val markerFile = File(mirrorBaseDir, FINGERPRINT_FILE_NAME)
        if (!activeDir.isDirectory || isSymlink(activeDir)) return null
        if (!markerFile.isFile || isSymlink(markerFile)) return null

        val entryFile = File(activeDir, INTERFACE_JSON)
        if (!entryFile.isFile || isSymlink(entryFile) || entryFile.length() <= 0L) return null

        val expectedStamp = "$fingerprint:$currentUid"
        val actualStamp = runCatching { markerFile.readText(Charsets.UTF_8).trim() }.getOrNull()
        if (actualStamp != expectedStamp) return null

        // 确保运行期调试目录存在，供特权进程与 agent 落盘日志
        ensureDebugDir(activeDir)
        activeDir
    }

    /**
     * 从流式归档 [input] 安全解包至同级 staging 目录，校验完整后原子替换 [mirrorBaseDir]/pi 并记录指纹。
     * 任何安全校验或 IO 失败均自动清理 staging 并保留/回滚既有镜像，绝不残留脏目录。
     */
    fun stageFromStream(
        input: InputStream,
        mirrorBaseDir: File,
        fingerprint: String?,
        currentUid: Int,
        limits: Limits = Limits(),
    ): File = synchronized(mirrorLock) {
        if (!isValidFingerprint(fingerprint)) {
            throw PiMirrorSecurityException("Invalid mirror fingerprint")
        }
        if (mirrorBaseDir.exists() && (!mirrorBaseDir.isDirectory || isSymlink(mirrorBaseDir))) {
            throw PiMirrorSecurityException("Mirror base path is not a regular directory")
        }
        if (!mirrorBaseDir.exists() && !mirrorBaseDir.mkdirs() && !mirrorBaseDir.isDirectory) {
            throw IOException("Cannot create mirror base directory: ${mirrorBaseDir.absolutePath}")
        }

        cleanupStaleTempEntriesLocked(mirrorBaseDir)

        val token = UUID.randomUUID().toString().replace("-", "").take(10)
        val stagingDir = File(mirrorBaseDir, "$STAGING_PREFIX$token")
        val backupDir = File(mirrorBaseDir, "$BACKUP_PREFIX$token")
        val activeDir = File(mirrorBaseDir, ACTIVE_DIR_NAME)
        val markerFile = File(mirrorBaseDir, FINGERPRINT_FILE_NAME)

        var activated = false
        try {
            if (!stagingDir.mkdirs() && !stagingDir.isDirectory) {
                throw IOException("Cannot create staging directory: ${stagingDir.absolutePath}")
            }
            extractArchiveSafely(input, stagingDir, limits)
            ensureDebugDir(stagingDir)

            // 先失效旧标记再切换目录：中途异常退出时绝不会把半成品当成有效镜像复用
            markerFile.delete()
            if (activeDir.exists()) {
                if (!activeDir.renameTo(backupDir)) {
                    activeDir.deleteRecursively()
                }
            }
            if (!stagingDir.renameTo(activeDir)) {
                if (backupDir.exists() && !activeDir.exists()) {
                    backupDir.renameTo(activeDir)
                }
                throw IOException("Failed to swap staged PI mirror into place")
            }
            activated = true
            writeMarkerAtomically(mirrorBaseDir, markerFile, "$fingerprint:$currentUid", token)
            backupDir.deleteRecursively()
            activeDir
        } catch (t: Throwable) {
            if (!activated) {
                stagingDir.deleteRecursively()
                if (backupDir.exists() && !activeDir.exists()) {
                    backupDir.renameTo(activeDir)
                }
            }
            if (backupDir.exists()) {
                backupDir.deleteRecursively()
            }
            throw t
        }
    }

    /**
     * 安全解包 [input] 至 [stagingDir]：逐项拦截路径穿越、绝对路径、符号链接、重复条目与大小/数量超限。
     */
    internal fun extractArchiveSafely(
        input: InputStream,
        stagingDir: File,
        limits: Limits = Limits(),
    ): Int {
        if (!stagingDir.isDirectory || isSymlink(stagingDir)) {
            throw PiMirrorSecurityException("Staging root is not a regular directory")
        }
        val stagingCanon = stagingDir.canonicalFile
        val stagingPrefix = stagingCanon.path.trimEnd(File.separatorChar) + File.separatorChar
        val seenFiles = HashSet<String>()
        val buffer = ByteArray(BUFFER_SIZE)
        var entryCount = 0
        var totalBytes = 0L
        var extractedFiles = 0

        ZipInputStream(BufferedInputStream(input, BUFFER_SIZE)).use { zip ->
            while (true) {
                val entry = zip.nextEntry ?: break
                entryCount++
                if (entryCount > limits.maxEntries) {
                    throw PiMirrorSecurityException("Archive entry count exceeds limit (${limits.maxEntries})")
                }
                rejectSymlinkExtra(entry)

                if (entry.isDirectory) {
                    val rawDir = entry.name.trimEnd('/', '\\')
                    if (rawDir.isNotEmpty()) {
                        val cleanDir = sanitizeEntryName(rawDir)
                        val dirTarget = resolveTargetNoSymlink(stagingCanon, stagingPrefix, cleanDir)
                        ensureNoSymlinkDirs(stagingCanon, dirTarget)
                        if (!dirTarget.exists()) dirTarget.mkdirs()
                    }
                    zip.closeEntry()
                    continue
                }

                val cleanName = sanitizeEntryName(entry.name)
                if (!seenFiles.add(cleanName)) {
                    throw PiMirrorSecurityException("Duplicate archive entry rejected: $cleanName")
                }
                if (entry.size > limits.maxSingleFileBytes) {
                    throw PiMirrorSecurityException(
                        "Entry '$cleanName' declared size exceeds limit (${limits.maxSingleFileBytes})",
                    )
                }

                val outFile = resolveTargetNoSymlink(stagingCanon, stagingPrefix, cleanName)
                val parent = outFile.parentFile
                    ?: throw PiMirrorSecurityException("Missing parent directory for entry: $cleanName")
                ensureNoSymlinkDirs(stagingCanon, parent)
                if (!parent.exists() && !parent.mkdirs() && !parent.isDirectory) {
                    throw IOException("Cannot create parent directory for entry: $cleanName")
                }
                if (isSymlink(outFile)) {
                    throw PiMirrorSecurityException("Symlink destination rejected: $cleanName")
                }

                var entryBytes = 0L
                Files.newOutputStream(
                    outFile.toPath(),
                    StandardOpenOption.CREATE_NEW,
                    StandardOpenOption.WRITE,
                ).use { out ->
                    while (true) {
                        val read = zip.read(buffer)
                        if (read <= 0) break
                        entryBytes += read
                        if (entryBytes > limits.maxSingleFileBytes) {
                            throw PiMirrorSecurityException(
                                "Entry '$cleanName' exceeds single-file limit (${limits.maxSingleFileBytes})",
                            )
                        }
                        totalBytes += read
                        if (totalBytes > limits.maxTotalBytes) {
                            throw PiMirrorSecurityException(
                                "Archive total size exceeds limit (${limits.maxTotalBytes})",
                            )
                        }
                        out.write(buffer, 0, read)
                    }
                }
                extractedFiles++
                zip.closeEntry()
            }
        }

        val entryFile = File(stagingCanon, INTERFACE_JSON)
        if (!entryFile.isFile || isSymlink(entryFile) || entryFile.length() <= 0L) {
            throw PiMirrorSecurityException("Staged PI archive is missing a valid $INTERFACE_JSON")
        }
        return extractedFiles
    }

    /** 递归收集 [piRoot] 下纳入同步的常规文件（不跟随符号链接，跳过纯输出与缓存目录），按相对路径升序排列 */
    internal fun collectSyncFiles(piRoot: File): List<SyncFile> {
        if (!piRoot.isDirectory || isSymlink(piRoot)) return emptyList()
        val rootCanon = piRoot.canonicalFile
        val rootPrefix = rootCanon.path.trimEnd(File.separatorChar) + File.separatorChar
        val result = ArrayList<SyncFile>()

        fun walk(dir: File, relativePrefix: String, depth: Int) {
            val children = dir.listFiles() ?: return
            children.sortBy { it.name }
            for (child in children) {
                if (isSymlink(child)) continue
                val name = child.name
                val lower = name.lowercase(Locale.ROOT)
                if (depth == 0 && child.isDirectory && lower in EXCLUDED_TOP_LEVEL_DIRS) {
                    continue
                }
                val rel = if (relativePrefix.isEmpty()) name else "$relativePrefix/$name"
                if (child.isDirectory) {
                    walk(child, rel, depth + 1)
                    continue
                }
                if (!child.isFile) continue
                if (lower in EXCLUDED_FILE_NAMES || lower.endsWith(".tmp")) continue
                val childCanon = runCatching { child.canonicalFile }.getOrNull() ?: continue
                if (!childCanon.path.startsWith(rootPrefix)) continue
                result += SyncFile(relativePath = rel, file = child)
            }
        }

        walk(rootCanon, "", 0)
        result.sortBy { it.relativePath }
        return result
    }

    internal fun sanitizeEntryName(raw: String): String {
        if (raw.isEmpty()) {
            throw PiMirrorSecurityException("Empty archive entry name")
        }
        for (ch in raw) {
            if (ch == '\u0000' || ch.code < 0x20) {
                throw PiMirrorSecurityException("Control character in archive entry name")
            }
        }
        val unified = raw.replace('\\', '/')
        if (unified.startsWith("/") || DRIVE_PREFIX_REGEX.matches(unified)) {
            throw PiMirrorSecurityException("Absolute path archive entry rejected: $raw")
        }
        val parts = unified.split('/')
        val clean = ArrayList<String>(parts.size)
        for (part in parts) {
            when {
                part.isEmpty() || part == "." -> continue
                part == ".." -> throw PiMirrorSecurityException("Path traversal archive entry rejected: $raw")
                else -> clean += part
            }
        }
        if (clean.isEmpty()) {
            throw PiMirrorSecurityException("Archive entry resolves to empty path: $raw")
        }
        return clean.joinToString("/")
    }

    private fun shouldHashContent(relativePath: String, size: Long): Boolean =
        relativePath == INTERFACE_JSON ||
            relativePath.startsWith("overrides/") ||
            size <= CONTENT_HASH_THRESHOLD_BYTES

    private fun resolveTargetNoSymlink(stagingCanon: File, stagingPrefix: String, cleanName: String): File {
        val rawTarget = File(stagingCanon, cleanName)
        // 先逐级检测已有路径段是否是符号链接，防止 canonicalFile 跟随外部软链逃逸检查前就已触达外部
        ensureNoSymlinkDirs(stagingCanon, rawTarget)
        val canonTarget = rawTarget.canonicalFile
        if (!canonTarget.path.startsWith(stagingPrefix)) {
            throw PiMirrorSecurityException("Archive entry escapes staging directory: $cleanName")
        }
        return canonTarget
    }

    private fun ensureNoSymlinkDirs(stagingCanon: File, target: File) {
        val relPath = runCatching { target.toPath().let { stagingCanon.toPath().relativize(it) } }.getOrNull()
            ?: return
        var cursor = stagingCanon
        for (segment in relPath) {
            val segName = segment.toString()
            if (segName == "..") {
                throw PiMirrorSecurityException("Archive entry escapes staging root")
            }
            cursor = File(cursor, segName)
            if (isSymlink(cursor)) {
                throw PiMirrorSecurityException("Symlink component rejected: $segName")
            }
        }
    }

    /** 解析 Zip extra 字段中的 Info-ZIP ASi Unix 属性，拒绝显式标记为符号链接（S_IFLNK）的条目 */
    private fun rejectSymlinkExtra(entry: ZipEntry) {
        val extra = entry.extra ?: return
        var offset = 0
        while (offset + 4 <= extra.size) {
            val headerId = (extra[offset].toInt() and 0xFF) or ((extra[offset + 1].toInt() and 0xFF) shl 8)
            val dataSize = (extra[offset + 2].toInt() and 0xFF) or ((extra[offset + 3].toInt() and 0xFF) shl 8)
            val dataStart = offset + 4
            if (dataSize < 0 || dataStart + dataSize > extra.size) break
            if (headerId == EXTRA_ID_ASI_UNIX && dataSize >= 6) {
                // ASi Unix extra layout: 4-byte CRC32 + 2-byte mode (little-endian)
                val mode = ByteBuffer.wrap(extra, dataStart + 4, 2)
                    .order(ByteOrder.LITTLE_ENDIAN)
                    .short
                    .toInt() and 0xFFFF
                if ((mode and UNIX_FILE_TYPE_MASK) == UNIX_SYMLINK_MODE) {
                    throw PiMirrorSecurityException("Symlink archive entry rejected: ${entry.name}")
                }
            }
            offset = dataStart + dataSize
        }
    }

    private fun ensureDebugDir(piDir: File) {
        val debugDir = File(piDir, AppFiles.DEBUG_DIR)
        if (!debugDir.exists()) {
            debugDir.mkdirs()
        }
    }

    private fun writeMarkerAtomically(baseDir: File, markerFile: File, content: String, token: String) {
        val tmp = File(baseDir, "$MARKER_TMP_PREFIX$token")
        try {
            tmp.writeText(content, Charsets.UTF_8)
            if (markerFile.exists()) markerFile.delete()
            if (!tmp.renameTo(markerFile)) {
                markerFile.writeText(content, Charsets.UTF_8)
                tmp.delete()
            }
        } finally {
            if (tmp.exists()) tmp.delete()
        }
    }

    private fun cleanupStaleTempEntriesLocked(mirrorBaseDir: File) {
        mirrorBaseDir.listFiles().orEmpty().forEach { child ->
            val name = child.name
            if (name.startsWith(STAGING_PREFIX) ||
                name.startsWith(BACKUP_PREFIX) ||
                name.startsWith(MARKER_TMP_PREFIX)
            ) {
                runCatching { child.deleteRecursively() }
            }
        }
    }

    private fun isSymlink(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)

    private fun ByteArray.toLowerHex(): String {
        val digits = "0123456789abcdef"
        val out = CharArray(size * 2)
        for (i in indices) {
            val v = this[i].toInt() and 0xFF
            out[i * 2] = digits[v ushr 4]
            out[i * 2 + 1] = digits[v and 0x0F]
        }
        return String(out)
    }
}
