package com.aliothmoon.maafw.project

import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.update.UpdateVersion
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import timber.log.Timber
import java.io.File
import java.io.FilterInputStream
import java.io.IOException
import java.io.InputStream
import java.security.DigestInputStream
import java.security.MessageDigest
import java.time.Instant
import java.util.UUID

/**
 * 独立 Hotfix Overlay 轻量热更新管理器（落盘 `<piRoot>/hotfix/`）。
 *
 * 事务与安全不变量：
 * 1. 全程隔离于 `<piRoot>/hotfix/`，绝不触碰 `<piRoot>/resource/` 内置 ONNX 模型与 `<piRoot>/overrides/`；
 * 2. 安装前在独立 `pi.hotfix.staging.<ts>` 经 [ZipSafety.extractSafely] 与 [HotfixSecurityGates] 跑完五重门禁；
 * 3. 仅在五重门禁全部通过后原子 swap 替换 `<piRoot>/hotfix/`，任意失败自动恢复旧热更并清理 staging；
 * 4. 向后兼容无 `hotfix.json` 的 `*-lite.zip` 精简资源包；APK 升级内置版本 `>=` 当前热更版本时自动退场。
 */
object HotfixOverlayManager {

    private const val INTERFACE_JSON = "interface.json"
    private const val MANIFEST_JSON = "manifest.json"
    private const val BUFFER_BYTES = 64 * 1024

    fun hotfixDir(piRoot: File): File = File(piRoot, HotfixConstants.HOTFIX_DIR_NAME)

    fun metaFile(piRoot: File): File = File(hotfixDir(piRoot), HotfixConstants.HOTFIX_META_FILE_NAME)

    /** 读取当前已安装热更元数据；无热更或元数据损坏返回 null。 */
    fun readInstalledMeta(baseDir: File = AppPaths.ROOT): HotfixInstalledMeta? =
        readInstalledMetaFromPiRoot(File(baseDir, AppFiles.PI_DIR))

    fun readInstalledMetaFromPiRoot(piRoot: File): HotfixInstalledMeta? {
        val file = metaFile(piRoot)
        if (!file.isFile) return null
        return runCatching {
            AppJson.Lenient.decodeFromString(HotfixInstalledMeta.serializer(), file.readText(Charsets.UTF_8))
        }.onFailure {
            Timber.w(it, "Failed to parse hotfix metadata at %s", file.absolutePath)
        }.getOrNull()
    }

    /**
     * 返回当前 `<piRoot>/hotfix/` 生效指纹（`archiveSha256`）或 `null`。
     * 供 `MaaRunner` / `LocalAccessibilityRunnerPort` 精准判定同路径热更升级并重建 `MaaResource`。
     */
    fun currentFingerprint(piRoot: File): String? {
        val dir = hotfixDir(piRoot)
        if (!dir.isDirectory) return null
        return readInstalledMetaFromPiRoot(piRoot)
            ?.archiveSha256
            ?.trim()
            ?.takeIf(String::isNotEmpty)
    }

    /**
     * 组合热更指纹（配置热更 `pi/hotfix/` + 模型热更 `pi/model-hotfix/`），
     * 供 `MaaRunner` 与 `LocalAccessibilityRunnerPort` 在任一层更新或回滚后强制重建 `MaaResource`。
     */
    fun combinedOverlayFingerprint(piRoot: File): String? {
        val configFp = currentFingerprint(piRoot)
        val modelFp = ModelHotfixManager.currentFingerprint(piRoot)
        if (configFp == null && modelFp == null) return null
        return "cfg=${configFp.orEmpty()}|mdl=${modelFp.orEmpty()}"
    }

    /** 从本地 ZIP 文件安装热更包（在线下载后先校验整包 SHA-256 再解压，降低解析不可信 ZIP 攻击面）。 */
    @Throws(IOException::class)
    fun installFromFile(
        zipFile: File,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        expectedArchiveSha256: String? = null,
        baseDir: File = AppPaths.ROOT,
        baseBundledManifestSha256: String? = null,
        policy: HotfixInstallPolicy = HotfixInstallPolicy(),
    ): HotfixInstallResult = synchronized(PiStorageLock) {
        if (!zipFile.isFile) {
            throw IOException("Hotfix archive does not exist: ${zipFile.absolutePath}")
        }
        val (_, actualSha) = PiManifest.sha256OfFile(zipFile)
        HotfixSecurityGates.verifyArchiveSha256(
            actualSha256 = actualSha,
            expectedRaw = expectedArchiveSha256,
            requireDigest = policy.requireArchiveSha256 || source != HotfixSource.LOCAL_ZIP,
        )
        zipFile.inputStream().use { input ->
            installFromStreamLocked(
                input = input,
                source = source,
                expectedArchiveSha256 = actualSha,
                baseDir = baseDir,
                baseBundledManifestSha256 = baseBundledManifestSha256,
                policy = policy,
            )
        }
    }

