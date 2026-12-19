package io.github.huanxin886.petitmeow.core.pi

import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.concurrent.atomic.AtomicLong
import kotlin.coroutines.cancellation.CancellationException

/** `.bak` 镜像写入结果：禁止静默吞异常，失败原因可向上传播并被诊断界面观测。 */
data class MirrorWriteResult(
    val ok: Boolean,
    val backupFile: File,
    val bytesWritten: Int = 0,
    val errorCode: String? = null,
    val errorMessage: String? = null,
    val cause: Throwable? = null,
)

/** 主文件与 `.bak` 镜像恢复结果：双损坏必须留证隔离且拒绝静默回落空配置。 */
sealed interface MirrorRecoveryResult<out T> {
    data class RecoveredFromMirror<T>(
        val value: T,
        val backupFile: File,
    ) : MirrorRecoveryResult<T>

    data class DualCorruption<T>(
        val primaryFile: File,
        val backupFile: File,
        val primaryQuarantineFile: File?,
        val mirrorQuarantineFile: File?,
        val primaryError: Throwable,
        val mirrorError: Throwable?,
        val reason: String,
    ) : MirrorRecoveryResult<T>
}

/** 镜像备份写入失败异常（由配置持久化层向上显式暴露，禁止吞掉）。 */
class ConfigMirrorWriteException(
    val errorCode: String,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

/** 主配置与 `.bak` 镜像双份损坏异常：阻止 DataStore 用空配置静默覆盖磁盘原件。 */
class ConfigDualCorruptionException(
    message: String,
    val primaryFile: File,
    val primaryQuarantineFile: File?,
    val mirrorQuarantineFile: File?,
    cause: Throwable? = null,
) : IOException(message, cause)

/**
 * 为 `UserConfiguration` DataStore 维护带 `fsync` 的原子 `.bak` 镜像。
 * 写失败显式返回错误；主文件与 `.bak` 双损坏时隔离留证并拒绝静默覆盖用户配置。
 */
object PiBackupMirror {

    const val ERROR_EMPTY_PAYLOAD = "CONFIG_BACKUP_EMPTY_PAYLOAD"
    const val ERROR_NO_PARENT_DIR = "CONFIG_BACKUP_NO_PARENT_DIR"
    const val ERROR_WRITE_FAILED = "CONFIG_BACKUP_WRITE_FAILED"
    const val ERROR_DUAL_CORRUPTION = "CONFIG_DUAL_CORRUPTION"
    private val tempSeq = AtomicLong(0L)

    fun backupFileFor(primaryFile: File): File =
        File(primaryFile.parentFile, "${primaryFile.name}.bak")

    /** 兼容旧调用点：写入失败时抛出 [ConfigMirrorWriteException] 而非静默忽略。 */
    fun writeVerifiedMirror(primaryFile: File, verifiedJsonText: String) {
        val result = writeVerifiedMirrorChecked(primaryFile, verifiedJsonText)
        if (!result.ok) {
            throw ConfigMirrorWriteException(
                errorCode = result.errorCode ?: ERROR_WRITE_FAILED,
                message = result.errorMessage ?: "Failed to write verified .bak mirror: ${result.backupFile}",
                cause = result.cause,
            )
        }
    }

    /** 显式返回写入结果，供持久化层同时记录可观测诊断状态与决定错误传播。 */
    fun writeVerifiedMirrorChecked(primaryFile: File, verifiedJsonText: String): MirrorWriteResult {
        val backupFile = backupFileFor(primaryFile)
        if (verifiedJsonText.isBlank()) {
            return MirrorWriteResult(
                ok = false,
                backupFile = backupFile,
                errorCode = ERROR_EMPTY_PAYLOAD,
                errorMessage = "Refused to write blank payload to ${backupFile.name}",
            )
        }
        val parent = primaryFile.parentFile
            ?: return MirrorWriteResult(
                ok = false,
                backupFile = backupFile,
                errorCode = ERROR_NO_PARENT_DIR,
                errorMessage = "Primary config file has no parent directory: ${primaryFile.path}",
            )

        val tempFile = File(parent, "${primaryFile.name}.bak.${tempSeq.incrementAndGet()}.tmp")
        return try {
            if (!parent.exists() && !parent.mkdirs()) {
                throw IOException("Failed to create parent directory: ${parent.path}")
            }
            if (backupFile.exists() && backupFile.isDirectory) {
                throw IOException("Backup mirror path is a directory: ${backupFile.path}")
            }
            val bytes = verifiedJsonText.toByteArray(StandardCharsets.UTF_8)
            writeBytesFsyncAndMove(tempFile = tempFile, targetFile = backupFile, bytes = bytes)
            MirrorWriteResult(
                ok = true,
                backupFile = backupFile,
                bytesWritten = bytes.size,
            )
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            runCatching { if (tempFile.isFile) tempFile.delete() }
            MirrorWriteResult(
                ok = false,
                backupFile = backupFile,
                errorCode = ERROR_WRITE_FAILED,
                errorMessage = "Failed to write verified backup mirror ${backupFile.path}: ${e.message ?: e::class.simpleName}",
                cause = e,
            )
        }
    }

    fun <T> recoverFromMirrorOrNull(
        primaryFile: File,
        decoder: (String) -> T,
    ): T? {
        val backup = backupFileFor(primaryFile)
        if (!backup.isFile || backup.length() == 0L) return null
        return runCatching {
            val raw = backup.readText(StandardCharsets.UTF_8)
            if (raw.isBlank()) null else decoder(raw)
        }.getOrNull()
    }

    /**
     * 尝试从 `.bak` 镜像恢复；若主文件与 `.bak` 均损坏或不可读，则拷贝留存两份损坏现场
     * （`<name>.corrupt.<ts>` 与 `<name>.bak.corrupt.<ts>`）并返回 [MirrorRecoveryResult.DualCorruption]，
     * 绝不静默返回空配置覆盖用户磁盘文件。
     */
    fun <T> recoverOrQuarantineDualCorruption(
        primaryFile: File,
        primaryError: Throwable,
        nowEpochMs: Long = System.currentTimeMillis(),
        decoder: (String) -> T,
    ): MirrorRecoveryResult<T> {
        val backupFile = backupFileFor(primaryFile)
        var mirrorError: Throwable? = null
        if (backupFile.isFile && backupFile.length() > 0L) {
            try {
                val raw = backupFile.readText(StandardCharsets.UTF_8)
                if (raw.isNotBlank()) {
                    return MirrorRecoveryResult.RecoveredFromMirror(
                        value = decoder(raw),
                        backupFile = backupFile,
                    )
                }
                mirrorError = IOException("Backup mirror is blank: ${backupFile.path}")
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                mirrorError = e
            }
        } else {
            mirrorError = IOException("Backup mirror missing or empty: ${backupFile.path}")
        }

        val primaryQuarantine = copyForensicSnapshot(primaryFile, "${primaryFile.name}.corrupt.$nowEpochMs")
        val mirrorQuarantine = copyForensicSnapshot(backupFile, "${backupFile.name}.corrupt.$nowEpochMs")
        val reason = buildString {
            append("Both primary config (${primaryFile.name}) and backup mirror (${backupFile.name}) are unreadable; ")
            append("refused silent overwrite. ")
            append("primary=${primaryError.message ?: primaryError::class.simpleName}; ")
            append("mirror=${mirrorError.message ?: mirrorError::class.simpleName}")
        }
        return MirrorRecoveryResult.DualCorruption(
            primaryFile = primaryFile,
            backupFile = backupFile,
            primaryQuarantineFile = primaryQuarantine,
            mirrorQuarantineFile = mirrorQuarantine,
            primaryError = primaryError,
            mirrorError = mirrorError,
            reason = reason,
        )
    }

    internal fun writeTempAndFsync(tempFile: File, bytes: ByteArray) {
        FileOutputStream(tempFile).use { fos ->
            fos.write(bytes)
            fos.flush()
            // 先把数据刷盘再做原子重命名，避免断电留下半截文件
            fos.fd.sync()
        }
        if (!tempFile.isFile || tempFile.length() != bytes.size.toLong()) {
            throw IOException("Atomic temp verification failed: expected ${bytes.size} bytes, got ${tempFile.length()}")
        }
    }

    internal fun atomicMoveVerified(tempFile: File, targetFile: File, expectedBytes: Long) {
        try {
            Files.move(
                tempFile.toPath(),
                targetFile.toPath(),
                StandardCopyOption.ATOMIC_MOVE,
                StandardCopyOption.REPLACE_EXISTING,
            )
        } catch (_: AtomicMoveNotSupportedException) {
            Files.move(
                tempFile.toPath(),
                targetFile.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
            )
        }
        if (!targetFile.isFile || targetFile.length() != expectedBytes) {
            throw IOException("Atomic target verification failed after move: ${targetFile.path}")
        }
    }

    internal fun writeBytesFsyncAndMove(tempFile: File, targetFile: File, bytes: ByteArray) {
        writeTempAndFsync(tempFile, bytes)
        atomicMoveVerified(tempFile, targetFile, bytes.size.toLong())
    }

    private fun copyForensicSnapshot(source: File, targetName: String): File? {
        if (!source.isFile) return null
        val parent = source.parentFile ?: return null
        val target = File(parent, targetName)
        return runCatching {
            Files.copy(source.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            target
        }.getOrNull()
    }
}
