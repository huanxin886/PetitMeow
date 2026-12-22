package com.aliothmoon.maafw.project

import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.DeserializationStrategy
import kotlinx.serialization.json.Json
import timber.log.Timber
import java.io.File
import java.io.FilterInputStream
import java.io.IOException
import java.io.InputStream
import java.security.DigestInputStream
import java.security.MessageDigest
import java.util.UUID

/** 流式解压并计算整包 SHA-256 的输出载荷。 */
internal data class ExtractedZipResult(
    val extractedPaths: List<String>,
    val archiveSha256: String,
)

/**
 * 热更新叠加层、AI 模型热更包与自定义资源包共享的 ZIP 摘要解压、单根解包、元数据读取与原子目录切换工具。
 *
 * 将原本在 [HotfixOverlayManager]、[ModelHotfixManager] 与 [ResourcePackManager] 中三处重复的
 * 流式哈希解压、单层外壳目录剥离、基线 SHA 解析与目录回滚/退场逻辑收口到单一实现。
 */
internal object ZipDigestExtractor {

    private const val BUFFER_BYTES = 64 * 1024

    /** 默认过滤 macOS Finder 打包产生的 `__MACOSX` 元数据条目。 */
    val IGNORE_MACOSX_FILTER: (String) -> Boolean = { name ->
        !name.startsWith("__MACOSX/") && name != "__MACOSX"
    }

    /** 生成防并发碰撞的临时目录后缀令牌（时间戳 + 8 位随机段）。 */
    fun uniqueToken(): String =
        "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"

    /**
     * 边安全解压 ZIP 边计算完整输入流（含中央目录与 EOCD）的 64 位小写 SHA-256。
     * 任一阶段抛异常或校验不通过时立即递归清理 [targetDir]，避免残留半成品暂存目录。
     */
    @Throws(IOException::class)
    fun extractZipComputingSha256(
        stream: InputStream,
        targetDir: File,
        expectedSha256: String? = null,
        maxEntries: Int = ZipSafety.DEFAULT_MAX_ENTRIES,
        maxTotalBytes: Long = ZipSafety.DEFAULT_MAX_TOTAL_BYTES,
        entryFilter: (cleanName: String) -> Boolean = IGNORE_MACOSX_FILTER,
        onUnsafeEntry: (UnsafeZipEntryException) -> Throwable = { it },
        onEmptyArchive: () -> Throwable = { PiUnpackException("Archive is empty") },
        onShaMismatch: (expected: String, actual: String) -> Throwable = { expected, actual ->
            IOException("Archive SHA-256 mismatch: expected=$expected actual=$actual")
        },
    ): ExtractedZipResult {
        val normalizedExpected = expectedSha256?.let { raw ->
            normalizeSha256Hex(raw) ?: throw onShaMismatch(raw, "")
        }
        try {
            val digest = MessageDigest.getInstance("SHA-256")
            val digestInput = DigestInputStream(stream, digest)
            val extracted = try {
                ZipSafety.extractSafely(
                    input = NonClosingInputStream(digestInput),
                    destDir = targetDir,
                    maxEntries = maxEntries,
                    maxTotalBytes = maxTotalBytes,
                    entryFilter = entryFilter,
                )
            } catch (e: UnsafeZipEntryException) {
                throw onUnsafeEntry(e)
            }
            // ZipInputStream 读完中央目录前可能停在流末尾之前，继续排空剩余字节以得到精确整包 SHA-256
            drainStream(digestInput)
            val actualSha256 = digest.digest().toLowerHex()
            if (extracted.isEmpty()) {
                throw onEmptyArchive()
            }
            if (normalizedExpected != null && actualSha256 != normalizedExpected) {
                throw onShaMismatch(normalizedExpected, actualSha256)
            }
            return ExtractedZipResult(
                extractedPaths = extracted,
                archiveSha256 = actualSha256,
            )
        } catch (t: Throwable) {
            runCatching { targetDir.deleteRecursively() }
            throw t
        }
    }

    /**
     * 兼容顶层多包一层单一目录的 ZIP 解压布局：
     * - [dir] 已命中 [isAnchorDir] 时直接返回 [dir]；
     * - 否则过滤 `__MACOSX` 后仅存在唯一子目录（且在 [requireChildAnchor] 为 true 时该子目录也命中锚点）时解包进入该子目录；
     * - 其余情况返回 [dir]。
     */
    fun unwrapSingleDirectoryRoot(
        dir: File,
        requireChildAnchor: Boolean = false,
        isAnchorDir: (File) -> Boolean = { false },
    ): File {
        if (isAnchorDir(dir)) return dir
        val top = dir.listFiles().orEmpty().filterNot { it.name == "__MACOSX" }
        if (top.size == 1 && top[0].isDirectory && (!requireChildAnchor || isAnchorDir(top[0]))) {
            return top[0]
        }
        return dir
    }

