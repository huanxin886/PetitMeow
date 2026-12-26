package io.github.huanxin886.petitmeow.core.storage

import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import kotlin.coroutines.cancellation.CancellationException

/** 原子写盘结果：禁止静默失败，所有写失败携带明确 `STORAGE_*` 错误码。 */
data class AtomicWriteResult(
    val ok: Boolean,
    val primaryFile: File,
    val backupFile: File? = null,
    val bytesWritten: Int = 0,
    val errorCode: String? = null,
    val errorMessage: String? = null,
    val cause: Throwable? = null,
) {
    fun toErrorInfo(timestampMs: Long = System.currentTimeMillis()): StorageErrorInfo? =
        if (ok) {
            null
        } else {
            StorageErrorInfo(
                errorCode = errorCode ?: StorageErrorCode.IO_WRITE_FAILED,
                path = primaryFile.absolutePath,
                message = errorMessage ?: "Atomic write failed for ${primaryFile.name}",
                timestampMs = timestampMs,
            )
        }
}

/** 原子读盘与恢复结果：显式区分首次空盘、正常读取、回退 `.bak` 恢复与双损坏留证隔离。 */
sealed interface AtomicReadResult<out T> {
    /** 主文件与 `.bak` 均不存在（首次初始化，非错误）。 */
    data object NotFound : AtomicReadResult<Nothing>

    /** 主文件读取与解码正常。 */
    data class Loaded<T>(
        val value: T,
        val sourceFile: File,
    ) : AtomicReadResult<T>

    /** 主文件缺失/截断/损坏，已自动隔离损坏主文件并从 `.bak` 恢复。 */
    data class RecoveredFromBackup<T>(
        val value: T,
        val primaryFile: File,
        val backupFile: File,
        val primaryQuarantineFile: File?,
        val primaryError: Throwable,
        val primaryRepaired: Boolean,
        val repairError: String? = null,
        val errorCode: String = StorageErrorCode.PRIMARY_CORRUPT_RECOVERED,
        val message: String,
    ) : AtomicReadResult<T> {
        fun toErrorInfo(timestampMs: Long = System.currentTimeMillis()): StorageErrorInfo =
            StorageErrorInfo(
                errorCode = errorCode,
                path = primaryFile.absolutePath,
                message = message,
                timestampMs = timestampMs,
                quarantinePath = primaryQuarantineFile?.absolutePath,
            )
    }

    /** 主文件与 `.bak` 均不可读或损坏：已自动改名 `.corrupt.<ts>` 隔离留证，严禁静默覆写归零。 */
    data class Corrupted(
        val primaryFile: File,
        val backupFile: File,
        val primaryQuarantineFile: File?,
        val backupQuarantineFile: File?,
        val primaryError: Throwable,
        val backupError: Throwable?,
        val errorCode: String = StorageErrorCode.DUAL_CORRUPTION,
        val message: String,
        /** 改名隔离前主文件与 `.bak` 是否同时存在（或存在未解除的双损坏哨兵），作为权威双损坏判据。 */
        val hadBothFilesCorrupted: Boolean = primaryQuarantineFile != null && backupQuarantineFile != null,
    ) : AtomicReadResult<Nothing> {
        /** 是否为主文件与 `.bak` 均存在且双双损坏（区别于无 `.bak` 的历史单文件损坏）。 */
        val isDualCorruption: Boolean
            get() = hadBothFilesCorrupted

        fun toErrorInfo(timestampMs: Long = System.currentTimeMillis()): StorageErrorInfo =
            StorageErrorInfo(
                errorCode = errorCode,
                path = primaryFile.absolutePath,
                message = message,
                timestampMs = timestampMs,
                quarantinePath = primaryQuarantineFile?.absolutePath,
                backupQuarantinePath = backupQuarantineFile?.absolutePath,
            )
    }
}

