package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.project.BatchModelInstallReport
import com.aliothmoon.maafw.project.BuiltInModelCatalog
import com.aliothmoon.maafw.project.FailedModelInstall
import com.aliothmoon.maafw.project.HotfixSecurityGates
import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.InstalledHotfixModelEntry
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelHotfixInstallPolicy
import com.aliothmoon.maafw.project.ModelHotfixManager
import com.aliothmoon.maafw.project.ModelHotfixRejectionCode
import com.aliothmoon.maafw.project.ModelHotfixValidationException
import com.aliothmoon.maafw.project.ModelPackManifest
import com.aliothmoon.maafw.project.PiManifest
import com.aliothmoon.maafw.project.ZipSafety
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import java.util.Locale

/**
 * ONNX 单模型与按组/多选分批在线热更新服务：
 * - 严格复用共享 [HttpClientHelper]、[GitHubReleasesApi] 与 [OkHttpUpdateDownloader]（遵循系统 HTTP 代理，纯手动触发）；
 * - 从 GitHub Release 检索 `petitmeow-models-manifest-v*.json` 并关联单模型 `.onnx` / 分组包 `.zip` 资产；
 * - 对比远端 `sha256` 与本机生效文件（优先 `pi/model-hotfix/`，次选 `pi/resource/`），支持单模型与分批更新（复用同组 zip 且单条失败不中断其余项）。
 */