    /** 从任意输入流安装热更包（自动在 staging 中流式计算全包 SHA-256 并跑完五重门禁）。 */
    @Throws(IOException::class)
    fun installFromStream(
        input: InputStream,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        expectedArchiveSha256: String? = null,
        baseDir: File = AppPaths.ROOT,
        baseBundledManifestSha256: String? = null,
        policy: HotfixInstallPolicy = HotfixInstallPolicy(),
    ): HotfixInstallResult = synchronized(PiStorageLock) {
        installFromStreamLocked(
            input = input,
            source = source,
            expectedArchiveSha256 = expectedArchiveSha256,
            baseDir = baseDir,
            baseBundledManifestSha256 = baseBundledManifestSha256,
            policy = policy,
        )
    }

    /** 从 SAF URI 导入本地热更包。 */
    @Throws(IOException::class)
    fun installFromUri(
        context: Context,
        uri: Uri,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        expectedArchiveSha256: String? = null,
        baseDir: File = AppPaths.ROOT,
        baseBundledManifestSha256: String? = null,
        policy: HotfixInstallPolicy = HotfixInstallPolicy(),
    ): HotfixInstallResult {
        val stream = context.contentResolver.openInputStream(uri)
            ?: throw IOException("Cannot open hotfix archive URI: $uri")
        return stream.use {
            installFromStream(
                input = it,
                source = source,
                expectedArchiveSha256 = expectedArchiveSha256,
                baseDir = baseDir,
                baseBundledManifestSha256 = baseBundledManifestSha256,
                policy = policy,
            )
        }
    }

    /** 一键毫秒回滚至纯净内置包：原子移出 `<piRoot>/hotfix/` 后清理，绝不触碰内置资源与 `overrides/`。 */
    fun rollbackToBundled(baseDir: File = AppPaths.ROOT): Boolean = synchronized(PiStorageLock) {
        rollbackToBundledLocked(baseDir)
    }

    /**
     * 内置资源包更新后调用：
     * - 同基线 SHA-256 绝不退场；
     * - 基线 SHA-256 变更且热更为合成非 semver 版本（如 `lite-<hash>`）时自动退场清理过期热更；
     * - 缺失基线 SHA-256 时仅在 `bundledVer > hotfixVer` 严格大于时退场，避免同版本修复误清热更；
     * - 有基线 SHA-256 且已变更、且 `bundledVer >= hotfixVer` 时自动退场。
     */
    fun retireIfSupersededByBundled(
        baseDir: File = AppPaths.ROOT,
        currentBundledSha: String?,
        currentBundledVersion: String?,
    ): Boolean = synchronized(PiStorageLock) {
        val meta = readInstalledMeta(baseDir) ?: return@synchronized false
        val newSha = currentBundledSha?.trim().orEmpty()
        if (newSha.isEmpty()) return@synchronized false
        val baseSha = meta.baseBundledManifestSha256?.trim()?.takeIf(String::isNotEmpty)
        if (baseSha != null && newSha == baseSha) return@synchronized false

        val hotfixVer = UpdateVersion.parse(meta.hotfixVersion)
        val newVerRaw = currentBundledVersion?.trim().orEmpty()
        val shouldRetire = if (hotfixVer == null) {
            baseSha != null && baseSha != newSha
        } else {
            val bundledVer = UpdateVersion.parse(newVerRaw) ?: return@synchronized false
            if (baseSha == null) bundledVer > hotfixVer else bundledVer >= hotfixVer
        }
        if (!shouldRetire) return@synchronized false

        val retired = rollbackToBundledLocked(baseDir)
        if (retired) {
            Timber.i(
                "Retired superseded hotfix overlay v%s after bundled update to v%s (sha=%s)",
                meta.hotfixVersion,
                newVerRaw.ifEmpty { "unknown" },
                newSha.take(12),
            )
        }
        retired
    }

