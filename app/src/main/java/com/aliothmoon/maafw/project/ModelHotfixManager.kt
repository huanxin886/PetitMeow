package com.aliothmoon.maafw.project

import android.content.Context
import android.net.Uri
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import timber.log.Timber
import java.io.File
import java.io.FilterInputStream
import java.io.IOException
import java.io.InputStream
import java.security.DigestInputStream
import java.security.MessageDigest
import java.time.Instant
import java.util.Locale
import java.util.UUID

/**
 * 独立 ONNX 模型热更新管理器（落盘 `<piRoot>/model-hotfix/`）。
 *
 * 与配置热更 `pi/hotfix/` 及用户校准 `pi/overrides/` 彻底物理隔离：
 * - 单模型安装/回滚仅操作目标 `model/<subpath>.onnx`（或 `model/ocr/keys.txt`）与 `model-hotfix-meta.json`；
 * - 分组/多选包安装支持 `selectedModelIds` 子集与部分失败隔离：单条校验失败绝不回滚同批已提交的其余模型；
 * - 经 [ModelHotfixSecurityGates] 强制路径白名单、ONNX ModelProto 头部/UTF-8 `keys.txt`、SHA-256 与 ABI 门禁。
 */
object ModelHotfixManager {

    private const val BUFFER_BYTES = 64 * 1024

    fun modelHotfixDir(piRoot: File): File = File(piRoot, ModelHotfixConstants.MODEL_HOTFIX_DIR_NAME)

    fun metaFile(piRoot: File): File = File(modelHotfixDir(piRoot), ModelHotfixConstants.MODEL_HOTFIX_META_FILE_NAME)

    fun readInstalledMeta(baseDir: File = AppPaths.ROOT): ModelHotfixInstalledMeta? =
        readInstalledMetaFromPiRoot(File(baseDir, AppFiles.PI_DIR))

    fun readInstalledMetaFromPiRoot(piRoot: File): ModelHotfixInstalledMeta? {
        val file = metaFile(piRoot)
        if (!file.isFile) return null
        return runCatching {
            AppJson.Lenient.decodeFromString(ModelHotfixInstalledMeta.serializer(), file.readText(Charsets.UTF_8))
        }.onFailure {
            Timber.w(it, "Failed to parse model hotfix metadata at %s", file.absolutePath)
        }.getOrNull()
    }

    /**
     * 对当前已热更模型按 id 升序计算确定性 SHA-256 指纹；无已热更模型返回 `null`。
     * 供 `MaaRunner` 与 `LocalAccessibilityRunnerPort` 精准感知任一单模型更新或回滚并重建 `MaaResource`。
     */
    fun currentFingerprint(piRoot: File): String? {
        val meta = readInstalledMetaFromPiRoot(piRoot) ?: return null
        if (meta.installedModels.isEmpty()) return null
        val digest = MessageDigest.getInstance("SHA-256")
        meta.installedModels.values
            .sortedBy { it.id }
            .forEach { entry ->
                val line = "${entry.id}\t${entry.relativePath}\t${entry.sizeBytes}\t${entry.sha256}\n"
                digest.update(line.toByteArray(Charsets.UTF_8))
            }
        return digest.digest().toLowerHex()
    }

    /**
     * 原子安装单个模型文件到 `<piRoot>/model-hotfix/<relativePath>` 并更新 `model-hotfix-meta.json`。
     * 绝不触碰同层其余已热更模型、内置 `pi/resource/`、`pi/hotfix/` 或 `pi/overrides/`。
     */
    @Throws(IOException::class)
    fun installSingleModelFile(
        sourceFile: File,
        relativePath: String,
        modelId: String? = null,
        role: String? = null,
        group: ModelHotfixGroup? = null,
        precision: String? = null,
        version: String = "local",
        minAgentAbiRev: Long = 0L,
        expectedSha256: String? = null,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
    ): InstalledHotfixModelEntry = synchronized(PiStorageLock) {
        installSingleModelLocked(
            sourceFile = sourceFile,
            rawRelativePath = relativePath,
            explicitModelId = modelId,
            explicitRole = role,
            explicitGroup = group,
            explicitPrecision = precision,
            version = version,
            minAgentAbiRev = minAgentAbiRev,
            expectedSha256 = expectedSha256,
            source = source,
            baseDir = baseDir,
            policy = policy,
        )
    }

