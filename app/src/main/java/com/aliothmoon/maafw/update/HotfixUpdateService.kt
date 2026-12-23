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
 * GitHub Releases 轻量资源热更新服务：
 * - 严格复用共享 [HttpClientHelper]、[OkHttpUpdateDownloader] 与 [GitHubReleasesApi]，
 *   完全遵循系统代理配置，零静默联网；
 * - 优先匹配 `petitmeow-hotfix-*.zip`，次选 `petitmeow-resource-*-lite.zip`，
 *   提取 API `digest` 或同名 `.sha256` 伴随文件校验值；缺失合法 SHA-256 时标记校验缺失并拒绝安装。
 */
class HotfixUpdateService internal constructor(
    private val helper: HttpClientHelper,
    private val githubApi: GitHubReleasesApi,
    private val downloader: OkHttpUpdateDownloader,
) {
    /** 手动（或经用户显式开启开关后）检查远端轻量热更包。 */
    suspend fun checkForHotfix(request: HotfixCheckRequest): HotfixCheckResult =
        withContext(MaaDispatchers.Default) {
            Timber.tag(LOG_TAG).i(
                "checkForHotfix currentVersion=%s channel=%s",
                request.currentVersion,
                request.channel,
            )
            checkGitHub(request)
        }

    /**
     * 下载热更包至临时文件 -> 强校验 SHA-256 -> 在调用方提供的 `runUnderIdleGate`（即 `runLauncher.whenIdle`）内
     * 执行 [HotfixOverlayManager.installFromFile] 与资源/项目/OCR 刷新。
     */
    suspend fun downloadAndInstallHotfix(
        candidate: HotfixUpdateCandidate,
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
        val url = candidate.downloadUrl?.takeIf(String::isNotBlank)
            ?: return HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_URL)
        val normalizedSha = normalizeSha256Hex(candidate.sha256)
            ?: return HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)

        val target = ResolvedUpdate(
            source = UpdateSource.GITHUB,
            version = candidate.version,
            downloadUrl = url,
            sha256 = normalizedSha,
        )
        val cacheDir = HotfixTransportHelper.resolveDownloadCacheDir(downloadCacheDir, baseDir, "hotfix_downloads")
        val safeVer = HotfixTransportHelper.safeFileSlug(target.version, MAX_VERSION_NAME_LEN, "hotfix")
        val tempFileName = "petit-hotfix-$safeVer-${normalizedSha.take(12)}.zip"

        return try {
            when (
                val staged = HotfixTransportHelper.downloadAndInstallUnderIdleGate(
                    downloader = downloader,
                    update = target,
                    cacheDir = cacheDir,
                    tempFileName = tempFileName,
                    onDownloadProgress = onDownloadProgress,
                    runUnderIdleGate = runUnderIdleGate,
                ) { downloadedZip ->
                    val res = withContext(MaaDispatchers.IO) {
                        HotfixOverlayManager.installFromFile(
                            zipFile = downloadedZip,
                            source = HotfixSource.GITHUB,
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
                UpdateCheckFailure.VERSION_INVALID,
                detail = uiTextFromFramework(request.currentVersion),
            )
        val repository = githubApi.parseRepository(request.githubRepository)
            ?: return HotfixCheckResult.Failed(UpdateCheckFailure.MISSING_CONFIGURATION)

        val releases = when (val outcome = githubApi.releases(repository)) {
            is UpdateSourceOutcome.Failed -> return HotfixCheckResult.Failed(
                outcome.reason,
                detail = outcome.detail,
            )

            is UpdateSourceOutcome.Ok -> outcome.value
        }

        val best = githubApi.latestEligible(releases, request.channel) { release ->
            selectGitHubHotfixAsset(release.assets)
        } ?: return HotfixCheckResult.Failed(UpdateCheckFailure.NO_MATCHING_ASSET)

        if (best.version <= currentVersion) {
            return HotfixCheckResult.UpToDate(best.release.tag)
        }

        val (asset, isLiteFallback) = best.payload
        val sha256 = HotfixTransportHelper.resolveGitHubAssetSha256(helper, best.release, asset, LOG_TAG)
        HotfixCheckResult.Available(
            HotfixUpdateCandidate(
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
        HotfixCheckResult.Failed(UpdateCheckFailure.NETWORK)
    }

    companion object {
        private const val LOG_TAG = "HotfixUpdate"
        private const val MAX_VERSION_NAME_LEN = 48

        private val HOTFIX_ASSET_PATTERN = Regex("""^petitmeow-hotfix-.*\.zip$""", RegexOption.IGNORE_CASE)
        private val LITE_ASSET_PATTERN = Regex("""^petitmeow-resource-.*-lite\.zip$""", RegexOption.IGNORE_CASE)
        private val BASELINE_SPECIFIC_PATTERN = Regex("""-(720p|1080p)(-lite)?\.zip$""", RegexOption.IGNORE_CASE)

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