    /** 从内置 `<piRoot>/interface.json` 读取白名单 Sentry DSN（不读取 hotfix 叠加层）；缺失或未配置返回空串。 */
    internal fun readBundledSentryDsnFromPiRoot(piRoot: File): String {
        val file = File(piRoot, INTERFACE_JSON)
        if (!file.isFile) return ""
        return runCatching {
            val root = AppJson.Lenient.parseToJsonElement(file.readText(Charsets.UTF_8)).jsonObject
            val telemetry = root["telemetry"] as? JsonObject ?: return@runCatching ""
            val sentry = telemetry["sentry"] as? JsonObject ?: return@runCatching ""
            val prim = sentry["dsn"] as? JsonPrimitive ?: return@runCatching ""
            if (prim.isString) prim.content.trim() else ""
        }.getOrDefault("")
    }

    /** 从 `<piRoot>/interface.json` 或 `<piRoot>/manifest.json` 提取内置资源包版本号。 */
    internal fun readBundledVersionFromPiRoot(piRoot: File): String? {
        for (candidateName in listOf(INTERFACE_JSON, MANIFEST_JSON)) {
            val file = File(piRoot, candidateName)
            if (!file.isFile) continue
            val version = runCatching {
                AppJson.Lenient.parseToJsonElement(file.readText(Charsets.UTF_8))
                    .jsonObject["version"]?.jsonPrimitive?.contentOrNull?.trim()
            }.getOrNull()
            if (!version.isNullOrEmpty()) return version
        }
        return null
    }

    /** 供 `ResourcePackManager` 在已持锁且已解压到 staging 时复用的内部安装入口。 */
    @Throws(IOException::class)
    internal fun installFromStagedLocked(
        payloadRoot: File,
        archiveSha256: String,
        source: HotfixSource,
        expectedArchiveSha256: String?,
        baseDir: File,
        baseBundledManifestSha256: String?,
        policy: HotfixInstallPolicy = HotfixInstallPolicy(),
    ): HotfixInstallResult {
        val requireDigest = policy.requireArchiveSha256 || source != HotfixSource.LOCAL_ZIP
        HotfixSecurityGates.verifyArchiveSha256(archiveSha256, expectedArchiveSha256, requireDigest)
        // 封堵经 ResourcePackManager 1 GiB 解压路由绕过 256 MiB 轻热更上限的通道
        val maxAllowedBytes = minOf(policy.maxTotalBytes, HotfixConstants.DEFAULT_MAX_HOTFIX_BYTES)
        var stagedBytes = 0L
        var stagedEntries = 0
        for (file in payloadRoot.walkTopDown()) {
            if (!file.isFile) continue
            stagedEntries++
            if (stagedEntries > policy.maxEntries) {
                throw HotfixValidationException(
                    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    "Staged hotfix entry count exceeds limit (${policy.maxEntries})",
                )
            }
            stagedBytes += file.length()
            if (stagedBytes > maxAllowedBytes) {
                throw HotfixValidationException(
                    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    "Staged hotfix total size exceeds limit ($maxAllowedBytes bytes)",
                )
            }
        }
        return validateAndSwapLocked(
            payloadRoot = payloadRoot,
            archiveSha256 = archiveSha256,
            source = source,
            baseDir = baseDir,
            baseBundledManifestSha256 = baseBundledManifestSha256,
            policy = policy,
        )
    }

    internal fun normalizeSha256(raw: String?): String? = HotfixSecurityGates.normalizeSha256(raw)

