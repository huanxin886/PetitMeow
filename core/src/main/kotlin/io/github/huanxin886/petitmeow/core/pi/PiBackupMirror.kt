package io.github.huanxin886.petitmeow.core.pi

import java.io.File
import java.io.FileOutputStream
import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption

/**
 * Atomic `.bak` mirror for MaaFwApp's `UserConfiguration` DataStore payload.
 * Prevents sudden crash truncation or corruption handlers from silently wiping user PI V2 options back to empty defaults.
 */
object PiBackupMirror {

    fun backupFileFor(primaryFile: File): File =
        File(primaryFile.parentFile, "${primaryFile.name}.bak")

    fun writeVerifiedMirror(primaryFile: File, verifiedJsonText: String) {
        if (verifiedJsonText.isBlank()) return
        val parent = primaryFile.parentFile ?: return
        parent.mkdirs()

        val tempFile = File(parent, "${primaryFile.name}.bak.tmp")
        val backupFile = backupFileFor(primaryFile)
        val bytes = verifiedJsonText.toByteArray(StandardCharsets.UTF_8)

        FileOutputStream(tempFile).use { fos ->
            fos.write(bytes)
            fos.flush()
            // Commit blocks to flash before atomic directory rename so power loss never leaves a half-written backup.
            fos.fd.sync()
        }

        try {
            Files.move(
                tempFile.toPath(),
                backupFile.toPath(),
                StandardCopyOption.ATOMIC_MOVE,
                StandardCopyOption.REPLACE_EXISTING,
            )
        } catch (_: AtomicMoveNotSupportedException) {
            Files.move(
                tempFile.toPath(),
                backupFile.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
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
}
