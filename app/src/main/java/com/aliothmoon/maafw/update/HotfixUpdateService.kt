package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.project.HotfixInstallPolicy
import com.aliothmoon.maafw.project.HotfixInstallResult
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.HotfixValidationException
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import java.util.Locale

/**
 * GitHub + Mirror酱 双源轻量资源热更新服务：
 * - 严格复用共享 [HttpClientHelper]、[OkHttpUpdateDownloader]、[GitHubReleasesApi] 与 [MirrorChyanLatestApi]，
 *   完全遵循系统代理配置，零静默联网；
 * - GitHub 源优先匹配 `petitmeow-hotfix-*.zip`，次选 `petitmeow-resource-*-lite.zip`，
 *   提取 API `digest` 或同名 `.sha256` 伴随文件校验值；缺失合法 SHA-256 时标记校验缺失并拒绝安装；
 * - Mirror酱 源在配置非空 `mirrorchyanHotfixRid` 时按架构无关 `AndroidAbi.UNIVERSAL` 查询，并强制要求非空 `sha256`。
 */
class HotfixUpdateService internal constructor(
    private val helper: HttpClientHelper,
    private val githubApi: GitHubReleasesApi,
    private val mirrorApi: MirrorChyanLatestApi,
    private val downloader: OkHttpUpdateDownloader,
) {
    /** 手动（或经用户显式开启开关后）检查远端轻量热更包。 */
    suspend fun checkForHotfix(request: HotfixCheckRequest): HotfixCheckResult =
        withContext(MaaDispatchers.Default) {
            Timber.tag(LOG_TAG).i(
                "checkForHotfix source=%s currentVersion=%s channel=%s",
                request.source,
                request.currentVersion,
                request.channel,
            )
            when (request.source) {
                UpdateSource.GITHUB -> checkGitHub(request)
                UpdateSource.MIRRORCHYAN -> checkMirrorChyan(request)
            }
        }

    /**
     * 下载热更包至临时文件 -> 强校验 SHA-256 -> 在调用方提供的 `runUnderIdleGate`（即 `runLauncher.whenIdle`）内
     * 执行 [HotfixOverlayManager.installFromFile] 与资源/项目/OCR 刷新。
     */
    suspend fun downloadAndInstallHotfix(
        candidate: HotfixUpdateCandidate,
        currentVersion: String,
        channel: UpdateChannel = UpdateChannel.STABLE,
        mirrorchyanHotfixRid: String? = null,
        mirrorchyanCdk: String? = null,
        baseDir: File = AppPaths.ROOT,
        baseBundledManifestSha256: String? = null,
        policy: HotfixInstallPolicy = HotfixInstallPolicy(),
        downloadCacheDir: File? = null,
        onDownloadProgress: (downloadedBytes: Long, totalBytes: Long) -> Unit = { _, _ -> },
        runUnderIdleGate: suspend (suspend () -> HotfixInstallResult) -> HotfixInstallResult = { block -> block() },
        onInstalledRefresh: suspend () -> Unit = {},
    ): HotfixInstallOutcome {
        if (candidate.digestMissing) {
            return HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)
        }
        val resolved = resolveDownloadTarget(
            candidate = candidate,
            currentVersion = currentVersion,
            channel = channel,
            mirrorchyanHotfixRid = mirrorchyanHotfixRid,
            mirrorchyanCdk = mirrorchyanCdk,
        )
        val target = when (resolved) {
            is ResolvedTarget.Ready -> resolved.update
            is ResolvedTarget.Failed -> return resolved.outcome
        }

        val normalizedSha = normalizeSha256Hex(target.sha256)
            ?: return HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)

        val cacheDir = HotfixTransportHelper.resolveDownloadCacheDir(downloadCacheDir, baseDir, "hotfix_downloads")
        val safeVer = HotfixTransportHelper.safeFileSlug(target.version, MAX_VERSION_NAME_LEN, "hotfix")
        val tempFileName = "petit-hotfix-$safeVer-${normalizedSha.take(12)}.zip"
        val hotfixSource = when (candidate.source) {
            UpdateSource.GITHUB -> HotfixSource.GITHUB
            UpdateSource.MIRRORCHYAN -> HotfixSource.MIRRORCHYAN
        }

        return try {
            when (
                val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                    downloader = downloader,
                    update = target.copy(sha256 = normalizedSha),
                    cacheDir = cacheDir,
                    tempFileName = tempFileName,
                    onDownloadProgress = onDownloadProgress,
                    runUnderIdleGate = runUnderIdleGate,
                ) { downloadedZip ->
                    val res = withContext(MaaDispatchers.IO) {
                        HotfixOverlayManager.installFromFile(
                            zipFile = downloadedZip,
                            source = hotfixSource,
                            expectedArchiveSha256 = normalizedSha,
                            baseDir = baseDir,
                            baseBundledManifestSha256 = baseBundledManifestSha256,
                            policy = policy.copy(requireArchiveSha256 = true),
                            expectedVersion = candidate.version,
                        )
                    }
                    onInstalledRefresh()
                    res
                }
            ) {
                is StagedDownloadOutcome.DownloadFailed -> HotfixInstallOutcome.DownloadFailed(staged.failure, staged.detail)
                is StagedDownloadOutcome.Installed -> HotfixInstallOutcome.Installed(staged.value)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: HotfixValidationException) {
            Timber.tag(LOG_TAG).w(e, "Hotfix validation rejected (%s)", e.code)
            HotfixInstallOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Hotfix install failed")
            HotfixInstallOutcome.Failed(uiTextFromFramework(e.message ?: e.javaClass.simpleName))
        }
    }

    private suspend fun checkGitHub(request: HotfixCheckRequest): HotfixCheckResult = try {
        val currentVersion = UpdateVersion.parse(request.currentVersion)
            ?: return HotfixCheckResult.Failed(
                UpdateSource.GITHUB,
                UpdateCheckFailure.VERSION_INVALID,
                detail = uiTextFromFramework(request.currentVersion),
            )
        val repository = githubApi.parseRepository(request.githubRepository)
            ?: return HotfixCheckResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.MISSING_CONFIGURATION)

        val releases = when (val outcome = githubApi.releases(repository)) {
            is UpdateSourceOutcome.Failed -> return HotfixCheckResult.Failed(
                UpdateSource.GITHUB,
                outcome.reason,
                detail = outcome.detail,
            )

            is UpdateSourceOutcome.Ok -> outcome.value
        }

        val best = githubApi.latestEligible(releases, request.channel) { release ->
            selectGitHubHotfixAsset(release.assets)
        } ?: return HotfixCheckResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET)

        if (best.version <= currentVersion) {
            return HotfixCheckResult.UpToDate(UpdateSource.GITHUB, best.release.tag)
        }

        val (asset, isLiteFallback) = best.payload
        val sha256 = HotfixTransportHelper.resolveGitHubAssetSha256(helper, best.release, asset, LOG_TAG)
        HotfixCheckResult.Available(
            HotfixUpdateCandidate(
                source = UpdateSource.GITHUB,
                version = best.release.tag,
                assetName = asset.name,
                downloadUrl = asset.downloadUrl,
                sha256 = sha256,
                releaseNotes = best.release.body,
                releaseNotesUrl = best.release.htmlUrl ?: githubApi.releasesPageUrl(repository),
                isLiteFallback = isLiteFallback,
                digestMissing = sha256 == null,
            ),
        )
    } catch (e: CancellationException) {
        throw e
    } catch (e: Exception) {
        Timber.tag(LOG_TAG).w(e, "GitHub hotfix check failed")
        HotfixCheckResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NETWORK)
    }

    private suspend fun checkMirrorChyan(request: HotfixCheckRequest): HotfixCheckResult {
        val rid = request.mirrorchyanHotfixRid?.trim()?.takeIf(String::isNotBlank)
            ?: return HotfixCheckResult.Failed(UpdateSource.MIRRORCHYAN, UpdateCheckFailure.MISSING_CONFIGURATION)
        if (!HotfixTransportHelper.isValidHotfixRid(rid)) {
            Timber.tag(LOG_TAG).w("Rejected illegal mirrorchyanHotfixRid syntax")
            return HotfixCheckResult.Failed(UpdateSource.MIRRORCHYAN, UpdateCheckFailure.INVALID_RESPONSE)
        }
        val currentVersion = UpdateVersion.parse(request.currentVersion)
            ?: return HotfixCheckResult.Failed(
                UpdateSource.MIRRORCHYAN,
                UpdateCheckFailure.VERSION_INVALID,
                detail = uiTextFromFramework(request.currentVersion),
            )

        val latest = when (
            val outcome = HotfixTransportHelper.queryMirrorChyanLatest(
                mirrorApi = mirrorApi,
                rawRid = rid,
                channel = request.channel,
                currentVersion = request.currentVersion,
                cdk = null,
                logTag = LOG_TAG,
            )
        ) {
            is UpdateSourceOutcome.Failed -> return HotfixCheckResult.Failed(
                UpdateSource.MIRRORCHYAN,
                outcome.reason,
                detail = outcome.detail,
            )

            is UpdateSourceOutcome.Ok -> outcome.value
        }

        val latestVersion = UpdateVersion.parse(latest.version)
            ?: return HotfixCheckResult.Failed(
                UpdateSource.MIRRORCHYAN,
                UpdateCheckFailure.VERSION_INVALID,
                detail = uiTextFromFramework(latest.version),
            )
        if (latestVersion <= currentVersion) {
            return HotfixCheckResult.UpToDate(UpdateSource.MIRRORCHYAN, latest.version)
        }

        val sha256 = normalizeSha256Hex(latest.sha256)
        return HotfixCheckResult.Available(
            HotfixUpdateCandidate(
                source = UpdateSource.MIRRORCHYAN,
                version = latest.version,
                assetName = "$rid-${latest.version}.zip",
                downloadUrl = latest.url,
                sha256 = sha256,
                releaseNotes = latest.releaseNote,
                digestMissing = sha256 == null,
            ),
        )
    }

    private suspend fun resolveDownloadTarget(
        candidate: HotfixUpdateCandidate,
        currentVersion: String,
        channel: UpdateChannel,
        mirrorchyanHotfixRid: String?,
        mirrorchyanCdk: String?,
    ): ResolvedTarget {
        if (candidate.source == UpdateSource.GITHUB) {
            val url = candidate.downloadUrl?.takeIf(String::isNotBlank)
                ?: return ResolvedTarget.Failed(HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_URL))
            val sha = normalizeSha256Hex(candidate.sha256)
                ?: return ResolvedTarget.Failed(HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST))
            return ResolvedTarget.Ready(
                ResolvedUpdate(
                    source = UpdateSource.GITHUB,
                    version = candidate.version,
                    downloadUrl = url,
                    sha256 = sha,
                ),
            )
        }

        return when (
            val outcome = HotfixTransportHelper.resolveMirrorChyanDownload(
                mirrorApi = mirrorApi,
                candidateVersion = candidate.version,
                rawRid = mirrorchyanHotfixRid,
                channel = channel,
                currentVersion = currentVersion,
                rawCdk = mirrorchyanCdk,
                existingUrl = candidate.downloadUrl,
                existingSha256 = candidate.sha256,
                logTag = LOG_TAG,
            )
        ) {
            is MirrorResolveOutcome.Ready -> ResolvedTarget.Ready(outcome.update)
            is MirrorResolveOutcome.DownloadFailed ->
                ResolvedTarget.Failed(HotfixInstallOutcome.DownloadFailed(outcome.failure, outcome.detail))

            is MirrorResolveOutcome.CheckFailed -> ResolvedTarget.Failed(
                HotfixInstallOutcome.Failed(HotfixTransportHelper.formatFailureUiText(outcome.reason, outcome.detail)),
            )
        }
    }

    private sealed interface ResolvedTarget {
        data class Ready(val update: ResolvedUpdate) : ResolvedTarget
        data class Failed(val outcome: HotfixInstallOutcome) : ResolvedTarget
    }

    companion object {
        private const val LOG_TAG = "HotfixUpdate"
        private const val MAX_VERSION_NAME_LEN = 48

        private val HOTFIX_ASSET_PATTERN = Regex("""^petitmeow-hotfix-.*\.zip$""", RegexOption.IGNORE_CASE)
        private val LITE_ASSET_PATTERN = Regex("""^petitmeow-resource-.*-lite\.zip$""", RegexOption.IGNORE_CASE)
        private val BASELINE_SPECIFIC_PATTERN = Regex("""-(720p|1080p)(-lite)?\.zip$""", RegexOption.IGNORE_CASE)

        internal fun isValidHotfixRid(rid: String): Boolean =
            HotfixTransportHelper.isValidHotfixRid(rid)

        /**
         * 优先匹配 `petitmeow-hotfix-*.zip`，次选 `petitmeow-resource-*-lite.zip`。
         * 同层级内优先选全分辨率通用包（不带 `-720p` / `-1080p` 后缀），返回值 `second` 表示是否走了 lite 回退。
         */
        internal fun selectGitHubHotfixAsset(
            assets: List<GitHubReleasesApi.Asset>,
        ): Pair<GitHubReleasesApi.Asset, Boolean>? {
            val hotfixMatches = assets.filter { HOTFIX_ASSET_PATTERN.matches(it.name) }
            if (hotfixMatches.isNotEmpty()) {
                return pickPreferredVariant(hotfixMatches) to false
            }
            val liteMatches = assets.filter { LITE_ASSET_PATTERN.matches(it.name) }
            if (liteMatches.isNotEmpty()) {
                return pickPreferredVariant(liteMatches) to true
            }
            return null
        }

        private fun pickPreferredVariant(matches: List<GitHubReleasesApi.Asset>): GitHubReleasesApi.Asset =
            matches.sortedWith(
                compareBy<GitHubReleasesApi.Asset> { BASELINE_SPECIFIC_PATTERN.containsMatchIn(it.name) }
                    .thenBy { it.name.lowercase(Locale.US) },
            ).first()

        internal fun parseSha256Text(raw: String, targetAssetName: String? = null): String? =
            HotfixTransportHelper.parseSha256Text(raw, targetAssetName)
    }
}