    private fun installFromStreamLocked(
        input: InputStream,
        source: HotfixSource,
        expectedArchiveSha256: String?,
        baseDir: File,
        baseBundledManifestSha256: String?,
        policy: HotfixInstallPolicy,
    ): HotfixInstallResult {
        val requireDigest = policy.requireArchiveSha256 || source != HotfixSource.LOCAL_ZIP
        val normalizedExpected = HotfixSecurityGates.validateExpectedDigestSyntax(expectedArchiveSha256, requireDigest)

        baseDir.mkdirs()
        val token = "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"
        val staging = File(baseDir, "pi.hotfix.staging.$token")

        try {
            val digest = MessageDigest.getInstance("SHA-256")
            val digestInput = DigestInputStream(input, digest)
            val extracted = try {
                ZipSafety.extractSafely(
                    input = NonClosingInputStream(digestInput),
                    destDir = staging,
                    maxEntries = policy.maxEntries,
                    maxTotalBytes = policy.maxTotalBytes,
                    entryFilter = { name -> !name.startsWith("__MACOSX/") && name != "__MACOSX" },
                )
            } catch (e: UnsafeZipEntryException) {
                throw HotfixValidationException(
                    HotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    e.message ?: "Unsafe zip entry in hotfix archive",
                    e,
                )
            }
            // ZipInputStream 读完中央目录前可能停在流末尾之前，继续排空剩余字节以得到精确整包 SHA-256
            drainStream(digestInput)
            val actualArchiveSha256 = digest.digest().toLowerHex()

            if (extracted.isEmpty()) {
                throw HotfixValidationException(
                    HotfixRejectionCode.EMPTY_ARCHIVE,
                    "Hotfix archive is empty",
                )
            }
            if (normalizedExpected != null && actualArchiveSha256 != normalizedExpected) {
                throw HotfixValidationException(
                    HotfixRejectionCode.ARCHIVE_SHA256_MISMATCH,
                    "Hotfix archive SHA-256 mismatch: expected=$normalizedExpected actual=$actualArchiveSha256",
                )
            }

            val payloadRoot = resolveHotfixPayloadRoot(staging)
            return validateAndSwapLocked(
                payloadRoot = payloadRoot,
                archiveSha256 = actualArchiveSha256,
                source = source,
                baseDir = baseDir,
                baseBundledManifestSha256 = baseBundledManifestSha256,
                policy = policy,
            )
        } finally {
            staging.deleteRecursively()
        }
    }

    private fun validateAndSwapLocked(
        payloadRoot: File,
        archiveSha256: String,
        source: HotfixSource,
        baseDir: File,
        baseBundledManifestSha256: String?,
        policy: HotfixInstallPolicy,
    ): HotfixInstallResult {
        val diskFiles = HotfixSecurityGates.scanAndValidatePayloadFiles(payloadRoot)
        if (diskFiles.isEmpty()) {
            throw HotfixValidationException(
                HotfixRejectionCode.EMPTY_ARCHIVE,
                "Hotfix payload contains no installable files",
            )
        }

        val manifest = HotfixSecurityGates.resolveAndVerifyManifest(payloadRoot, diskFiles, archiveSha256)
        HotfixSecurityGates.verifyCapabilitiesAndAbi(manifest, policy)

        val interfaceFile = File(payloadRoot, INTERFACE_JSON)
        if (interfaceFile.isFile) {
            val allowedBundledDsn = readBundledSentryDsnFromPiRoot(File(baseDir, AppFiles.PI_DIR))
            HotfixSecurityGates.validateInterfaceJsonSecurity(
                interfaceFile = interfaceFile,
                allowedBundledSentryDsn = allowedBundledDsn,
            )
        }

        val resolvedBaseSha = resolveBaseBundledSha(baseDir, baseBundledManifestSha256)
        val installedFiles = diskFiles
            .filterNot { it.path == HotfixConstants.HOTFIX_META_FILE_NAME }
            .sortedBy { it.path }

        val meta = HotfixInstalledMeta(
            schemaVersion = HotfixConstants.HOTFIX_SCHEMA_VERSION,
            hotfixVersion = manifest.hotfixVersion,
            minAgentAbiRev = manifest.minAgentAbiRev,
            requiredCustomActions = manifest.requiredCustomActions,
            requiredCustomRecognitions = manifest.requiredCustomRecognitions,
            source = source.wire,
            archiveSha256 = archiveSha256,
            baseBundledManifestSha256 = resolvedBaseSha,
            installedAtUtc = Instant.now().toString(),
            fileCount = installedFiles.size,
            files = installedFiles,
        )

        val metaJson = AppJson.DefaultEncoded.encodeToString(HotfixInstalledMeta.serializer(), meta)
        AtomicFileStore.writeTextAtomicOrThrow(
            target = File(payloadRoot, HotfixConstants.HOTFIX_META_FILE_NAME),
            content = metaJson,
            maintainBackup = false,
        )

        val piRoot = File(baseDir, AppFiles.PI_DIR).apply { mkdirs() }
        val targetHotfixDir = hotfixDir(piRoot)
        val swapToken = "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"
        val backupDir = File(baseDir, "pi.hotfix.backup.$swapToken")

        var movedOldToBackup = false
        var committed = false
        try {
            if (targetHotfixDir.exists()) {
                AtomicFileStore.moveEntryReplacing(targetHotfixDir, backupDir)
                movedOldToBackup = true
            }
            AtomicFileStore.moveEntryReplacing(payloadRoot, targetHotfixDir)
            committed = true
            Timber.i(
                "Installed hotfix overlay v%s (source=%s, files=%d, sha256=%s)",
                meta.hotfixVersion,
                meta.source,
                meta.fileCount,
                meta.archiveSha256.take(12),
            )
            return HotfixInstallResult(meta = meta, hotfixDir = targetHotfixDir)
        } catch (t: Throwable) {
            if (!committed) {
                runCatching { targetHotfixDir.deleteRecursively() }
                if (movedOldToBackup && backupDir.exists()) {
                    runCatching { AtomicFileStore.moveEntryReplacing(backupDir, targetHotfixDir) }
                        .onFailure { restoreErr ->
                            Timber.e(restoreErr, "Failed to restore previous hotfix backup")
                        }
                }
            }
            throw IOException("Failed to swap hotfix overlay into place: ${t.message}", t)
        } finally {
            if (committed && backupDir.exists()) {
                backupDir.deleteRecursively()
            }
        }
    }