class ModelHotfixUpdateService internal constructor(
    private val helper: HttpClientHelper,
    private val githubApi: GitHubReleasesApi,
    private val downloader: OkHttpUpdateDownloader,
) {
    /** 手动检查远端模型清单并与本机生效模型比对差异，按 4 组返回更新状态列表。 */
    suspend fun checkModelUpdates(
        githubRepository: String?,
        channel: UpdateChannel = UpdateChannel.STABLE,
        baseDir: File = AppPaths.ROOT,
        currentAgentAbiRev: Long = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
    ): ModelUpdateCheckResult = withContext(MaaDispatchers.Default) {
        try {
            val repository = githubApi.parseRepository(githubRepository)
                ?: return@withContext ModelUpdateCheckResult.Failed(UpdateCheckFailure.MISSING_CONFIGURATION)

            val releases = when (val outcome = githubApi.releases(repository)) {
                is UpdateSourceOutcome.Failed -> return@withContext ModelUpdateCheckResult.Failed(
                    outcome.reason,
                    outcome.detail,
                )

                is UpdateSourceOutcome.Ok -> outcome.value
            }

            val best = releases
                .mapNotNull { release ->
                    val ver = UpdateVersion.parse(release.tag) ?: return@mapNotNull null
                    if (!ver.allowedFor(channel)) return@mapNotNull null
                    if (channel == UpdateChannel.STABLE && release.prerelease) return@mapNotNull null
                    val manifestAsset = release.assets.firstOrNull { MANIFEST_ASSET_REGEX.matches(it.name) }
                        ?: return@mapNotNull null
                    Triple(release, ver, manifestAsset)
                }
                .maxByOrNull { it.second }
                ?: return@withContext ModelUpdateCheckResult.Failed(UpdateCheckFailure.NO_MATCHING_ASSET)

            val (release, _, manifestAsset) = best
            val manifestResp = helper.get(
                url = manifestAsset.downloadUrl,
                headers = mapOf("User-Agent" to MiscConstants.BROWSER_UA),
            )
            val manifestBody = manifestResp.readBody()
            if (manifestResp.code !in 200..299) {
                return@withContext ModelUpdateCheckResult.Failed(
                    UpdateCheckFailure.HTTP,
                    uiTextOf(R.string.update_detail_http_status, manifestResp.code),
                )
            }
            val manifest = try {
                AppJson.Lenient.decodeFromString(ModelPackManifest.serializer(), manifestBody)
            } catch (e: Exception) {
                Timber.tag(LOG_TAG).w(e, "Malformed remote models manifest %s", manifestAsset.name)
                return@withContext ModelUpdateCheckResult.Failed(UpdateCheckFailure.INVALID_RESPONSE)
            }

            val piRoot = File(baseDir, AppFiles.PI_DIR)
            val companionShaCache = mutableMapOf<String, String?>()

            val items = withContext(MaaDispatchers.IO) {
                manifest.models.mapNotNull { entry ->
                    val cleanPath = runCatching { ModelHotfixManager.sanitizeAllowedModelPath(entry.path) }.getOrNull()
                        ?: return@mapNotNull null
                    val remoteSha = HotfixSecurityGates.normalizeSha256(entry.sha256)
                        ?: return@mapNotNull null
                    val id = entry.id.trim().ifEmpty { BuiltInModelCatalog.inferModelId(cleanPath) }
                    val group = ModelHotfixGroup.fromWire(entry.group) ?: BuiltInModelCatalog.inferGroup(cleanPath)
                    val precision = entry.precision.trim().ifEmpty { BuiltInModelCatalog.inferPrecision(cleanPath, group) }
                    val effectiveAbi = maxOf(manifest.minAgentAbiRev, entry.minAgentAbiRev)

                    val (localSha, localSource) = resolveLocalActiveModelSha(piRoot, cleanPath)
                    val status = when {
                        effectiveAbi > currentAgentAbiRev -> ModelUpdateStatus.INCOMPATIBLE_ABI
                        localSha != null && localSha.equals(remoteSha, ignoreCase = true) -> ModelUpdateStatus.UP_TO_DATE
                        else -> ModelUpdateStatus.UPDATE_AVAILABLE
                    }

                    val directUrl = resolveDirectModelUrl(entry, id, release.assets)
                    val packAsset = findPackAssetForModel(id, group, release.assets)
                    val packSha = if (packAsset != null) {
                        companionShaCache.getOrPut(packAsset.name) {
                            resolveAssetSha256(release, packAsset)
                        }
                    } else {
                        null
                    }

                    RemoteModelUpdateItem(
                        id = id,
                        role = entry.role.trim().ifEmpty { id },
                        group = group,
                        relativePath = cleanPath,
                        precision = precision,
                        version = entry.version.ifBlank { manifest.version.ifBlank { release.tag } },
                        sizeBytes = entry.size.coerceAtLeast(0L),
                        remoteSha256 = remoteSha,
                        localSha256 = localSha,
                        localSource = localSource,
                        minAgentAbiRev = effectiveAbi,
                        status = status,
                        directDownloadUrl = directUrl,
                        groupPackAssetName = packAsset?.name,
                        groupPackDownloadUrl = packAsset?.downloadUrl,
                        groupPackSha256 = packSha,
                    )
                }
            }

            val grouped = linkedMapOf<ModelHotfixGroup, List<RemoteModelUpdateItem>>()
            for (g in ModelHotfixGroup.entries) {
                grouped[g] = items.filter { it.group == g }
            }
            ModelUpdateCheckResult.Ready(
                ModelUpdateCheckReport(
                    releaseVersion = manifest.version.ifBlank { release.tag },
                    manifestAssetName = manifestAsset.name,
                    items = items,
                    itemsByGroup = grouped,
                ),
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "checkModelUpdates failed")
            ModelUpdateCheckResult.Failed(UpdateCheckFailure.NETWORK)
        }
    }

    /** 下载单模型（或从对应分组 zip 精准抽取）-> 校验 SHA-256 与 ONNX 头 -> 在空闲闸门下原子落盘并刷新。 */
    suspend fun updateSingleModel(
        item: RemoteModelUpdateItem,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
        downloadCacheDir: File? = null,
        onProgress: (downloadedBytes: Long, totalBytes: Long) -> Unit = { _, _ -> },
        runUnderIdleGate: suspend (suspend () -> Unit) -> Unit = { block -> block() },
        onInstalledRefresh: suspend () -> Unit = {},
    ): SingleModelUpdateOutcome {
        if (item.minAgentAbiRev > policy.currentAgentAbiRev || item.status == ModelUpdateStatus.INCOMPATIBLE_ABI) {
            return SingleModelUpdateOutcome.ValidationFailed(
                ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD,
                "Model ${item.id} requires agent ABI rev ${item.minAgentAbiRev}, current APK provides ${policy.currentAgentAbiRev}",
            )
        }
        val cacheDir = downloadCacheDir ?: defaultDownloadDir(baseDir)

        val directUrl = item.directDownloadUrl
        if (directUrl != null) {
            return downloadAndInstallDirectModel(
                item = item,
                directUrl = directUrl,
                baseDir = baseDir,
                policy = policy,
                cacheDir = cacheDir,
                onProgress = onProgress,
                runUnderIdleGate = runUnderIdleGate,
                onInstalledRefresh = onInstalledRefresh,
            )
        }

        val packUrl = item.groupPackDownloadUrl
        val packSha = item.groupPackSha256
        if (packUrl == null || packSha == null) {
            return SingleModelUpdateOutcome.Failed(UpdateCheckFailure.NO_MATCHING_ASSET.message)
        }
        return downloadAndInstallSingleFromPack(
            item = item,
            packUrl = packUrl,
            packSha = packSha,
            baseDir = baseDir,
            policy = policy,
            cacheDir = cacheDir,
            onProgress = onProgress,
            runUnderIdleGate = runUnderIdleGate,
            onInstalledRefresh = onInstalledRefresh,
        )
    }

    /**
     * 分批更新选定模型列表：
     * - 当多个所选项共享同一分组 zip（或单模型无直链仅走分组包）时复用一次下载；
     * - 逐项上报 `(done, total, modelId, phase)` 进度；
     * - 单条失败不中断同批其余项，返回 [BatchModelInstallReport] 明细供 UI 定向重试。
     */
    suspend fun updateModelsBatch(
        items: List<RemoteModelUpdateItem>,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
        downloadCacheDir: File? = null,
        onItemProgress: (ModelBatchProgress) -> Unit = {},
        runUnderIdleGate: suspend (suspend () -> Unit) -> Unit = { block -> block() },
        onInstalledRefresh: suspend () -> Unit = {},
    ): BatchModelInstallReport {
        if (items.isEmpty()) {
            return BatchModelInstallReport(emptyList(), emptyList(), emptyList())
        }
        val cacheDir = downloadCacheDir ?: defaultDownloadDir(baseDir)
        val total = items.size
        var doneCount = 0

        val succeeded = mutableListOf<InstalledHotfixModelEntry>()
        val failed = mutableListOf<FailedModelInstall>()
        val skipped = mutableListOf<String>()

        // 先过滤 ABI 不兼容条目，再在兼容项内统计共享分组包计数，防止不兼容项迫使单一兼容项错下整组 zip
        val compatibleItems = mutableListOf<RemoteModelUpdateItem>()
        for (item in items) {
            if (item.minAgentAbiRev > policy.currentAgentAbiRev || item.status == ModelUpdateStatus.INCOMPATIBLE_ABI) {
                failed += FailedModelInstall(
                    item.id,
                    item.relativePath,
                    ModelHotfixRejectionCode.AGENT_ABI_TOO_OLD,
                    "Model requires agent ABI rev ${item.minAgentAbiRev}",
                )
                doneCount++
                onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
            } else {
                compatibleItems += item
            }
        }

        // 统计共享同一 verified 分组包的兼容条目：无直链或同组 >= 2 项共享同一分组包时合并为单次下载
        val packUrlCounts = compatibleItems
            .filter { it.groupPackDownloadUrl != null && it.groupPackSha256 != null }
            .groupingBy { it.groupPackDownloadUrl!! }
            .eachCount()

        val packBatches = linkedMapOf<String, MutableList<RemoteModelUpdateItem>>()
        val directItems = mutableListOf<RemoteModelUpdateItem>()

        for (item in compatibleItems) {
            val packUrl = item.groupPackDownloadUrl
            val usePack = packUrl != null &&
                item.groupPackSha256 != null &&
                (item.directDownloadUrl == null || (packUrlCounts[packUrl] ?: 0) >= 2)
            if (usePack) {
                packBatches.getOrPut(packUrl) { mutableListOf() }.add(item)
            } else {
                directItems += item
            }
        }

        var completedNormally = false
        try {
            // 1. 先执行分组共享包批次（每组仅下载一次）
            for ((packUrl, batchItems) in packBatches) {
                val lead = batchItems.first()
                val packSha = lead.groupPackSha256!!
                onItemProgress(ModelBatchProgress(doneCount, total, lead.id, ModelBatchPhase.DOWNLOADING))
                val tempName = "petit-model-pack-${safeSlug(lead.group.wire)}-${packSha.take(12)}.zip"
                val expectedZip = File(cacheDir, tempName)
                var downloadedZip: File? = null
                try {
                    val dl = downloader.downloadToFile(
                        update = ResolvedUpdate(UpdateSource.GITHUB, lead.version, packUrl, packSha),
                        targetDir = cacheDir,
                        fileName = tempName,
                    )
                    when (dl) {
                        is UpdateDownloadResult.Failed -> {
                            for (item in batchItems) {
                                failed += FailedModelInstall(
                                    item.id,
                                    item.relativePath,
                                    ModelHotfixRejectionCode.IO_ERROR,
                                    "Pack download failed: ${dl.reason.name}",
                                )
                                doneCount++
                                onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                            }
                        }

                        is UpdateDownloadResult.Downloaded -> {
                            downloadedZip = dl.update.file
                            onItemProgress(ModelBatchProgress(doneCount, total, lead.id, ModelBatchPhase.INSTALLING))
                            val selectedIds = batchItems.mapTo(linkedSetOf()) { it.id }
                            var packReport: BatchModelInstallReport? = null
                            runUnderIdleGate {
                                packReport = withContext(MaaDispatchers.IO) {
                                    ModelHotfixManager.installModelPackZip(
                                        zipFile = dl.update.file,
                                        expectedArchiveSha256 = packSha,
                                        selectedModelIds = selectedIds,
                                        source = HotfixSource.GITHUB,
                                        baseDir = baseDir,
                                        policy = policy.copy(requireSha256 = true),
                                    )
                                }
                            }
                            val report = packReport!!
                            val succeededById = report.succeeded.associateBy { it.id.lowercase(Locale.US) }
                            val failedById = report.failed.associateBy { it.modelId.lowercase(Locale.US) }
                            for (item in batchItems) {
                                val key = item.id.lowercase(Locale.US)
                                val okEntry = succeededById[key]
                                val failEntry = failedById[key]
                                doneCount++
                                when {
                                    okEntry != null -> {
                                        succeeded += okEntry
                                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.DONE))
                                    }

                                    failEntry != null -> {
                                        failed += failEntry
                                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                                    }

                                    else -> {
                                        failed += FailedModelInstall(
                                            item.id,
                                            item.relativePath,
                                            ModelHotfixRejectionCode.MODEL_FILE_MISSING,
                                            "Model ${item.id} not found inside group pack",
                                        )
                                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                                    }
                                }
                            }
                        }
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    val code = (e as? ModelHotfixValidationException)?.code ?: ModelHotfixRejectionCode.IO_ERROR
                    for (item in batchItems) {
                        failed += FailedModelInstall(item.id, item.relativePath, code, e.message ?: code.name)
                        doneCount++
                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                    }
                } finally {
                    downloadedZip?.delete()
                    if (expectedZip.exists()) expectedZip.delete()
                }
            }

            // 2. 逐个执行直链单模型项（单条失败绝不中断同批其余项）
            for (item in directItems) {
                val directUrl = item.directDownloadUrl
                if (directUrl == null) {
                    failed += FailedModelInstall(
                        item.id,
                        item.relativePath,
                        ModelHotfixRejectionCode.MODEL_FILE_MISSING,
                        "No downloadable asset available for ${item.id}",
                    )
                    doneCount++
                    onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                    continue
                }
                onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.DOWNLOADING))
                val outcome = downloadAndInstallDirectModel(
                    item = item,
                    directUrl = directUrl,
                    baseDir = baseDir,
                    policy = policy,
                    cacheDir = cacheDir,
                    onProgress = { _, _ -> },
                    runUnderIdleGate = runUnderIdleGate,
                    onInstalledRefresh = {},
                )
                doneCount++
                when (outcome) {
                    is SingleModelUpdateOutcome.Installed -> {
                        succeeded += outcome.entry
                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.DONE))
                    }

                    is SingleModelUpdateOutcome.ValidationFailed -> {
                        failed += FailedModelInstall(item.id, item.relativePath, outcome.code, outcome.detail)
                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                    }

                    is SingleModelUpdateOutcome.DownloadFailed -> {
                        failed += FailedModelInstall(
                            item.id,
                            item.relativePath,
                            ModelHotfixRejectionCode.IO_ERROR,
                            "Download failed: ${outcome.failure.name}",
                        )
                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                    }

                    is SingleModelUpdateOutcome.Failed -> {
                        failed += FailedModelInstall(item.id, item.relativePath, ModelHotfixRejectionCode.IO_ERROR, "Install failed")
                        onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                    }
                }
            }
            completedNormally = true
        } finally {
            // 即使中途取消，只要已有模型成功落盘，仍须在 NonCancellable 中刷新 PI/Repository/OCR/UI
            if (succeeded.isNotEmpty()) {
                if (completedNormally) {
                    runUnderIdleGate { onInstalledRefresh() }
                } else {
                    withContext(NonCancellable) {
                        runCatching { onInstalledRefresh() }
                            .onFailure { Timber.tag(LOG_TAG).w(it, "Failed to refresh installed models after cancelled batch") }
                    }
                }
            }
        }
        return BatchModelInstallReport(succeeded = succeeded, failed = failed, skipped = skipped)
    }

    private suspend fun downloadAndInstallDirectModel(
        item: RemoteModelUpdateItem,
        directUrl: String,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
        cacheDir: File,
        onProgress: (Long, Long) -> Unit,
        runUnderIdleGate: suspend (suspend () -> Unit) -> Unit,
        onInstalledRefresh: suspend () -> Unit,
    ): SingleModelUpdateOutcome {
        val ext = if (item.relativePath.endsWith(".txt", ignoreCase = true)) ".txt" else ".onnx"
        val tempFileName = "petit-model-${safeSlug(item.id)}-${item.remoteSha256.take(12)}$ext"
        val expectedFile = File(cacheDir, tempFileName)
        var downloadedFile: File? = null
        return try {
            val dl = downloader.downloadToFile(
                update = ResolvedUpdate(UpdateSource.GITHUB, item.version, directUrl, item.remoteSha256),
                targetDir = cacheDir,
                fileName = tempFileName,
                onProgress = onProgress,
            )
            when (dl) {
                is UpdateDownloadResult.Failed -> SingleModelUpdateOutcome.DownloadFailed(dl.reason, dl.detail)
                is UpdateDownloadResult.Downloaded -> {
                    downloadedFile = dl.update.file
                    var installedEntry: InstalledHotfixModelEntry? = null
                    runUnderIdleGate {
                        installedEntry = withContext(MaaDispatchers.IO) {
                            ModelHotfixManager.installSingleModelFile(
                                sourceFile = dl.update.file,
                                relativePath = item.relativePath,
                                modelId = item.id,
                                role = item.role,
                                group = item.group,
                                precision = item.precision,
                                version = item.version,
                                minAgentAbiRev = item.minAgentAbiRev,
                                expectedSha256 = item.remoteSha256,
                                source = HotfixSource.GITHUB,
                                baseDir = baseDir,
                                policy = policy.copy(requireSha256 = true),
                            )
                        }
                        onInstalledRefresh()
                    }
                    SingleModelUpdateOutcome.Installed(installedEntry!!)
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: ModelHotfixValidationException) {
            Timber.tag(LOG_TAG).w(e, "Single model validation failed (%s)", e.code)
            SingleModelUpdateOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Single model update failed for %s", item.id)
            SingleModelUpdateOutcome.Failed(uiTextFromFramework(e.message ?: e.javaClass.simpleName))
        } finally {
            downloadedFile?.delete()
            if (expectedFile.exists()) expectedFile.delete()
        }
    }

    private suspend fun downloadAndInstallSingleFromPack(
        item: RemoteModelUpdateItem,
        packUrl: String,
        packSha: String,
        baseDir: File,
        policy: ModelHotfixInstallPolicy,
        cacheDir: File,
        onProgress: (Long, Long) -> Unit,
        runUnderIdleGate: suspend (suspend () -> Unit) -> Unit,
        onInstalledRefresh: suspend () -> Unit,
    ): SingleModelUpdateOutcome {
        val tempFileName = "petit-model-pack-${safeSlug(item.id)}-${packSha.take(12)}.zip"
        val expectedZip = File(cacheDir, tempFileName)
        var downloadedZip: File? = null
        return try {
            val dl = downloader.downloadToFile(
                update = ResolvedUpdate(UpdateSource.GITHUB, item.version, packUrl, packSha),
                targetDir = cacheDir,
                fileName = tempFileName,
                onProgress = onProgress,
            )
            when (dl) {
                is UpdateDownloadResult.Failed -> SingleModelUpdateOutcome.DownloadFailed(dl.reason, dl.detail)
                is UpdateDownloadResult.Downloaded -> {
                    downloadedZip = dl.update.file
                    var report: BatchModelInstallReport? = null
                    runUnderIdleGate {
                        val installedReport = withContext(MaaDispatchers.IO) {
                            ModelHotfixManager.installModelPackZip(
                                zipFile = dl.update.file,
                                expectedArchiveSha256 = packSha,
                                selectedModelIds = setOf(item.id),
                                source = HotfixSource.GITHUB,
                                baseDir = baseDir,
                                policy = policy.copy(requireSha256 = true),
                            )
                        }
                        report = installedReport
                        if (installedReport.succeeded.isNotEmpty()) {
                            onInstalledRefresh()
                        }
                    }
                    val finalReport = report!!
                    finalReport.succeeded.firstOrNull()?.let { return SingleModelUpdateOutcome.Installed(it) }
                    finalReport.failed.firstOrNull()?.let {
                        return SingleModelUpdateOutcome.ValidationFailed(it.code, it.message)
                    }
                    SingleModelUpdateOutcome.ValidationFailed(
                        ModelHotfixRejectionCode.MODEL_FILE_MISSING,
                        "Model ${item.id} was not found inside pack",
                    )
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: ModelHotfixValidationException) {
            SingleModelUpdateOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            SingleModelUpdateOutcome.Failed(uiTextFromFramework(e.message ?: e.javaClass.simpleName))
        } finally {
            downloadedZip?.delete()
            if (expectedZip.exists()) expectedZip.delete()
        }
    }

    private fun resolveLocalActiveModelSha(piRoot: File, cleanPath: String): Pair<String?, ModelLocalSource> {
        val hotfixFile = runCatching {
            ZipSafety.resolveSafeTarget(ModelHotfixManager.modelHotfixDir(piRoot), cleanPath)
        }.getOrNull()
        if (hotfixFile != null && hotfixFile.isFile) {
            val sha = runCatching { PiManifest.sha256OfFile(hotfixFile).second }.getOrNull()
            if (sha != null) return sha to ModelLocalSource.MODEL_HOTFIX
        }
        val bundledFile = runCatching {
            ZipSafety.resolveSafeTarget(File(piRoot, "resource"), cleanPath)
        }.getOrNull()
        if (bundledFile != null && bundledFile.isFile) {
            val sha = runCatching { PiManifest.sha256OfFile(bundledFile).second }.getOrNull()
            if (sha != null) return sha to ModelLocalSource.BUNDLED
        }
        return null to ModelLocalSource.MISSING
    }

    private fun resolveDirectModelUrl(
        entry: com.aliothmoon.maafw.project.ModelPackManifestEntry,
        id: String,
        assets: List<GitHubReleasesApi.Asset>,
    ): String? {
        entry.url?.trim()?.takeIf { it.startsWith("https://", ignoreCase = true) }?.let { return it }
        entry.assetName?.trim()?.takeIf(String::isNotEmpty)?.let { explicitName ->
            assets.firstOrNull { it.name.equals(explicitName, ignoreCase = true) }?.let { return it.downloadUrl }
        }
        val prefix = "petitmeow-model-$id-v"
        return assets.firstOrNull { asset ->
            asset.name.startsWith(prefix, ignoreCase = true) &&
                (asset.name.endsWith(".onnx", ignoreCase = true) || asset.name.endsWith(".txt", ignoreCase = true))
        }?.downloadUrl
    }

    private fun findPackAssetForModel(
        id: String,
        group: ModelHotfixGroup,
        assets: List<GitHubReleasesApi.Asset>,
    ): GitHubReleasesApi.Asset? {
        val groupPrefix = "petitmeow-model-pack-${group.wire}-v"
        assets.firstOrNull { it.name.startsWith(groupPrefix, ignoreCase = true) && it.name.endsWith(".zip", ignoreCase = true) }
            ?.let { return it }
        val singlePrefix = "petitmeow-model-pack-single-$id-v"
        assets.firstOrNull { it.name.startsWith(singlePrefix, ignoreCase = true) && it.name.endsWith(".zip", ignoreCase = true) }
            ?.let { return it }
        return assets.firstOrNull {
            it.name.startsWith("petitmeow-model-pack-all-v", ignoreCase = true) &&
                it.name.endsWith(".zip", ignoreCase = true)
        }
    }

    private suspend fun resolveAssetSha256(
        release: GitHubReleasesApi.Release,
        asset: GitHubReleasesApi.Asset,
    ): String? {
        HotfixSecurityGates.normalizeSha256(asset.sha256)?.let { return it }
        val companion = release.assets.firstOrNull { it.name.equals("${asset.name}.sha256", ignoreCase = true) }
            ?: return null
        return try {
            val resp = helper.get(companion.downloadUrl, headers = mapOf("User-Agent" to MiscConstants.BROWSER_UA))
            val body = resp.readBody()
            if (resp.code in 200..299) HotfixUpdateService.parseSha256Text(body, asset.name) else null
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Failed to fetch companion sha256 for %s", asset.name)
            null
        }
    }

    private fun defaultDownloadDir(baseDir: File): File =
        runCatching { AppPaths.UPDATES_CACHE_DIR }.getOrElse { File(baseDir, "model_hotfix_downloads") }

    private fun safeSlug(raw: String): String =
        raw.replace(UNSAFE_FILE_CHARS, "_").take(36).ifBlank { "model" }

    private companion object {
        const val LOG_TAG = "ModelHotfixUpdate"
        val MANIFEST_ASSET_REGEX = Regex("""^petitmeow-models-manifest-v.*\.json$""", RegexOption.IGNORE_CASE)
        val UNSAFE_FILE_CHARS = Regex("""[^A-Za-z0-9._-]""")
    }
}