/**
 * 统一原子文件持久化引擎（复用并增强 [PiBackupMirror]）：
 * - 进程内按规范路径加锁并使用唯一临时文件名，防止多线程/迁移/恢复竞争同一 `.tmp`；
 * - 写入严格执行 `tmp -> fsync -> .bak(fsync+atomic move) -> atomic move`；
 * - 读取主文件失败自动回退 `.bak`；主备双损坏自动改名 `<name>.corrupt.<ts>` 留证，绝不静默归零覆写；
 * - 严格放行 [CancellationException] 与 JVM [Error]，严禁将其误判为磁盘损坏。
 */
object AtomicFileStore {

    private val pathLocks = ConcurrentHashMap<String, Any>()
    private val tempSeq = AtomicLong(0L)

    fun backupFileFor(primaryFile: File): File = PiBackupMirror.backupFileFor(primaryFile)

    /** 双损坏持久化哨兵路径：跨重启 / `reload()` / `switchDir()` 保留双损坏写保护直至显式清零或外部恢复合法主文件。 */
    fun dualCorruptionSentinelFileFor(primaryFile: File): File =
        File(primaryFile.parentFile, "${primaryFile.name}.dual_corrupt")

    /** 显式清除双损坏哨兵（仅在 `clearAndUnblockResult` 落盘成功或显式清理时调用）。 */
    fun clearDualCorruptionSentinel(primaryFile: File): Boolean = withFileLock(primaryFile) {
        clearDualCorruptionSentinelLocked(primaryFile)
    }

    /** 比较两个路径是否指向同一规范磁盘位置（全项目统一复用，消除重复实现）。 */
    fun sameCanonicalPath(a: File, b: File): Boolean =
        canonicalKey(a) == canonicalKey(b)

    /**
     * 原子写入 UTF-8 文本文件。
     *
     * 当 [maintainBackup] 为 true 时：
     * - 仅当传入 [existingValidator] 且现有主文件校验通过时，才把旧主文件经 [PiBackupMirror] 写入 `.bak` 作为上一版回滚点；
     * - 首次写入、未提供校验器、或旧主文件校验失败时，用本次待提交的合法 [content] 更新 `.bak`，绝不用损坏主文件覆盖完好 `.bak`。
     */
    fun writeTextAtomic(
        target: File,
        content: String,
        maintainBackup: Boolean = true,
        rejectSymlink: Boolean = false,
        existingValidator: ((String) -> Boolean)? = null,
    ): AtomicWriteResult = withFileLock(target) {
        writeTextAtomicLocked(
            target = target,
            content = content,
            maintainBackup = maintainBackup,
            rejectSymlink = rejectSymlink,
            existingValidator = existingValidator,
        )
    }

    /** 原子写入 UTF-8 文本文件，写失败时直接抛出 [IOException]。 */
    @Throws(IOException::class)
    fun writeTextAtomicOrThrow(
        target: File,
        content: String,
        maintainBackup: Boolean = false,
        rejectSymlink: Boolean = false,
        existingValidator: ((String) -> Boolean)? = null,
    ) {
        val result = writeTextAtomic(
            target = target,
            content = content,
            maintainBackup = maintainBackup,
            rejectSymlink = rejectSymlink,
            existingValidator = existingValidator,
        )
        if (!result.ok) {
            throw IOException(result.errorMessage ?: "Failed to write ${target.name}", result.cause)
        }
    }