    private fun rollbackToBundledLocked(baseDir: File): Boolean {
        val piRoot = File(baseDir, AppFiles.PI_DIR)
        val targetHotfixDir = hotfixDir(piRoot)
        if (!targetHotfixDir.exists()) return false

        val retireDir = File(baseDir, "pi.hotfix.retire.${System.currentTimeMillis()}")
        val moved = targetHotfixDir.renameTo(retireDir)
        if (moved) {
            retireDir.deleteRecursively()
        } else if (!targetHotfixDir.deleteRecursively()) {
            Timber.w("Failed to delete hotfix directory at %s", targetHotfixDir.absolutePath)
            return false
        }
        Timber.i("Rolled back hotfix overlay; active resources restored to bundled baseline")
        return true
    }

    /** 兼容顶层多包一层目录的压缩包结构。 */
    private fun resolveHotfixPayloadRoot(staging: File): File {
        if (isPayloadAnchorDir(staging)) return staging
        val top = staging.listFiles().orEmpty().filterNot { it.name == "__MACOSX" }
        if (top.size == 1 && top[0].isDirectory) {
            return top[0]
        }
        return staging
    }

    private fun isPayloadAnchorDir(dir: File): Boolean =
        File(dir, HotfixConstants.HOTFIX_MANIFEST_FILE_NAME).isFile ||
            File(dir, INTERFACE_JSON).isFile ||
            File(dir, MANIFEST_JSON).isFile ||
            File(dir, "resource").isDirectory ||
            File(dir, "resource_1080p").isDirectory

    private fun resolveBaseBundledSha(baseDir: File, explicitSha: String?): String? {
        explicitSha?.trim()?.takeIf(String::isNotEmpty)?.let { return it }
        val prevSource = ResourceFileManager.readTrimmedOrNull(File(baseDir, PiInstaller.PI_SOURCE_NAME))
        return if (prevSource == PiInstaller.SOURCE_BUNDLED) {
            PiManifest.readFileOrNull(File(baseDir, PiManifest.INSTALLED_MANIFEST_NAME))?.manifestSha256
        } else {
            ResourceFileManager.readTrimmedOrNull(File(baseDir, PiManifest.CUSTOM_BASE_VERSION_NAME))
        }
    }

    private fun drainStream(input: InputStream) {
        val buf = ByteArray(BUFFER_BYTES)
        while (input.read(buf) >= 0) {
            // 排空剩余尾部字节，确保 DigestInputStream 覆盖 ZIP 中央目录与 EOCD
        }
    }

    private class NonClosingInputStream(delegate: InputStream) : FilterInputStream(delegate) {
        override fun close() {
            // 由外层调用方关闭底层流，防止 ZipInputStream 提前截断 DigestInputStream 的尾部排空
        }
    }
}