    /** 从本地 SAF URI 导入单个 `.onnx` 或 `keys.txt` 文件（按文件名自动推导标准目录相对路径）。 */
    @Throws(IOException::class)
    fun installSingleModelUri(
        context: Context,
        uri: Uri,
        displayName: String,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
    ): InstalledHotfixModelEntry {
        val catalogEntry = BuiltInModelCatalog.findByFileName(displayName)
            ?: throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_RELATIVE_PATH,
                "Unrecognized standalone model filename: $displayName",
            )
        val input = context.contentResolver.openInputStream(uri)
            ?: throw IOException("Cannot open model URI: $uri")
        baseDir.mkdirs()
        val token = "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"
        val tempFile = File(baseDir, "pi.model-hotfix.staging.$token.tmp")
        val isOcrKeys = catalogEntry.relativePath == ModelHotfixConstants.OCR_KEYS_RELATIVE_PATH
        val maxAllowedBytes = if (isOcrKeys) {
            minOf(policy.maxSingleModelBytes, ModelHotfixSecurityGates.MAX_OCR_KEYS_BYTES)
        } else {
            policy.maxSingleModelBytes
        }
        return try {
            input.use { src ->
                tempFile.outputStream().use { dst ->
                    val buf = ByteArray(BUFFER_BYTES)
                    var total = 0L
                    while (true) {
                        val n = src.read(buf)
                        if (n <= 0) break
                        total += n
                        if (total > maxAllowedBytes) {
                            throw ModelHotfixValidationException(
                                if (isOcrKeys) {
                                    ModelHotfixRejectionCode.INVALID_KEYS_FILE
                                } else {
                                    ModelHotfixRejectionCode.INVALID_ONNX_HEADER
                                },
                                "Model file exceeds maximum allowed size ($maxAllowedBytes bytes)",
                            )
                        }
                        dst.write(buf, 0, n)
                    }
                }
            }
            installSingleModelFile(
                sourceFile = tempFile,
                relativePath = catalogEntry.relativePath,
                modelId = catalogEntry.id,
                role = catalogEntry.role,
                group = catalogEntry.group,
                precision = catalogEntry.precision,
                version = "local",
                source = HotfixSource.LOCAL_ZIP,
                baseDir = baseDir,
                policy = policy,
            )
        } finally {
            tempFile.delete()
        }
    }

    /** 安装单模型/分组模型热更 ZIP（支持全包或 `selectedModelIds` 子集，并实现逐模型原子提交与部分失败隔离）。 */
    @Throws(IOException::class)
    fun installModelPackZip(
        zipFile: File,
        expectedArchiveSha256: String? = null,
        selectedModelIds: Set<String>? = null,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
    ): BatchModelInstallReport = synchronized(PiStorageLock) {
        if (!zipFile.isFile) {
            throw IOException("Model hotfix pack does not exist: ${zipFile.absolutePath}")
        }
        val (_, actualArchiveSha) = PiManifest.sha256OfFile(zipFile)
        ModelHotfixSecurityGates.verifyOptionalArchiveSha256(actualArchiveSha, expectedArchiveSha256)
        zipFile.inputStream().use { input ->
            installModelPackStreamLocked(
                input = input,
                expectedArchiveSha256 = actualArchiveSha,
                selectedModelIds = selectedModelIds,
                source = source,
                baseDir = baseDir,
                policy = policy,
            )
        }
    }

    @Throws(IOException::class)
    fun installModelPackStream(
        input: InputStream,
        expectedArchiveSha256: String? = null,
        selectedModelIds: Set<String>? = null,
        source: HotfixSource = HotfixSource.LOCAL_ZIP,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
    ): BatchModelInstallReport = synchronized(PiStorageLock) {
        installModelPackStreamLocked(
            input = input,
            expectedArchiveSha256 = expectedArchiveSha256,
            selectedModelIds = selectedModelIds,
            source = source,
            baseDir = baseDir,
            policy = policy,
        )
    }

    @Throws(IOException::class)
    fun installModelPackUri(
        context: Context,
        uri: Uri,
        selectedModelIds: Set<String>? = null,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
    ): BatchModelInstallReport {
        val stream = context.contentResolver.openInputStream(uri)
            ?: throw IOException("Cannot open model pack URI: $uri")
        return stream.use {
            installModelPackStream(
                input = it,
                expectedArchiveSha256 = null,
                selectedModelIds = selectedModelIds,
                source = HotfixSource.LOCAL_ZIP,
                baseDir = baseDir,
                policy = policy,
            )
        }
    }

    /** 仅回滚单个已热更模型并更新元数据；全部回滚完毕后自动清理空 `pi/model-hotfix/`。 */
    fun rollbackSingleModel(
        modelId: String,
        baseDir: File = AppPaths.ROOT,
    ): Boolean = synchronized(PiStorageLock) {
        val piRoot = File(baseDir, AppFiles.PI_DIR)
        val dir = modelHotfixDir(piRoot)
        val meta = readInstalledMetaFromPiRoot(piRoot) ?: return@synchronized false
        val targetKey = meta.installedModels.entries.firstOrNull { (k, v) ->
            k.equals(modelId, ignoreCase = true) ||
                v.id.equals(modelId, ignoreCase = true) ||
                v.role.equals(modelId, ignoreCase = true)
        }?.key ?: return@synchronized false

        val entry = meta.installedModels.getValue(targetKey)
        val remaining = meta.installedModels - targetKey
        val entryCleanPath = entry.relativePath.replace('\\', '/')
        val stillReferenced = remaining.values.any { other ->
            other.relativePath.replace('\\', '/').equals(entryCleanPath, ignoreCase = true)
        }
        if (!stillReferenced) {
            val safeTarget = runCatching { ZipSafety.resolveSafeTarget(dir, entry.relativePath) }.getOrNull()
            if (safeTarget != null && safeTarget.isFile) {
                safeTarget.delete()
                pruneEmptyParents(safeTarget.parentFile, stopAt = dir.canonicalFile)
            }
        }

        if (remaining.isEmpty()) {
            rollbackAllModelsLocked(baseDir)
        } else {
            val updated = meta.copy(
                updatedAtUtc = Instant.now().toString(),
                installedModels = remaining,
            )
            writeMetaAtomically(piRoot, updated)
        }
        Timber.i("Rolled back hotfix model %s (remaining=%d)", entry.id, remaining.size)
        true
    }

    /** 原子清空整个 `<piRoot>/model-hotfix/`，毫秒恢复全部内置模型。 */
    fun rollbackAllModels(baseDir: File = AppPaths.ROOT): Boolean = synchronized(PiStorageLock) {
        rollbackAllModelsLocked(baseDir)
    }

    internal fun sanitizeAllowedModelPath(rawPath: String): String =
        ModelHotfixSecurityGates.sanitizeAllowedModelPath(rawPath)

    private fun installSingleModelLocked(
        sourceFile: File,
        rawRelativePath: String,
        explicitModelId: String?,
        explicitRole: String?,
        explicitGroup: ModelHotfixGroup?,
        explicitPrecision: String?,
        version: String,
        minAgentAbiRev: Long,
        expectedSha256: String?,
        source: HotfixSource,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
    ): InstalledHotfixModelEntry {
        if (minAgentAbiRev > policy.currentAgentAbiRev) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD,
                "Model requires agent ABI rev $minAgentAbiRev, current APK provides ${policy.currentAgentAbiRev}",
            )
        }
        val cleanPath = ModelHotfixSecurityGates.sanitizeAllowedModelPath(rawRelativePath)
        ModelHotfixSecurityGates.validateModelPayloadFile(sourceFile, cleanPath, policy.maxSingleModelBytes)

        val (actualSize, actualSha) = PiManifest.sha256OfFile(sourceFile)
        val requireSha = policy.requireSha256 || source != HotfixSource.LOCAL_ZIP
        ModelHotfixSecurityGates.verifyFileSha256(actualSha, expectedSha256, requireSha, cleanPath)

        val catalog = BuiltInModelCatalog.findByRelativePath(cleanPath)
            ?: explicitModelId?.let(BuiltInModelCatalog::findById)
        val resolvedId = explicitModelId?.trim()?.takeIf(String::isNotEmpty)
            ?: catalog?.id
            ?: BuiltInModelCatalog.inferModelId(cleanPath)
        val resolvedGroup = explicitGroup ?: catalog?.group ?: BuiltInModelCatalog.inferGroup(cleanPath)
        val resolvedRole = explicitRole?.trim()?.takeIf(String::isNotEmpty) ?: catalog?.role ?: resolvedId
        val resolvedPrecision = explicitPrecision?.trim()?.takeIf(String::isNotEmpty)
            ?: catalog?.precision
            ?: BuiltInModelCatalog.inferPrecision(cleanPath, resolvedGroup)

        val piRoot = File(baseDir, AppFiles.PI_DIR).apply { mkdirs() }
        val hotfixRoot = modelHotfixDir(piRoot).apply { mkdirs() }
        val targetFile = ZipSafety.resolveSafeTarget(hotfixRoot, cleanPath)
        val backupFile = if (targetFile.isFile) {
            val bakToken = "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"
            File(baseDir, "pi.model-hotfix.backup.$bakToken.tmp")
        } else {
            null
        }
        var targetWritten = false
        try {
            if (backupFile != null) {
                targetFile.copyTo(backupFile, overwrite = true)
            }
            val writeRes = AtomicFileStore.writeStreamAtomic(
                target = targetFile,
                maintainBackup = false,
                allowEmpty = false,
            ) { out ->
                sourceFile.inputStream().use { input ->
                    val buf = ByteArray(BUFFER_BYTES)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        out.write(buf, 0, n)
                    }
                }
                true
            }
            if (!writeRes.ok) {
                throw IOException(writeRes.errorMessage ?: "Failed to write hotfix model $cleanPath", writeRes.cause)
            }
            targetWritten = true

            val nowUtc = Instant.now().toString()
            val entry = InstalledHotfixModelEntry(
                id = resolvedId,
                role = resolvedRole,
                group = resolvedGroup.wire,
                relativePath = cleanPath,
                precision = resolvedPrecision,
                version = version.trim().ifEmpty { "local" },
                sizeBytes = actualSize,
                sha256 = actualSha,
                source = source.wire,
                installedAtUtc = nowUtc,
            )
            val existing = readInstalledMetaFromPiRoot(piRoot)
            val updatedModels = LinkedHashMap<String, InstalledHotfixModelEntry>()
            // 若存在不同 modelId 指向同一 relativePath 的旧条目先去重移除，保证磁盘文件与元数据 1:1 映射
            existing?.installedModels?.forEach { (k, v) ->
                val sameRelPath = v.relativePath.replace('\\', '/').equals(cleanPath, ignoreCase = true)
                if (!k.equals(entry.id, ignoreCase = true) && !sameRelPath) {
                    updatedModels[k] = v
                }
            }
            updatedModels[entry.id] = entry
            writeMetaAtomically(
                piRoot = piRoot,
                meta = ModelHotfixInstalledMeta(
                    schemaVersion = ModelHotfixConstants.SCHEMA_VERSION,
                    updatedAtUtc = nowUtc,
                    installedModels = updatedModels,
                ),
            )
            Timber.i(
                "Installed hotfix model %s -> %s (%d bytes, sha256=%s)",
                entry.id,
                entry.relativePath,
                entry.sizeBytes,
                entry.sha256.take(12),
            )
            return entry
        } catch (t: Throwable) {
            if (targetWritten) {
                runCatching {
                    if (backupFile != null && backupFile.isFile) {
                        AtomicFileStore.moveEntryReplacing(backupFile, targetFile)
                    } else {
                        targetFile.delete()
                        pruneEmptyParents(targetFile.parentFile, stopAt = hotfixRoot.canonicalFile)
                    }
                }.onFailure { restoreErr ->
                    Timber.e(restoreErr, "Failed to restore hotfix model %s after metadata write failure", cleanPath)
                    t.addSuppressed(restoreErr)
                }
            }
            throw t
        } finally {
            backupFile?.takeIf { it.exists() }?.delete()
        }
    }

    private fun installModelPackStreamLocked(
        input: InputStream,
        expectedArchiveSha256: String?,
        selectedModelIds: Set<String>?,
        source: HotfixSource,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
    ): BatchModelInstallReport {
        val normalizedExpected = if (!expectedArchiveSha256.isNullOrBlank()) {
            HotfixSecurityGates.normalizeSha256(expectedArchiveSha256)
                ?: throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.SHA256_MISMATCH,
                    "Expected archive SHA-256 is not a valid 64-hex digest",
                )
        } else {
            null
        }

        baseDir.mkdirs()
        val token = "${System.currentTimeMillis()}.${UUID.randomUUID().toString().take(8)}"
        val staging = File(baseDir, "pi.model-hotfix.staging.$token")
        try {
            val digest = MessageDigest.getInstance("SHA-256")
            val digestInput = DigestInputStream(input, digest)
            val extracted = try {
                ZipSafety.extractSafely(
                    input = NonClosingInputStream(digestInput),
                    destDir = staging,
                    maxTotalBytes = policy.maxPackBytes,
                    entryFilter = { name -> !name.startsWith("__MACOSX/") && name != "__MACOSX" },
                )
            } catch (e: UnsafeZipEntryException) {
                throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.UNSAFE_ZIP_ENTRY,
                    e.message ?: "Unsafe zip entry in model pack",
                    e,
                )
            }
            drainStream(digestInput)
            val actualArchiveSha = digest.digest().toLowerHex()
            if (extracted.isEmpty()) {
                throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.EMPTY_ARCHIVE,
                    "Model hotfix pack is empty",
                )
            }
            if (normalizedExpected != null && actualArchiveSha != normalizedExpected) {
                throw ModelHotfixValidationException(
                    ModelHotfixRejectionCode.SHA256_MISMATCH,
                    "Model pack archive SHA-256 mismatch: expected=$normalizedExpected actual=$actualArchiveSha",
                )
            }

            val payloadRoot = resolvePackPayloadRoot(staging)
            val manifestFile = File(payloadRoot, ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME)
            val selectedLower = selectedModelIds?.map { it.trim().lowercase(Locale.US) }?.toSet()

            return if (manifestFile.isFile) {
                installFromManifestLocked(payloadRoot, manifestFile, selectedLower, source, baseDir, policy)
            } else {
                installFromRawModelZipLocked(payloadRoot, selectedLower, source, baseDir, policy)
            }
        } finally {
            staging.deleteRecursively()
        }
    }

    private fun installFromManifestLocked(
        payloadRoot: File,
        manifestFile: File,
        selectedLower: Set<String>?,
        source: HotfixSource,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
    ): BatchModelInstallReport {
        val manifest = try {
            AppJson.Lenient.decodeFromString(ModelPackManifest.serializer(), manifestFile.readText(Charsets.UTF_8))
        } catch (e: Exception) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_MANIFEST,
                "Malformed ${ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME}: ${e.message}",
                e,
            )
        }
        if (manifest.schemaVersion != ModelHotfixConstants.SCHEMA_VERSION) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.INVALID_MANIFEST,
                "Unsupported model-pack schema_version: ${manifest.schemaVersion}",
            )
        }
        if (manifest.minAgentAbiRev > policy.currentAgentAbiRev) {
            throw ModelHotfixValidationException(
                ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD,
                "Model pack requires agent ABI rev ${manifest.minAgentAbiRev}, current APK provides ${policy.currentAgentAbiRev}",
            )
        }

        val succeeded = mutableListOf<InstalledHotfixModelEntry>()
        val failed = mutableListOf<FailedModelInstall>()
        val skipped = mutableListOf<String>()

        for (item in manifest.models) {
            val id = item.id.trim().ifEmpty { BuiltInModelCatalog.inferModelId(item.path) }
            if (selectedLower != null &&
                id.lowercase(Locale.US) !in selectedLower &&
                item.role.trim().lowercase(Locale.US) !in selectedLower
            ) {
                skipped += id
                continue
            }
            try {
                val cleanPath = ModelHotfixSecurityGates.sanitizeAllowedModelPath(item.path)
                val stagedFile = ZipSafety.resolveSafeTarget(payloadRoot, cleanPath)
                if (!stagedFile.isFile) {
                    throw ModelHotfixValidationException(
                        ModelHotfixRejectionCode.MODEL_FILE_MISSING,
                        "Declared model file missing in pack: $cleanPath",
                    )
                }
                val expectedSha = HotfixSecurityGates.normalizeSha256(item.sha256)
                    ?: throw ModelHotfixValidationException(
                        ModelHotfixRejectionCode.SHA256_MISSING,
                        "model-pack.json entry missing valid SHA-256 for $id",
                    )
                if (item.size > 0L && stagedFile.length() != item.size) {
                    throw ModelHotfixValidationException(
                        ModelHotfixRejectionCode.SHA256_MISMATCH,
                        "Model size mismatch for $id: expected=${item.size} actual=${stagedFile.length()}",
                    )
                }
                val effectiveAbi = maxOf(manifest.minAgentAbiRev, item.minAgentAbiRev)
                val installed = installSingleModelLocked(
                    sourceFile = stagedFile,
                    rawRelativePath = cleanPath,
                    explicitModelId = id,
                    explicitRole = item.role.takeIf(String::isNotBlank),
                    explicitGroup = ModelHotfixGroup.fromWire(item.group),
                    explicitPrecision = item.precision.takeIf(String::isNotBlank),
                    version = item.version.ifBlank { manifest.version.ifBlank { "local" } },
                    minAgentAbiRev = effectiveAbi,
                    expectedSha256 = expectedSha,
                    source = source,
                    baseDir = baseDir,
                    policy = policy.copy(requireSha256 = true),
                )
                succeeded += installed
            } catch (e: ModelHotfixValidationException) {
                Timber.w(e, "Model hotfix item %s rejected (%s)", id, e.code)
                failed += FailedModelInstall(id, item.path, e.code, e.message ?: e.code.name)
            } catch (e: IOException) {
                Timber.w(e, "Model hotfix item %s IO failed", id)
                failed += FailedModelInstall(id, item.path, ModelHotfixRejectionCode.IO_ERROR, e.message ?: "IO error")
            }
        }
        return BatchModelInstallReport(succeeded = succeeded, failed = failed, skipped = skipped)
    }

    private fun installFromRawModelZipLocked(
        payloadRoot: File,
        selectedLower: Set<String>?,
        source: HotfixSource,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
    ): BatchModelInstallReport {
        val rootCanon = payloadRoot.canonicalFile
        val succeeded = mutableListOf<InstalledHotfixModelEntry>()
        val failed = mutableListOf<FailedModelInstall>()
        val skipped = mutableListOf<String>()

        val files = rootCanon.walkTopDown()
            .filter { it.isFile }
            .sortedBy { it.relativeTo(rootCanon).invariantSeparatorsPath }
            .toList()
        for (file in files) {
            val rawRel = file.relativeTo(rootCanon).invariantSeparatorsPath
            val mappedRel = if (rawRel.startsWith("resource/model/", ignoreCase = true)) {
                rawRel.substring("resource/".length)
            } else {
                rawRel
            }
            val candidateId = BuiltInModelCatalog.inferModelId(mappedRel)
            if (selectedLower != null && candidateId.lowercase(Locale.US) !in selectedLower) {
                skipped += candidateId
                continue
            }
            try {
                val installed = installSingleModelLocked(
                    sourceFile = file,
                    rawRelativePath = mappedRel,
                    explicitModelId = null,
                    explicitRole = null,
                    explicitGroup = null,
                    explicitPrecision = null,
                    version = "local",
                    minAgentAbiRev = 0L,
                    expectedSha256 = null,
                    source = source,
                    baseDir = baseDir,
                    policy = policy,
                )
                succeeded += installed
            } catch (e: ModelHotfixValidationException) {
                failed += FailedModelInstall(candidateId, mappedRel, e.code, e.message ?: e.code.name)
            } catch (e: IOException) {
                failed += FailedModelInstall(candidateId, mappedRel, ModelHotfixRejectionCode.IO_ERROR, e.message ?: "IO error")
            }
        }
        return BatchModelInstallReport(succeeded = succeeded, failed = failed, skipped = skipped)
    }

    private fun rollbackAllModelsLocked(baseDir: File): Boolean {
        val piRoot = File(baseDir, AppFiles.PI_DIR)
        val dir = modelHotfixDir(piRoot)
        if (!dir.exists()) return false
        val retire = File(baseDir, "pi.model-hotfix.retire.${System.currentTimeMillis()}")
        val moved = dir.renameTo(retire)
        if (moved) {
            retire.deleteRecursively()
        } else if (!dir.deleteRecursively()) {
            Timber.w("Failed to delete model-hotfix directory at %s", dir.absolutePath)
            return false
        }
        Timber.i("Rolled back all hotfix models to bundled baseline")
        return true
    }

    private fun resolvePackPayloadRoot(staging: File): File {
        if (File(staging, ModelHotfixConstants.MODEL_PACK_MANIFEST_FILE_NAME).isFile ||
            File(staging, "model").isDirectory
        ) {
            return staging
        }
        val top = staging.listFiles().orEmpty().filterNot { it.name == "__MACOSX" }
        if (top.size == 1 && top[0].isDirectory) {
            return top[0]
        }
        return staging
    }

    private fun writeMetaAtomically(piRoot: File, meta: ModelHotfixInstalledMeta) {
        val json = AppJson.DefaultEncoded.encodeToString(ModelHotfixInstalledMeta.serializer(), meta)
        AtomicFileStore.writeTextAtomicOrThrow(
            target = metaFile(piRoot),
            content = json,
            maintainBackup = false,
        )
    }

    private fun pruneEmptyParents(startDir: File?, stopAt: File) {
        val stopPath = stopAt.canonicalFile.toPath()
        var cursor = startDir?.canonicalFile
        while (cursor != null && cursor.toPath() != stopPath && cursor.toPath().startsWith(stopPath)) {
            val children = cursor.listFiles()
            if (children != null && children.isEmpty()) {
                val parent = cursor.parentFile?.canonicalFile
                if (cursor.delete()) {
                    cursor = parent
                    continue
                }
            }
            break
        }
    }

    private fun drainStream(input: InputStream) {
        val buf = ByteArray(BUFFER_BYTES)
        while (input.read(buf) >= 0) {
            // 排空尾部字节确保 SHA-256 覆盖完整 ZIP 流
        }
    }

    private class NonClosingInputStream(delegate: InputStream) : FilterInputStream(delegate) {
        override fun close() = Unit
    }
}
