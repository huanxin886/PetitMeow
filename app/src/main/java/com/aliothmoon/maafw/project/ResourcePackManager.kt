package com.aliothmoon.maafw.project

import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import timber.log.Timber
import java.io.File
import java.io.IOException
import java.io.InputStream

/**
 * 本地 `petitmeow-resource.zip` 热导入与恢复内置包管理器。
 *
 * 事务语义：
 * 1. 先经 [ZipSafety.extractSafely] 解压至独立暂存目录，杜绝 zip-slip 路径穿越与中途损坏。
 * 2. 校验 `interface.json` 存在且可解析为 JSON 对象（兼容压缩包外层包了一层单一目录的情况）。
 * 3. 仅替换 `<piRoot>` 下的非 `overrides/` 条目，失败时从备份目录回滚，**绝不触碰 `overrides/`**。
 * 4. 成功后写入 `pi.source=custom`、`pi.roots`、`pi.version`，防止下次启动被内置包静默覆盖。
 */
object ResourcePackManager {

    data class ImportResult(
        val fileCount: Int,
        val rootEntries: Set<String>,
    )

    @OptIn(ExperimentalSerializationApi::class)
    private val lenientJson = Json {
        ignoreUnknownKeys = true
        allowComments = true
        allowTrailingComma = true
    }

    fun isCustomPackInstalled(baseDir: File = AppPaths.ROOT): Boolean {
        val sourceFile = File(baseDir, PiInstaller.PI_SOURCE_NAME)
        return sourceFile.isFile && sourceFile.readText().trim() == PiInstaller.SOURCE_CUSTOM
    }

    @Throws(IOException::class)
    fun importFromUri(
        context: Context,
        uri: Uri,
        versionCode: Int,
        baseDir: File = AppPaths.ROOT,
        bundledManifestSha256: String? = null,
    ): ImportResult {
        val input = context.contentResolver.openInputStream(uri)
            ?: throw IOException("Cannot open selected resource pack URI: $uri")
        return input.use { importFromStream(it, versionCode, baseDir, bundledManifestSha256) }
    }

    @Throws(IOException::class)
    fun importFromStream(
        input: InputStream,
        versionCode: Int,
        baseDir: File = AppPaths.ROOT,
        bundledManifestSha256: String? = null,
    ): ImportResult = synchronized(PiStorageLock) {
        baseDir.mkdirs()
        val stamp = System.currentTimeMillis()
        val staging = File(baseDir, "pi.staging.$stamp")
        val backup = File(baseDir, "pi.backup.$stamp")
        val target = File(baseDir, AppFiles.PI_DIR)
        // 在覆盖已安装清单前先捕捉旧 bundled 指纹，调用方未显式传参时也能记录 custom_base_version
        val fallbackBaseSha = if (bundledManifestSha256.isNullOrBlank()) {
            val prevSource = ResourceFileManager.readTrimmedOrNull(File(baseDir, PiInstaller.PI_SOURCE_NAME))
            if (prevSource == PiInstaller.SOURCE_BUNDLED) {
                PiManifest.readFileOrNull(File(baseDir, PiManifest.INSTALLED_MANIFEST_NAME))?.manifestSha256
            } else {
                ResourceFileManager.readTrimmedOrNull(File(baseDir, PiManifest.CUSTOM_BASE_VERSION_NAME))
            }
        } else {
            bundledManifestSha256.trim()
        }

        var swapStarted = false
        var committed = false

        try {
            val extracted = ZipSafety.extractSafely(input, staging)
            if (extracted.isEmpty()) {
                throw PiUnpackException("Resource archive is empty")
            }

            val payloadRoot = resolvePayloadRoot(staging)
            validateInterfaceJson(File(payloadRoot, INTERFACE_JSON))

            // 收集待替换的非受保护根条目（忽略压缩包内可能误带的 overrides/）
            val incomingChildren = payloadRoot.listFiles()
                ?.filter { it.name !in PiInstaller.PROTECTED_ROOT_ENTRIES }
                .orEmpty()
            if (incomingChildren.isEmpty()) {
                throw PiUnpackException("Resource archive contains no installable entries")
            }

            val metadataFiles = listOf(
                File(baseDir, PiManifest.INSTALLED_MANIFEST_NAME),
                File(baseDir, PiManifest.CUSTOM_BASE_VERSION_NAME),
                File(baseDir, PiInstaller.PI_ROOTS_NAME),
                File(baseDir, PiInstaller.PI_SOURCE_NAME),
                File(baseDir, PiInstaller.PI_MARKER_NAME),
            )
            // 变更前快照全部既有元数据（不存在记 null），以便文件交换或写元数据失败时整体回滚
            val previousMetadata: Map<File, ByteArray?> = metadataFiles.associateWith { file ->
                if (file.isFile) file.readBytes() else null
            }

            target.mkdirs()
            backup.mkdirs()
            val movedOld = mutableListOf<String>()
            val installedNew = mutableListOf<String>()
            swapStarted = true
            try {
                // Step 1: 将现有非受保护条目移入备份目录
                target.listFiles()?.forEach { existing ->
                    if (existing.name !in PiInstaller.PROTECTED_ROOT_ENTRIES) {
                        val destBackup = File(backup, existing.name)
                        moveEntry(existing, destBackup)
                        movedOld += existing.name
                    }
                }
                // Step 2: 将暂存校验通过的新条目移入目标目录
                incomingChildren.forEach { child ->
                    val dest = File(target, child.name)
                    moveEntry(child, dest)
                    installedNew += child.name
                }

                // Step 3: 写入清单与来源/根/版本元数据，纳入同一事务回滚保护
                val noMedia = File(baseDir, ".nomedia")
                if (!noMedia.exists()) runCatching { noMedia.createNewFile() }
                val newRoots = installedNew.toCollection(linkedSetOf())
                val installedManifest = PiManifest.buildFromDirectory(target, includedRoots = newRoots)
                PiManifest.writeAtomically(File(baseDir, PiManifest.INSTALLED_MANIFEST_NAME), installedManifest)
                if (!fallbackBaseSha.isNullOrBlank()) {
                    writeTextAtomically(File(baseDir, PiManifest.CUSTOM_BASE_VERSION_NAME), fallbackBaseSha)
                }
                writeTextAtomically(File(baseDir, PiInstaller.PI_ROOTS_NAME), newRoots.joinToString("\n"))
                writeTextAtomically(File(baseDir, PiInstaller.PI_SOURCE_NAME), PiInstaller.SOURCE_CUSTOM)
                writeTextAtomically(File(baseDir, PiInstaller.PI_MARKER_NAME), versionCode.toString())

                committed = true
                return ImportResult(fileCount = installedManifest.entries.size, rootEntries = newRoots)
            } catch (t: Throwable) {
                val failure = IOException("Failed to swap resource pack: ${t.message}", t)
                // 回滚：清掉已落入的新条目、以非破坏复制恢复旧条目（保留 backup 完整副本）、恢复旧元数据，全程不碰 overrides/
                installedNew.forEach { name ->
                    val installed = File(target, name)
                    if (installed.exists() && !installed.deleteRecursively()) {
                        failure.addSuppressed(IOException("Failed to remove staged entry during rollback: $name"))
                    }
                }
                movedOld.forEach { name ->
                    val srcBackup = File(backup, name)
                    if (srcBackup.exists()) {
                        runCatching { copyEntry(srcBackup, File(target, name)) }
                            .onFailure { rollbackErr -> failure.addSuppressed(rollbackErr) }
                    }
                }
                previousMetadata.forEach { (file, prevBytes) ->
                    runCatching {
                        if (prevBytes != null) {
                            writeBytesAtomically(file, prevBytes)
                        } else if (file.isFile && !file.delete()) {
                            throw IOException("Failed to delete newly created metadata file: ${file.name}")
                        }
                    }.onFailure { rollbackErr -> failure.addSuppressed(rollbackErr) }
                }
                Timber.e(failure, "Resource pack import failed; preserving backup at %s", backup.absolutePath)
                throw failure
            }
        } finally {
            staging.deleteRecursively()
            // 仅在提交成功或尚未进入目录交换阶段时清理 backup；交换/写元数据失败绝不删除旧包备份
            if (committed || !swapStarted) {
                backup.deleteRecursively()
            }
        }
    }