    /** 原子写入二进制文件（如 `account_salt.bin` 同步副本、回滚原始字节），严格执行 `tmp -> fsync -> atomic move`。 */
    fun writeBytesAtomic(
        target: File,
        bytes: ByteArray,
        maintainBackup: Boolean = false,
        rejectSymlink: Boolean = false,
    ): AtomicWriteResult = withFileLock(target) {
        val backupFile = if (maintainBackup) backupFileFor(target) else null
        if (bytes.isEmpty()) {
            return@withFileLock AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.IO_WRITE_FAILED,
                errorMessage = "Refused to write empty byte payload to ${target.name}",
            )
        }
        val parent = target.parentFile
            ?: return@withFileLock AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Target file has no parent directory: ${target.path}",
            )
        if (rejectSymlink && isSymlink(target)) {
            return@withFileLock AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Refused to write symbolic link: ${target.path}",
            )
        }

        val tmpFile = uniqueTempFile(parent, target.name)
        try {
            ensureParentDir(parent)
            if (target.exists() && target.isDirectory) {
                throw IOException("Target path is a directory: ${target.path}")
            }
            PiBackupMirror.writeTempAndFsync(tmpFile, bytes)

            if (maintainBackup) {
                val bakTarget = backupFile!!
                val bakBytes = if (target.isFile && target.length() > 0L) {
                    runCatching { target.readBytes() }.getOrNull()?.takeIf { it.isNotEmpty() } ?: bytes
                } else {
                    bytes
                }
                val bakTmp = uniqueTempFile(parent, "${target.name}.bak")
                try {
                    PiBackupMirror.writeBytesFsyncAndMove(bakTmp, bakTarget, bakBytes)
                } catch (bakErr: Exception) {
                    runCatching { if (bakTmp.isFile) bakTmp.delete() }
                    runCatching { if (tmpFile.isFile) tmpFile.delete() }
                    if (bakErr is CancellationException) throw bakErr
                    return@withFileLock AtomicWriteResult(
                        ok = false,
                        primaryFile = target,
                        backupFile = bakTarget,
                        errorCode = StorageErrorCode.BACKUP_MIRROR_FAILED,
                        errorMessage = "Failed to write binary .bak for ${target.name}: ${bakErr.message ?: bakErr::class.simpleName}",
                        cause = bakErr,
                    )
                }
            }

            PiBackupMirror.atomicMoveVerified(tmpFile, target, bytes.size.toLong())
            AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = backupFile,
                bytesWritten = bytes.size,
            )
        } catch (e: Exception) {
            runCatching { if (tmpFile.isFile) tmpFile.delete() }
            if (e is CancellationException) throw e
            AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.IO_WRITE_FAILED,
                errorMessage = "Failed to atomically write bytes to ${target.path}: ${e.message ?: e::class.simpleName}",
                cause = e,
            )
        }
    }

    /** 原子写入二进制文件，写失败时直接抛出 [IOException]。 */
    @Throws(IOException::class)
    fun writeBytesAtomicOrThrow(
        target: File,
        bytes: ByteArray,
        maintainBackup: Boolean = false,
        rejectSymlink: Boolean = false,
    ) {
        val result = writeBytesAtomic(
            target = target,
            bytes = bytes,
            maintainBackup = maintainBackup,
            rejectSymlink = rejectSymlink,
        )
        if (!result.ok) {
            throw IOException(result.errorMessage ?: "Failed to write ${target.name}", result.cause)
        }
    }

    /**
     * 原子流式写盘（适用于位图压缩/大文件拷贝，避免整块先缓存进内存）：
     * 严格执行 `unique .tmp -> writer -> flush + fsync -> (optional .bak) -> atomic move`。
     * 当 [writer] 返回 `false`、抛异常或产出 0 字节时自动清理临时文件并返回失败结果。
     */
    fun writeStreamAtomic(
        target: File,
        maintainBackup: Boolean = false,
        rejectSymlink: Boolean = false,
        allowEmpty: Boolean = false,
        writer: (OutputStream) -> Boolean,
    ): AtomicWriteResult = withFileLock(target) {
        val backupFile = if (maintainBackup) backupFileFor(target) else null
        val parent = target.parentFile
            ?: return@withFileLock AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Target file has no parent directory: ${target.path}",
            )
        if (rejectSymlink && isSymlink(target)) {
            return@withFileLock AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Refused to write symbolic link: ${target.path}",
            )
        }

        val tmpFile = uniqueTempFile(parent, target.name)
        try {
            ensureParentDir(parent)
            if (target.exists() && target.isDirectory) {
                throw IOException("Target path is a directory: ${target.path}")
            }
            FileOutputStream(tmpFile).use { fos ->
                if (!writer(fos)) {
                    throw IOException("Stream writer aborted for ${target.name}")
                }
                fos.flush()
                fos.fd.sync()
            }
            val written = tmpFile.length()
            if (!tmpFile.isFile || (!allowEmpty && written <= 0L)) {
                throw IOException("Refused to commit empty stream payload to ${target.name}")
            }

            if (maintainBackup) {
                val bakTarget = backupFile!!
                val bakTmp = uniqueTempFile(parent, "${target.name}.bak")
                try {
                    val srcForBak = if (target.isFile && target.length() > 0L) target else tmpFile
                    val expectedBakBytes = srcForBak.length()
                    FileOutputStream(bakTmp).use { fos ->
                        srcForBak.inputStream().use { input -> input.copyTo(fos) }
                        fos.flush()
                        fos.fd.sync()
                    }
                    PiBackupMirror.atomicMoveVerified(bakTmp, bakTarget, expectedBakBytes)
                } catch (bakErr: Exception) {
                    runCatching { if (bakTmp.isFile) bakTmp.delete() }
                    runCatching { if (tmpFile.isFile) tmpFile.delete() }
                    if (bakErr is CancellationException) throw bakErr
                    return@withFileLock AtomicWriteResult(
                        ok = false,
                        primaryFile = target,
                        backupFile = bakTarget,
                        errorCode = StorageErrorCode.BACKUP_MIRROR_FAILED,
                        errorMessage = "Failed to write stream .bak for ${target.name}: ${bakErr.message ?: bakErr::class.simpleName}",
                        cause = bakErr,
                    )
                }
            }

            PiBackupMirror.atomicMoveVerified(tmpFile, target, written)
            AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = backupFile,
                bytesWritten = written.coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        } catch (e: Exception) {
            runCatching { if (tmpFile.isFile) tmpFile.delete() }
            if (e is CancellationException) throw e
            AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.IO_WRITE_FAILED,
                errorMessage = "Failed to atomically stream-write ${target.path}: ${e.message ?: e::class.simpleName}",
                cause = e,
            )
        }
    }

    /**
     * 同卷安全替换文件或目录（资源包热导入与校准目录切换共用）：
     * 1. 先校验源路径存在，防止空源误毁既有目标；
     * 2. 若目标已存在，先挪至同目录唯一备份路径再移入新源，成功后删备份，任一步失败清理半成品并尽力回滚原目标。
     */
    @Throws(IOException::class)
    fun moveEntryReplacing(src: File, dst: File) {
        if (!src.exists()) {
            throw IOException("Source does not exist: ${src.path}")
        }
        if (sameCanonicalPath(src, dst)) return
        val dstParent = dst.parentFile
            ?: throw IOException("Destination has no parent directory: ${dst.path}")
        ensureParentDir(dstParent)

        var dstBak: File? = null
        if (dst.exists()) {
            val backup = File(dstParent, "${dst.name}.${tempSeq.incrementAndGet()}.replace_bak")
            moveEntryUnchecked(dst, backup)
            dstBak = backup
        }

        try {
            moveEntryUnchecked(src, dst)
        } catch (t: Throwable) {
            runCatching { if (dst.exists()) dst.deleteRecursively() }
            if (dstBak != null && dstBak.exists()) {
                runCatching { moveEntryUnchecked(dstBak, dst) }
                    .onFailure { rollbackErr -> t.addSuppressed(rollbackErr) }
            }
            throw t
        }

        if (dstBak != null && dstBak.exists()) {
            runCatching { dstBak.deleteRecursively() }
        }
    }

    @Throws(IOException::class)
    private fun moveEntryUnchecked(src: File, dst: File) {
        if (src.renameTo(dst)) return
        if (!src.copyRecursively(dst, overwrite = true)) {
            throw IOException("Failed to move ${src.name} -> ${dst.name}")
        }
        if (!src.deleteRecursively() && src.exists()) {
            throw IOException("Failed to remove source after copy fallback: ${src.path}")
        }
    }

    /**
     * 读取并解码文本文件（在目标路径互斥锁下执行，防止修复回写与并发写盘竞争）：
     * - 主备均不存在 -> [AtomicReadResult.NotFound]；
     * - 主文件完好 -> [AtomicReadResult.Loaded]；
     * - 主文件缺失/损坏且 `.bak` 完好 -> 隔离损坏主文件为 `.corrupt.<ts>`，可选回写主文件并显式上报修复结果；
     * - 主备双损坏（或主坏且无可用 `.bak`） -> 改名 `.corrupt.<ts>` 留证，绝不覆写归零，返回 [AtomicReadResult.Corrupted]。
     */
    fun <T> readText(
        primaryFile: File,
        nowEpochMs: Long = System.currentTimeMillis(),
        repairPrimaryFromBackup: Boolean = true,
        decoder: (String) -> T,
    ): AtomicReadResult<T> = withFileLock(primaryFile) {
        val backupFile = backupFileFor(primaryFile)
        val sentinelFile = dualCorruptionSentinelFileFor(primaryFile)
        // 必须在隔离改名之前采样存在性，避免 quarantineByRename 失败时把真双损坏误判为单文件损坏
        val primaryExisted = primaryFile.exists()
        val backupExisted = backupFile.exists()
        val sentinelExisted = sentinelFile.exists()
        if (!primaryExisted && !backupExisted) {
            if (sentinelExisted) {
                val sentinelInfo = readDualCorruptionSentinelLocked(primaryFile, sentinelFile)
                val sentinelErr = IOException(sentinelInfo.message)
                return@withFileLock AtomicReadResult.Corrupted(
                    primaryFile = primaryFile,
                    backupFile = backupFile,
                    primaryQuarantineFile = sentinelInfo.primaryQuarantineFile,
                    backupQuarantineFile = sentinelInfo.backupQuarantineFile,
                    primaryError = sentinelErr,
                    backupError = sentinelErr,
                    message = sentinelInfo.message,
                    hadBothFilesCorrupted = true,
                )
            }
            return@withFileLock AtomicReadResult.NotFound
        }

        var primaryError: Throwable? = null
        if (primaryFile.isFile) {
            try {
                val raw = primaryFile.readText(StandardCharsets.UTF_8)
                if (raw.isNotBlank()) {
                    val value = decoder(raw)
                    // 外部放回合法主文件并干净解码后自动清除旧双损坏哨兵
                    if (sentinelExisted) {
                        clearDualCorruptionSentinelLocked(primaryFile)
                    }
                    return@withFileLock AtomicReadResult.Loaded(value = value, sourceFile = primaryFile)
                }
                primaryError = IOException("Primary file is blank: ${primaryFile.path}")
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                primaryError = e
            }
        } else {
            primaryError = IOException("Primary file missing or not regular file: ${primaryFile.path}")
        }

        var backupError: Throwable? = null
        if (backupFile.isFile && backupFile.length() > 0L) {
            try {
                val raw = backupFile.readText(StandardCharsets.UTF_8)
                if (raw.isNotBlank()) {
                    val value = decoder(raw)
                    val quarantine = if (primaryFile.isFile) {
                        quarantineByRename(primaryFile, "${primaryFile.name}.corrupt.$nowEpochMs")
                    } else {
                        null
                    }
                    var repaired = false
                    var repairErr: String? = null
                    if (repairPrimaryFromBackup) {
                        // 仅回写主文件，不动已验证的 .bak 镜像；显式记录回写失败避免静默缺失主文件
                        val writeRes = writeTextAtomicLocked(
                            target = primaryFile,
                            content = raw,
                            maintainBackup = false,
                        )
                        repaired = writeRes.ok
                        if (!writeRes.ok) {
                            repairErr = writeRes.errorMessage ?: "Failed to repair primary from backup"
                        }
                    }
                    val detail = buildString {
                        append("Recovered ${primaryFile.name} from ${backupFile.name} after primary decode failure: ")
                        append(primaryError.message ?: primaryError::class.simpleName)
                        if (repairErr != null) {
                            append("; primary repair failed: $repairErr")
                        }
                    }
                    return@withFileLock AtomicReadResult.RecoveredFromBackup(
                        value = value,
                        primaryFile = primaryFile,
                        backupFile = backupFile,
                        primaryQuarantineFile = quarantine,
                        primaryError = primaryError,
                        primaryRepaired = repaired,
                        repairError = repairErr,
                        message = detail,
                    )
                }
                backupError = IOException("Backup file is blank: ${backupFile.path}")
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                backupError = e
            }
        } else {
            backupError = IOException("Backup file missing or empty: ${backupFile.path}")
        }

        // 主备双损坏（或既往未解除的双损坏哨兵仍在）：改名隔离留证并持久化哨兵，绝不静默归零覆写
        val isDual = (primaryExisted && backupExisted) || sentinelExisted
        val priorSentinelInfo = if (sentinelExisted) readDualCorruptionSentinelLocked(primaryFile, sentinelFile) else null
        val primaryQuarantine = if (primaryFile.isFile) {
            quarantineByRename(primaryFile, "${primaryFile.name}.corrupt.$nowEpochMs")
        } else {
            null
        }
        val backupQuarantine = if (backupFile.isFile) {
            quarantineByRename(backupFile, "${backupFile.name}.corrupt.$nowEpochMs")
        } else {
            null
        }
        val effectivePrimaryQuarantine = primaryQuarantine ?: priorSentinelInfo?.primaryQuarantineFile
        val effectiveBackupQuarantine = backupQuarantine ?: priorSentinelInfo?.backupQuarantineFile
        val reason = buildString {
            append("Both primary (${primaryFile.name}) and backup (${backupFile.name}) are unreadable; ")
            append("quarantined without silent reset. ")
            append("primary=${primaryError.message ?: primaryError::class.simpleName}; ")
            append("backup=${backupError.message ?: backupError::class.simpleName}")
        }
        if (isDual) {
            writeDualCorruptionSentinelLocked(
                primaryFile = primaryFile,
                primaryQuarantine = effectivePrimaryQuarantine,
                backupQuarantine = effectiveBackupQuarantine,
                message = reason,
            )
        }
        AtomicReadResult.Corrupted(
            primaryFile = primaryFile,
            backupFile = backupFile,
            primaryQuarantineFile = effectivePrimaryQuarantine,
            backupQuarantineFile = effectiveBackupQuarantine,
            primaryError = primaryError,
            backupError = backupError,
            message = reason,
            hadBothFilesCorrupted = isDual,
        )
    }

    /** 显式删除主文件及配套 `.bak` / `.dual_corrupt` / 残留 `.tmp`，避免已删除条目下次从 `.bak` 复活或残留旧哨兵。 */
    fun deleteWithBackup(primaryFile: File): Boolean = withFileLock(primaryFile) {
        val parent = primaryFile.parentFile
        val backupFile = backupFileFor(primaryFile)
        val primaryGone = !primaryFile.exists() || primaryFile.delete()
        val backupGone = !backupFile.exists() || backupFile.delete()
        val sentinelGone = clearDualCorruptionSentinelLocked(primaryFile)
        if (parent != null && parent.isDirectory) {
            val tmpPrefix = "${primaryFile.name}."
            parent.listFiles { f -> f.isFile && f.name.startsWith(tmpPrefix) && f.name.endsWith(".tmp") }
                .orEmpty()
                .forEach { runCatching { it.delete() } }
        }
        primaryGone && backupGone && sentinelGone
    }

    /** 将损坏文件通过改名移至隔离文件名，保证不覆盖历史证物并校验原件移除。 */
    fun quarantineByRename(source: File, baseTargetName: String): File? {
        if (!source.isFile) return null
        val parent = source.parentFile ?: return null
        val target = allocateUniqueQuarantineTarget(parent, baseTargetName)
        return try {
            try {
                Files.move(
                    source.toPath(),
                    target.toPath(),
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(source.toPath(), target.toPath())
            }
            target
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            // 部分文件系统跨句柄重命名失败时降级为复制到不重名新目标再删除原件
            try {
                val fallbackTarget = if (target.exists()) allocateUniqueQuarantineTarget(parent, baseTargetName) else target
                Files.copy(source.toPath(), fallbackTarget.toPath())
                if (!source.delete() && source.exists()) {
                    return null
                }
                fallbackTarget
            } catch (copyErr: Exception) {
                if (copyErr is CancellationException) throw copyErr
                null
            }
        }
    }

    private fun writeTextAtomicLocked(
        target: File,
        content: String,
        maintainBackup: Boolean,
        rejectSymlink: Boolean = false,
        existingValidator: ((String) -> Boolean)? = null,
    ): AtomicWriteResult {
        val backupFile = if (maintainBackup) backupFileFor(target) else null
        if (content.isBlank()) {
            return AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.IO_WRITE_FAILED,
                errorMessage = "Refused to write blank payload to ${target.name}",
            )
        }
        val parent = target.parentFile
            ?: return AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Target file has no parent directory: ${target.path}",
            )
        if (rejectSymlink && isSymlink(target)) {
            return AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.PATH_UNSAFE,
                errorMessage = "Refused to write symbolic link: ${target.path}",
            )
        }

        val tmpFile = uniqueTempFile(parent, target.name)
        return try {
            ensureParentDir(parent)
            if (target.exists() && target.isDirectory) {
                throw IOException("Target path is a directory: ${target.path}")
            }
            val bytes = content.toByteArray(StandardCharsets.UTF_8)
            // Step 1: 写唯一临时文件并 fsync 刷盘
            PiBackupMirror.writeTempAndFsync(tmpFile, bytes)

            // Step 2: 维护原子 .bak 备份（同样走 .bak.<seq>.tmp -> fsync -> atomic move）
            if (maintainBackup) {
                val backupPayload = selectBackupPayload(target, content, existingValidator)
                val mirrorResult = PiBackupMirror.writeVerifiedMirrorChecked(target, backupPayload)
                if (!mirrorResult.ok) {
                    runCatching { if (tmpFile.isFile) tmpFile.delete() }
                    return AtomicWriteResult(
                        ok = false,
                        primaryFile = target,
                        backupFile = mirrorResult.backupFile,
                        errorCode = StorageErrorCode.BACKUP_MIRROR_FAILED,
                        errorMessage = mirrorResult.errorMessage ?: "Failed to update .bak mirror for ${target.name}",
                        cause = mirrorResult.cause,
                    )
                }
            }

            // Step 3: 原子替换主文件并校验长度
            PiBackupMirror.atomicMoveVerified(tmpFile, target, bytes.size.toLong())
            AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = backupFile,
                bytesWritten = bytes.size,
            )
        } catch (e: Exception) {
            runCatching { if (tmpFile.isFile) tmpFile.delete() }
            if (e is CancellationException) throw e
            AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = backupFile,
                errorCode = StorageErrorCode.IO_WRITE_FAILED,
                errorMessage = "Failed to atomically write ${target.path}: ${e.message ?: e::class.simpleName}",
                cause = e,
            )
        }
    }

    private fun selectBackupPayload(
        target: File,
        newContent: String,
        existingValidator: ((String) -> Boolean)?,
    ): String {
        // 未提供校验器时严禁盲信既有主文件，避免把损坏主文件拷进完好 .bak
        if (existingValidator == null || !target.isFile || target.length() == 0L) return newContent
        val existingText = try {
            target.readText(StandardCharsets.UTF_8)
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            null
        }
        if (existingText.isNullOrBlank()) return newContent
        val valid = try {
            existingValidator(existingText)
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            false
        }
        return if (valid) existingText else newContent
    }

    private fun allocateUniqueQuarantineTarget(parent: File, baseTargetName: String): File {
        var target = File(parent, baseTargetName)
        var suffix = 1
        while (target.exists() && suffix < 100) {
            target = File(parent, "$baseTargetName.$suffix")
            suffix++
        }
        if (target.exists()) {
            target = File(parent, "$baseTargetName.${System.nanoTime()}.${UUID.randomUUID().toString().take(8)}")
        }
        return target
    }

    private fun uniqueTempFile(parent: File, baseName: String): File =
        File(parent, "$baseName.${tempSeq.incrementAndGet()}.tmp")

    private fun ensureParentDir(parent: File) {
        if (parent.exists()) {
            if (!parent.isDirectory) {
                throw IOException("Parent path is not a directory: ${parent.path}")
            }
            return
        }
        if (!parent.mkdirs() && !parent.isDirectory) {
            throw IOException("Failed to create parent directory: ${parent.path}")
        }
    }

    private fun canonicalKey(file: File): String =
        runCatching { file.canonicalPath }.getOrDefault(file.absolutePath)

    private inline fun <T> withFileLock(file: File, block: () -> T): T {
        val lockObj = pathLocks.computeIfAbsent(canonicalKey(file)) { Any() }
        return synchronized(lockObj, block)
    }

    private data class DualCorruptionSentinelInfo(
        val primaryQuarantineFile: File?,
        val backupQuarantineFile: File?,
        val message: String,
    )

    private fun writeDualCorruptionSentinelLocked(
        primaryFile: File,
        primaryQuarantine: File?,
        backupQuarantine: File?,
        message: String,
    ) {
        val sentinelFile = dualCorruptionSentinelFileFor(primaryFile)
        val singleLineMessage = message.replace('\r', ' ').replace('\n', ' ').trim()
        val payload = buildString {
            append("primaryQuarantine=").append(primaryQuarantine?.absolutePath.orEmpty()).append('\n')
            append("backupQuarantine=").append(backupQuarantine?.absolutePath.orEmpty()).append('\n')
            append("message=").append(singleLineMessage).append('\n')
        }
        // 哨兵落盘失败不可掩盖既有 Corrupted 返回（例如目录只读时仍须返回 hadBothFilesCorrupted=true）
        runCatching {
            writeTextAtomicLocked(
                target = sentinelFile,
                content = payload,
                maintainBackup = false,
            )
        }
    }

    private fun readDualCorruptionSentinelLocked(
        primaryFile: File,
        sentinelFile: File,
    ): DualCorruptionSentinelInfo {
        val fallbackMessage = "Unresolved dual corruption for ${primaryFile.name} (sentinel present: ${sentinelFile.name})"
        val lines = try {
            if (sentinelFile.isFile) sentinelFile.readLines(StandardCharsets.UTF_8) else emptyList()
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            emptyList()
        }
        var primaryQuarantine: File? = null
        var backupQuarantine: File? = null
        var message: String? = null
        for (line in lines) {
            when {
                line.startsWith("primaryQuarantine=") -> {
                    val path = line.removePrefix("primaryQuarantine=").trim()
                    if (path.isNotEmpty()) primaryQuarantine = File(path)
                }
                line.startsWith("backupQuarantine=") -> {
                    val path = line.removePrefix("backupQuarantine=").trim()
                    if (path.isNotEmpty()) backupQuarantine = File(path)
                }
                line.startsWith("message=") -> {
                    val msg = line.removePrefix("message=").trim()
                    if (msg.isNotEmpty()) message = msg
                }
            }
        }
        return DualCorruptionSentinelInfo(
            primaryQuarantineFile = primaryQuarantine,
            backupQuarantineFile = backupQuarantine,
            message = message ?: fallbackMessage,
        )
    }

    private fun clearDualCorruptionSentinelLocked(primaryFile: File): Boolean {
        val sentinelFile = dualCorruptionSentinelFileFor(primaryFile)
        return !sentinelFile.exists() || runCatching { sentinelFile.delete() }.getOrDefault(false)
    }

    private fun isSymlink(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)
}