    /**
     * 原子替换目标目录并在失败时自动回滚旧目录：
     * 1. 若 [targetDir] 已存在，先移至 [backupBaseDir] 下的唯一备份路径；
     * 2. 将 [stagingDir] 移入 [targetDir] 并执行 [onCommit]；
     * 3. 任一步失败即清理半成品并恢复旧备份；成功后在 `finally` 清理旧备份。
     */
    @Throws(IOException::class)
    fun <T> retireDirectoryWithRollback(
        targetDir: File,
        stagingDir: File,
        backupBaseDir: File,
        backupPrefix: String,
        onCommit: () -> T,
    ): T {
        val backupDir = File(backupBaseDir, "$backupPrefix.${uniqueToken()}")
        var movedOldToBackup = false
        var stagingMoveStarted = false
        var committed = false
        try {
            if (targetDir.exists()) {
                AtomicFileStore.moveEntryReplacing(targetDir, backupDir)
                movedOldToBackup = true
            }
            stagingMoveStarted = true
            AtomicFileStore.moveEntryReplacing(stagingDir, targetDir)
            val result = onCommit()
            committed = true
            return result
        } catch (t: Throwable) {
            if (!committed) {
                // 仅在旧目录已迁出或已开始移入新目录时清理半成品，防止移出旧目录失败时误删现有有效目录
                if (stagingMoveStarted) {
                    runCatching { targetDir.deleteRecursively() }
                }
                if (movedOldToBackup && backupDir.exists()) {
                    runCatching { AtomicFileStore.moveEntryReplacing(backupDir, targetDir) }
                        .onFailure { restoreErr ->
                            Timber.e(restoreErr, "Failed to restore previous directory from %s", backupDir.name)
                            t.addSuppressed(restoreErr)
                        }
                }
            }
            throw IOException("Failed to swap ${targetDir.name} into place: ${t.message}", t)
        } finally {
            if (committed && backupDir.exists()) {
                backupDir.deleteRecursively()
            }
        }
    }

    /** 原子改名迁出目录后再递归删除（供热更/模型热更一键回滚共用）；目标不存在返回 false。 */
    fun retireDirectory(
        targetDir: File,
        backupBaseDir: File,
        retirePrefix: String,
    ): Boolean {
        if (!targetDir.exists()) return false
        val retireDir = File(backupBaseDir, "$retirePrefix.${uniqueToken()}")
        val moved = targetDir.renameTo(retireDir)
        if (moved) {
            retireDir.deleteRecursively()
        } else if (!targetDir.deleteRecursively()) {
            Timber.w("Failed to delete directory at %s", targetDir.absolutePath)
            return false
        }
        return true
    }

    /** 读取并解码 JSON 元数据文件；文件缺失或内容损坏时记录日志并返回 `null`。 */
    fun <T> readJsonMetaOrNull(
        file: File,
        deserializer: DeserializationStrategy<T>,
        json: Json = AppJson.Lenient,
    ): T? {
        if (!file.isFile) return null
        return runCatching {
            json.decodeFromString(deserializer, file.readText(Charsets.UTF_8))
        }.onFailure {
            Timber.w(it, "Failed to parse JSON metadata at %s", file.absolutePath)
        }.getOrNull()
    }

    /**
     * 解析当前内置资源包基线清单 SHA-256（供热更退场判定与自定义资源包基线记录共用）。
     * [baseDir] 为包含 `pi.source`、`pi.installed_manifest.json` 的存储根目录（即 `pi/` 父目录）。
     */
    fun resolveBundledBaseSha(baseDir: File, explicitSha: String? = null): String? {
        explicitSha?.trim()?.takeIf(String::isNotEmpty)?.let { return it }
        val prevSource = ResourceFileManager.readTrimmedOrNull(File(baseDir, PiInstaller.PI_SOURCE_NAME))
        return if (prevSource == PiInstaller.SOURCE_BUNDLED) {
            PiManifest.readFileOrNull(File(baseDir, PiManifest.INSTALLED_MANIFEST_NAME))?.manifestSha256
        } else {
            ResourceFileManager.readTrimmedOrNull(File(baseDir, PiManifest.CUSTOM_BASE_VERSION_NAME))
        }
    }

    /** 排空输入流剩余尾部字节，确保外层 [DigestInputStream] 覆盖完整流内容。 */
    fun drainStream(input: InputStream) {
        val buf = ByteArray(BUFFER_BYTES)
        while (input.read(buf) >= 0) {
            // 排空尾部字节，确保 SHA-256 覆盖 ZIP 中央目录与 EOCD
        }
    }

    /** 屏蔽 [ZipInputStream.close] 对底层流的提前关闭，交由外层统一排空并关闭。 */
    class NonClosingInputStream(delegate: InputStream) : FilterInputStream(delegate) {
        override fun close() = Unit
    }
}