    /** 若根下直接有 interface.json 则用根；否则若仅有一个子目录且含 interface.json 则剥离外层目录 */
    private fun resolvePayloadRoot(staging: File): File {
        if (File(staging, INTERFACE_JSON).isFile) return staging
        val top = staging.listFiles().orEmpty().filterNot { it.name == "__MACOSX" }
        if (top.size == 1 && top[0].isDirectory && File(top[0], INTERFACE_JSON).isFile) {
            return top[0]
        }
        throw PiUnpackException("Resource archive is missing $INTERFACE_JSON")
    }

    private fun validateInterfaceJson(file: File) {
        if (!file.isFile) {
            throw PiUnpackException("Resource archive is missing $INTERFACE_JSON")
        }
        try {
            lenientJson.parseToJsonElement(file.readText()).jsonObject
        } catch (e: Exception) {
            throw PiUnpackException("Invalid $INTERFACE_JSON: ${e.message}")
        }
    }

    private fun moveEntry(src: File, dst: File) {
        dst.deleteRecursively()
        if (src.renameTo(dst)) return
        // 同盘偶发 renameTo 失败（如部分 Android FUSE 外部存储）时退回复制再删
        copyEntry(src, dst)
        src.deleteRecursively()
    }

    private fun copyEntry(src: File, dst: File) {
        dst.deleteRecursively()
        if (!src.copyRecursively(dst, overwrite = true)) {
            throw IOException("Failed to copy ${src.name} to ${dst.absolutePath}")
        }
    }

    private fun writeTextAtomically(file: File, text: String) {
        writeBytesAtomically(file, text.toByteArray(Charsets.UTF_8))
    }

    private fun writeBytesAtomically(file: File, bytes: ByteArray) {
        if (file.isDirectory) {
            throw IOException("Metadata path is a directory: ${file.absolutePath}")
        }
        file.parentFile?.mkdirs()
        val tmp = File(file.parentFile, "${file.name}.tmp.${System.nanoTime()}")
        try {
            tmp.writeBytes(bytes)
            // POSIX/Android 上 renameTo 可原子覆写目标；仅失败时（如 Windows 既有文件）退回先删再改名
            if (tmp.renameTo(file)) return
            if (file.exists() && file.delete() && tmp.renameTo(file)) return
            file.writeBytes(bytes)
            tmp.delete()
        } catch (t: Throwable) {
            tmp.delete()
            throw t
        }
    }

    private const val INTERFACE_JSON = "interface.json"
}
