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
import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import java.util.Locale

/**
 * ONNX 单模型与按组/多选分批在线热更新服务（GitHub + Mirror酱 双源）：
 * - 严格复用共享 [HttpClientHelper]、[GitHubReleasesApi]、[MirrorChyanLatestApi] 与 [OkHttpUpdateDownloader]
 *   （遵循系统 HTTP 代理，纯手动触发）；
 * - GitHub 源从 Release 检索 `petitmeow-models-manifest-v*.json` 并关联单模型 `.onnx` / 分组包 `.zip` 资产，
 *   对比远端 `sha256` 与本机生效文件（优先 `pi/model-hotfix/`，次选 `pi/resource/`），支持单模型与分批更新；
 * - Mirror酱 源在配置合法 `mirrorchyanModelRid` 时复用 [HotfixTransportHelper] 的 `AndroidAbi.UNIVERSAL` 探测与
 *   CDK 解析路径下载模型合集包并逐模型校验落盘，支持显式失败回退 GitHub。
 */
class ModelHotfixUpdateService internal constructor(
    private val helper: HttpClientHelper,
    private val githubApi: GitHubReleasesApi,
    private val mirrorApi: MirrorChyanLatestApi,
    private val downloader: OkHttpUpdateDownloader,
) {
    /**
     * 手动检查远端模型更新：
     * - [source] == [UpdateSource.GITHUB]：拉取远端模型清单并与本机生效模型比对差异，按 4 组返回；
     * - [source] == [UpdateSource.MIRRORCHYAN]：按 `AndroidAbi.UNIVERSAL` 查询 Mirror酱 模型包版本；
     *   当 [allowGitHubFallback] 为 true 且非非法 RID 语法时，Mirror酱 不可用自动回退至 GitHub 清单检查。
     */
    suspend fun checkModelUpdates(
        githubRepository: String?,
        channel: UpdateChannel = UpdateChannel.STABLE,
        baseDir: File = AppPaths.ROOT,
        currentAgentAbiRev: Long = BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV,
        source: UpdateSource = UpdateSource.GITHUB,
        mirrorchyanModelRid: String? = null,
        currentVersion: String = BuildConfig.VERSION_NAME,
        allowGitHubFallback: Boolean = false,
    ): ModelUpdateCheckResult = withContext(MaaDispatchers.Default) {
        if (source == UpdateSource.MIRRORCHYAN) {
            val mirrorRes = checkMirrorChyanModels(
                mirrorchyanModelRid = mirrorchyanModelRid,
                channel = channel,
                currentVersion = currentVersion,
            )
            if (mirrorRes is ModelUpdateCheckResult.Ready) return@withContext mirrorRes
            val failed = mirrorRes as ModelUpdateCheckResult.Failed
            // 非法 RID 语法必须 fail-closed，严禁静默回退掩盖注入输入
            val canFallback = allowGitHubFallback &&
                failed.reason != UpdateCheckFailure.INVALID_RESPONSE &&
                githubApi.parseRepository(githubRepository) != null
            if (!canFallback) return@withContext failed
            Timber.tag(LOG_TAG).w("MirrorChyan model check failed (%s); falling back to GitHub", failed.reason)
        }
        checkGitHubModels(githubRepository, channel, baseDir, currentAgentAbiRev)
    }

    /** 下载 Mirror酱 模型合集包 -> 校验整包 SHA-256 -> 在空闲闸门内逐模型校验落盘并刷新。 */
    suspend fun downloadAndInstallMirrorModelBundle(
        candidate: MirrorChyanModelBundleCandidate,
        currentVersion: String,
        channel: UpdateChannel = UpdateChannel.STABLE,
        mirrorchyanCdk: String? = null,
        selectedModelIds: Set<String>? = null,
        baseDir: File = AppPaths.ROOT,
        policy: ModelHotfixInstallPolicy = ModelHotfixInstallPolicy(),
        downloadCacheDir: File? = null,
        onDownloadProgress: (downloadedBytes: Long, totalBytes: Long) -> Unit = { _, _ -> },
        runUnderIdleGate: suspend (suspend () -> Unit) -> Unit = { block -> block() },
        onInstalledRefresh: suspend () -> Unit = {},
    ): ModelBundleInstallOutcome {
        if (candidate.digestMissing) {
            return ModelBundleInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)
        }
        val target = when (
            val resolved = HotfixTransportHelper.resolveMirrorChyanDownload(
                mirrorApi = mirrorApi,
                candidateVersion = candidate.version,
                rawRid = candidate.rid,
                channel = channel,
                currentVersion = currentVersion,
                rawCdk = mirrorchyanCdk,
                existingUrl = candidate.downloadUrl,
                existingSha256 = candidate.sha256,
                logTag = LOG_TAG,
            )
        ) {
            is MirrorResolveOutcome.Ready -> resolved.update
            is MirrorResolveOutcome.DownloadFailed ->
                return ModelBundleInstallOutcome.DownloadFailed(resolved.failure, resolved.detail)

            is MirrorResolveOutcome.CheckFailed ->
                return ModelBundleInstallOutcome.Failed(
                    reason = resolved.reason,
                    message = HotfixTransportHelper.formatFailureUiText(resolved.reason, resolved.detail),
                )
        }

        val normalizedSha = normalizeSha256Hex(target.sha256)
            ?: return ModelBundleInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)
        val cacheDir = HotfixTransportHelper.resolveDownloadCacheDir(downloadCacheDir, baseDir, DOWNLOAD_FALLBACK_DIR)
        val safeVer = HotfixTransportHelper.safeFileSlug(target.version, 36, "mirror")
        val tempFileName = "petit-model-mirror-$safeVer-${normalizedSha.take(12)}.zip"

        return try {
            when (
                val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                    downloader = downloader,
                    update = target.copy(sha256 = normalizedSha),
                    cacheDir = cacheDir,
                    tempFileName = tempFileName,
                    onDownloadProgress = onDownloadProgress,
                    runUnderIdleGate = { block -> HotfixTransportHelper.runInUnitIdleGate(runUnderIdleGate, block) },
                ) { downloadedZip ->
                    val report = withContext(MaaDispatchers.IO) {
                        ModelHotfixManager.installModelPackZip(
                            zipFile = downloadedZip,
                            expectedArchiveSha256 = normalizedSha,
                            selectedModelIds = selectedModelIds,
                            source = HotfixSource.MIRRORCHYAN,
                            baseDir = baseDir,
                            policy = policy.copy(requireSha256 = true),
                        )
                    }
                    if (report.succeeded.isNotEmpty()) {
                        onInstalledRefresh()
                    }
                    report
                }
            ) {
                is StagedDownloadOutcome.DownloadFailed ->
                    ModelBundleInstallOutcome.DownloadFailed(staged.failure, staged.detail)

                is StagedDownloadOutcome.Installed ->
                    ModelBundleInstallOutcome.Installed(staged.value)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: ModelHotfixValidationException) {
            Timber.tag(LOG_TAG).w(e, "MirrorChyan model bundle validation failed (%s)", e.code)
            ModelBundleInstallOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "MirrorChyan model bundle install failed")
            ModelBundleInstallOutcome.Failed(message = uiTextFromFramework(e.message ?: e.javaClass.simpleName))
        }
    }

    private suspend fun checkMirrorChyanModels(
        mirrorchyanModelRid: String?,
        channel: UpdateChannel,
        currentVersion: String,
    ): ModelUpdateCheckResult {
        val rid = mirrorchyanModelRid?.trim()?.takeIf(String::isNotBlank)
            ?: return ModelUpdateCheckResult.Failed(UpdateCheckFailure.MISSING_CONFIGURATION)
        if (!HotfixTransportHelper.isValidHotfixRid(rid)) {
            Timber.tag(LOG_TAG).w("Rejected illegal mirrorchyanModelRid syntax")
            return ModelUpdateCheckResult.Failed(UpdateCheckFailure.INVALID_RESPONSE)
        }
        val currentParsed = UpdateVersion.parse(currentVersion)
            ?: return ModelUpdateCheckResult.Failed(
                UpdateCheckFailure.VERSION_INVALID,
                uiTextFromFramework(currentVersion),
            )
        val latest = when (
            val outcome = HotfixTransportHelper.queryMirrorChyanLatest(
                mirrorApi = mirrorApi,
                rawRid = rid,
                channel = channel,
                currentVersion = currentVersion,
                cdk = null,
                logTag = LOG_TAG,
            )
        ) {
            is UpdateSourceOutcome.Failed -> return ModelUpdateCheckResult.Failed(outcome.reason, outcome.detail)
            is UpdateSourceOutcome.Ok -> outcome.value
        }
        val latestVersion = UpdateVersion.parse(latest.version)
            ?: return ModelUpdateCheckResult.Failed(
                UpdateCheckFailure.VERSION_INVALID,
                uiTextFromFramework(latest.version),
            )
        val isUpdateAvailable = latestVersion > currentParsed
        val normalizedSha = normalizeSha256Hex(latest.sha256)
        val assetName = "$rid-${latest.version}.zip"
        val bundle = MirrorChyanModelBundleCandidate(
            version = latest.version,
            rid = rid,
            assetName = assetName,
            downloadUrl = latest.url,
            sha256 = normalizedSha,
            releaseNotes = latest.releaseNote,
            isUpdateAvailable = isUpdateAvailable,
            digestMissing = normalizedSha == null,
        )
        return ModelUpdateCheckResult.Ready(
            ModelUpdateCheckReport(
                releaseVersion = latest.version,
                manifestAssetName = assetName,
                items = emptyList(),
                itemsByGroup = ModelHotfixGroup.entries.associateWith { emptyList() },
                source = UpdateSource.MIRRORCHYAN,
                mirrorBundle = bundle,
            ),
        )
    }

    private suspend fun checkGitHubModels(
        githubRepository: String?,
        channel: UpdateChannel,
        baseDir: File,
        currentAgentAbiRev: Long,
    ): ModelUpdateCheckResult = try {
        val repository = githubApi.parseRepository(githubRepository)
            ?: return ModelUpdateCheckResult.Failed(UpdateCheckFailure.MISSING_CONFIGURATION)

        val releases = when (val outcome = githubApi.releases(repository)) {
            is UpdateSourceOutcome.Failed -> return ModelUpdateCheckResult.Failed(outcome.reason, outcome.detail)
            is UpdateSourceOutcome.Ok -> outcome.value
        }

        val best = githubApi.latestEligible(releases, channel) { release ->
            release.assets.firstOrNull { MANIFEST_ASSET_REGEX.matches(it.name) }
        } ?: return ModelUpdateCheckResult.Failed(UpdateCheckFailure.NO_MATCHING_ASSET)

        val release = best.release
        val manifestAsset = best.payload
        val manifestResp = helper.get(
            url = manifestAsset.downloadUrl,
            headers = mapOf("User-Agent" to MiscConstants.BROWSER_UA),
        )
        val manifestBody = manifestResp.readBody()
        if (manifestResp.code !in 200..299) {
            return ModelUpdateCheckResult.Failed(
                UpdateCheckFailure.HTTP,
                uiTextOf(R.string.update_detail_http_status, manifestResp.code),
            )
        }
        val manifest = try {
            AppJson.Lenient.decodeFromString(ModelPackManifest.serializer(), manifestBody)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Malformed remote models manifest %s", manifestAsset.name)
            return ModelUpdateCheckResult.Failed(UpdateCheckFailure.INVALID_RESPONSE)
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
                        HotfixTransportHelper.resolveGitHubAssetSha256(helper, release, packAsset, LOG_TAG)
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
                source = UpdateSource.GITHUB,
            ),
        )
    } catch (e: CancellationException) {
        throw e
    } catch (e: Exception) {
        Timber.tag(LOG_TAG).w(e, "checkModelUpdates failed")
        ModelUpdateCheckResult.Failed(UpdateCheckFailure.NETWORK)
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
        val cacheDir = HotfixTransportHelper.resolveDownloadCacheDir(downloadCacheDir, baseDir, DOWNLOAD_FALLBACK_DIR)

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
        val cacheDir = HotfixTransportHelper.resolveDownloadCacheDir(downloadCacheDir, baseDir, DOWNLOAD_FALLBACK_DIR)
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
                val tempName = "petit-model-pack-${HotfixTransportHelper.safeFileSlug(lead.group.wire, 36, "model")}-${packSha.take(12)}.zip"
                val selectedIds = batchItems.mapTo(linkedSetOf()) { it.id }
                try {
                    when (
                        val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                            downloader = downloader,
                            update = ResolvedUpdate(UpdateSource.GITHUB, lead.version, packUrl, packSha),
                            cacheDir = cacheDir,
                            tempFileName = tempName,
                            onBeforeInstall = {
                                onItemProgress(ModelBatchProgress(doneCount, total, lead.id, ModelBatchPhase.INSTALLING))
                            },
                            runUnderIdleGate = { block -> HotfixTransportHelper.runInUnitIdleGate(runUnderIdleGate, block) },
                        ) { downloadedZip ->
                            withContext(MaaDispatchers.IO) {
                                ModelHotfixManager.installModelPackZip(
                                    zipFile = downloadedZip,
                                    expectedArchiveSha256 = packSha,
                                    selectedModelIds = selectedIds,
                                    source = HotfixSource.GITHUB,
                                    baseDir = baseDir,
                                    policy = policy.copy(requireSha256 = true),
                                )
                            }
                        }
                    ) {
                        is StagedDownloadOutcome.DownloadFailed -> {
                            for (item in batchItems) {
                                failed += FailedModelInstall(
                                    item.id,
                                    item.relativePath,
                                    ModelHotfixRejectionCode.IO_ERROR,
                                    "Pack download failed: ${staged.failure.name}",
                                )
                                doneCount++
                                onItemProgress(ModelBatchProgress(doneCount, total, item.id, ModelBatchPhase.FAILED))
                            }
                        }

                        is StagedDownloadOutcome.Installed -> {
                            val report = staged.value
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
        val tempFileName = "petit-model-${HotfixTransportHelper.safeFileSlug(item.id, 36, "model")}-${item.remoteSha256.take(12)}$ext"
        return try {
            when (
                val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                    downloader = downloader,
                    update = ResolvedUpdate(UpdateSource.GITHUB, item.version, directUrl, item.remoteSha256),
                    cacheDir = cacheDir,
                    tempFileName = tempFileName,
                    onDownloadProgress = onProgress,
                    runUnderIdleGate = { block -> HotfixTransportHelper.runInUnitIdleGate(runUnderIdleGate, block) },
                ) { downloadedFile ->
                    val entry = withContext(MaaDispatchers.IO) {
                        ModelHotfixManager.installSingleModelFile(
                            sourceFile = downloadedFile,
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
                    entry
                }
            ) {
                is StagedDownloadOutcome.DownloadFailed -> SingleModelUpdateOutcome.DownloadFailed(staged.failure, staged.detail)
                is StagedDownloadOutcome.Installed -> SingleModelUpdateOutcome.Installed(staged.value)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: ModelHotfixValidationException) {
            Timber.tag(LOG_TAG).w(e, "Single model validation failed (%s)", e.code)
            SingleModelUpdateOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Single model update failed for %s", item.id)
            SingleModelUpdateOutcome.Failed(uiTextFromFramework(e.message ?: e.javaClass.simpleName))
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
        val tempFileName = "petit-model-pack-${HotfixTransportHelper.safeFileSlug(item.id, 36, "model")}-${packSha.take(12)}.zip"
        return try {
            when (
                val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                    downloader = downloader,
                    update = ResolvedUpdate(UpdateSource.GITHUB, item.version, packUrl, packSha),
                    cacheDir = cacheDir,
                    tempFileName = tempFileName,
                    onDownloadProgress = onProgress,
                    runUnderIdleGate = { block -> HotfixTransportHelper.runInUnitIdleGate(runUnderIdleGate, block) },
                ) { downloadedZip ->
                    val installedReport = withContext(MaaDispatchers.IO) {
                        ModelHotfixManager.installModelPackZip(
                            zipFile = downloadedZip,
                            expectedArchiveSha256 = packSha,
                            selectedModelIds = setOf(item.id),
                            source = HotfixSource.GITHUB,
                            baseDir = baseDir,
                            policy = policy.copy(requireSha256 = true),
                        )
                    }
                    if (installedReport.succeeded.isNotEmpty()) {
                        onInstalledRefresh()
                    }
                    installedReport
                }
            ) {
                is StagedDownloadOutcome.DownloadFailed -> SingleModelUpdateOutcome.DownloadFailed(staged.failure, staged.detail)
                is StagedDownloadOutcome.Installed -> {
                    val finalReport = staged.value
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

    private companion object {
        const val LOG_TAG = "ModelHotfixUpdate"
        const val DOWNLOAD_FALLBACK_DIR = "model_hotfix_downloads"
        val MANIFEST_ASSET_REGEX = Regex("""^petitmeow-models-manifest-v.*\.json$""", RegexOption.IGNORE_CASE)
    }
}
