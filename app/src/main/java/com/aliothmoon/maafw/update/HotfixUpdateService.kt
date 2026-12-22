package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.project.HotfixInstallPolicy
import com.aliothmoon.maafw.project.HotfixInstallResult
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.HotfixValidationException
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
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

        val normalizedSha = HotfixOverlayManager.normalizeSha256(target.sha256)
            ?: return HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)

        val cacheDir = downloadCacheDir ?: runCatching { AppPaths.UPDATES_CACHE_DIR }
            .getOrElse { File(baseDir, "hotfix_downloads") }
        val safeVer = target.version.replace(UNSAFE_FILE_CHARS, "_").take(MAX_VERSION_NAME_LEN).ifBlank { "hotfix" }
        val tempFileName = "petit-hotfix-$safeVer-${normalizedSha.take(12)}.zip"
        val expectedFile = File(cacheDir, tempFileName)

        var downloadedFile: File? = null
        return try {
            when (
                val dl = downloader.downloadToFile(
                    update = target.copy(sha256 = normalizedSha),
                    targetDir = cacheDir,
                    fileName = tempFileName,
                    onProgress = onDownloadProgress,
                )
            ) {
                is UpdateDownloadResult.Failed -> HotfixInstallOutcome.DownloadFailed(dl.reason, dl.detail)
                is UpdateDownloadResult.Downloaded -> {
                    downloadedFile = dl.update.file
                    val hotfixSource = when (candidate.source) {
                        UpdateSource.GITHUB -> HotfixSource.GITHUB
                        UpdateSource.MIRRORCHYAN -> HotfixSource.MIRRORCHYAN
                    }
                    val installed = runUnderIdleGate {
                        val res = withContext(MaaDispatchers.IO) {
                            HotfixOverlayManager.installFromFile(
                                zipFile = dl.update.file,
                                source = hotfixSource,
                                expectedArchiveSha256 = normalizedSha,
                                baseDir = baseDir,
                                baseBundledManifestSha256 = baseBundledManifestSha256,
                                policy = policy.copy(requireArchiveSha256 = true),
                            )
                        }
                        onInstalledRefresh()
                        res
                    }
                    HotfixInstallOutcome.Installed(installed)
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: HotfixValidationException) {
            Timber.tag(LOG_TAG).w(e, "Hotfix validation rejected (%s)", e.code)
            HotfixInstallOutcome.ValidationFailed(e.code, e.message ?: e.code.name)
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Hotfix install failed")
            HotfixInstallOutcome.Failed(uiTextFromFramework(e.message ?: e.javaClass.simpleName))
        } finally {
            downloadedFile?.delete()
            if (expectedFile.exists()) expectedFile.delete()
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

        val best = releases
            .mapNotNull { release ->
                val ver = UpdateVersion.parse(release.tag) ?: return@mapNotNull null
                if (!ver.allowedFor(request.channel)) return@mapNotNull null
                if (request.channel == UpdateChannel.STABLE && release.prerelease) return@mapNotNull null
                val picked = selectGitHubHotfixAsset(release.assets) ?: return@mapNotNull null
                SelectedGitHubRelease(release, ver, picked.first, picked.second)
            }
            .maxByOrNull { it.version }
            ?: return HotfixCheckResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NO_MATCHING_ASSET)

        if (best.version <= currentVersion) {
            return HotfixCheckResult.UpToDate(UpdateSource.GITHUB, best.release.tag)
        }

        val sha256 = resolveGitHubAssetSha256(best.release, best.asset)
        HotfixCheckResult.Available(
            HotfixUpdateCandidate(
                source = UpdateSource.GITHUB,
                version = best.release.tag,
                assetName = best.asset.name,
                downloadUrl = best.asset.downloadUrl,
                sha256 = sha256,
                releaseNotes = best.release.body,
                releaseNotesUrl = best.release.htmlUrl ?: githubApi.releasesPageUrl(repository),
                isLiteFallback = best.isLiteFallback,
                digestMissing = sha256 == null,
            ),
        )
    } catch (e: CancellationException) {
        throw e
    } catch (e: Exception) {
        Timber.tag(LOG_TAG).w(e, "GitHub hotfix check failed")
        HotfixCheckResult.Failed(UpdateSource.GITHUB, UpdateCheckFailure.NETWORK)
    }

    private suspend fun checkMirrorChyan(request: HotfixCheckRequest): HotfixCheckResult = try {
        val rid = request.mirrorchyanHotfixRid?.trim()?.takeIf(String::isNotBlank)
            ?: return HotfixCheckResult.Failed(UpdateSource.MIRRORCHYAN, UpdateCheckFailure.MISSING_CONFIGURATION)
        if (!isValidHotfixRid(rid)) {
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
            val outcome = mirrorApi.latest(
                rid = rid,
                channel = request.channel,
                abi = AndroidAbi.UNIVERSAL,
                currentVersion = request.currentVersion,
                cdk = null,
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

        val sha256 = HotfixOverlayManager.normalizeSha256(latest.sha256)
        HotfixCheckResult.Available(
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
    } catch (e: CancellationException) {
        throw e
    } catch (e: Exception) {
        Timber.tag(LOG_TAG).w(e, "MirrorChyan hotfix check failed")
        HotfixCheckResult.Failed(UpdateSource.MIRRORCHYAN, UpdateCheckFailure.NETWORK)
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
            val sha = HotfixOverlayManager.normalizeSha256(candidate.sha256)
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

        // Mirror酱：若检查阶段未含下载地址，使用 CDK 按 UNIVERSAL 架构解析下载地址与 SHA-256
        val existingUrl = candidate.downloadUrl?.takeIf(String::isNotBlank)
        val existingSha = HotfixOverlayManager.normalizeSha256(candidate.sha256)
        if (existingUrl != null && existingSha != null) {
            return ResolvedTarget.Ready(
                ResolvedUpdate(
                    source = UpdateSource.MIRRORCHYAN,
                    version = candidate.version,
                    downloadUrl = existingUrl,
                    sha256 = existingSha,
                ),
            )
        }

        val rid = mirrorchyanHotfixRid?.trim()?.takeIf(String::isNotBlank)
            ?: return ResolvedTarget.Failed(HotfixInstallOutcome.Failed(UpdateCheckFailure.MISSING_CONFIGURATION.message))
        if (!isValidHotfixRid(rid)) {
            Timber.tag(LOG_TAG).w("Rejected illegal mirrorchyanHotfixRid syntax during resolve")
            return ResolvedTarget.Failed(HotfixInstallOutcome.Failed(UpdateCheckFailure.INVALID_RESPONSE.message))
        }
        val cdk = mirrorchyanCdk?.trim()?.takeIf(String::isNotBlank)
            ?: return ResolvedTarget.Failed(HotfixInstallOutcome.Failed(UpdateCheckFailure.CDK_REQUIRED.message))

        return try {
            when (
                val outcome = mirrorApi.latest(
                    rid = rid,
                    channel = channel,
                    abi = AndroidAbi.UNIVERSAL,
                    currentVersion = currentVersion,
                    cdk = cdk,
                )
            ) {
                is UpdateSourceOutcome.Failed -> ResolvedTarget.Failed(
                    HotfixInstallOutcome.Failed(
                        outcome.detail?.let { uiTextOf(R.string.update_fail_with_detail, outcome.reason.message, it) }
                            ?: outcome.reason.message,
                    ),
                )

                is UpdateSourceOutcome.Ok -> {
                    val url = outcome.value.url?.takeIf(String::isNotBlank)
                        ?: return ResolvedTarget.Failed(
                            HotfixInstallOutcome.Failed(UpdateCheckFailure.NO_MATCHING_ASSET.message),
                        )
                    val sha = HotfixOverlayManager.normalizeSha256(outcome.value.sha256) ?: existingSha
                        ?: return ResolvedTarget.Failed(
                            HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST),
                        )
                    ResolvedTarget.Ready(
                        ResolvedUpdate(
                            source = UpdateSource.MIRRORCHYAN,
                            version = outcome.value.version,
                            downloadUrl = url,
                            sha256 = sha,
                        ),
                    )
                }
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "MirrorChyan hotfix resolve failed")
            ResolvedTarget.Failed(HotfixInstallOutcome.DownloadFailed(UpdateDownloadFailure.NETWORK))
        }
    }

    private suspend fun resolveGitHubAssetSha256(
        release: GitHubReleasesApi.Release,
        asset: GitHubReleasesApi.Asset,
    ): String? {
        HotfixOverlayManager.normalizeSha256(asset.sha256)?.let { return it }

        val companionName = "${asset.name}.sha256"
        val companion = release.assets.firstOrNull { it.name.equals(companionName, ignoreCase = true) }
            ?: return null
        return try {
            val response = helper.get(
                url = companion.downloadUrl,
                headers = mapOf("User-Agent" to MiscConstants.BROWSER_UA),
            )
            val body = response.readBody()
            if (response.code !in 200..299) {
                Timber.tag(LOG_TAG).w("Companion sha256 fetch failed: HTTP %d (%s)", response.code, companion.name)
                return null
            }
            parseSha256Text(body, asset.name)
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(LOG_TAG).w(e, "Failed to fetch companion sha256 asset %s", companion.name)
            null
        }
    }

    private data class SelectedGitHubRelease(
        val release: GitHubReleasesApi.Release,
        val version: io.github.z4kn4fein.semver.Version,
        val asset: GitHubReleasesApi.Asset,
        val isLiteFallback: Boolean,
    )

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
        private val SHA256_GNU_LINE = Regex("""^([0-9a-fA-F]{64})(?:\s+\*?(.+))?$""")
        private val SHA256_BSD_LINE = Regex("""^SHA256\s*\((.+)\)\s*=\s*([0-9a-fA-F]{64})$""", RegexOption.IGNORE_CASE)
        private val HOTFIX_RID_PATTERN = Regex("""^[A-Za-z0-9._-]{1,64}$""")
        private val UNSAFE_FILE_CHARS = Regex("""[^A-Za-z0-9._-]""")

        internal fun isValidHotfixRid(rid: String): Boolean =
            HOTFIX_RID_PATTERN.matches(rid) && rid != "." && rid != ".."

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

        /**
         * 解析标准 GNU/BSD `.sha256` 伴随文件文本，返回 64 位小写 hex；无法解析返回 null。
         * 带显式文件名的行若与 [targetAssetName] 不匹配必须 fail-closed 忽略，仅无文件名的纯 64 位 hex 裸摘要行允许作为 fallback。
         */
        internal fun parseSha256Text(raw: String, targetAssetName: String? = null): String? {
            var bareFallback: String? = null
            for (rawLine in raw.lineSequence()) {
                val line = rawLine.trim()
                if (line.isEmpty() || line.startsWith("#")) continue
                val gnu = SHA256_GNU_LINE.matchEntire(line)
                if (gnu != null) {
                    val hex = gnu.groupValues[1].lowercase(Locale.US)
                    val rawName = gnu.groupValues[2].trim()
                    if (rawName.isEmpty()) {
                        if (bareFallback == null) bareFallback = hex
                    } else if (targetAssetName != null) {
                        val fileName = rawName.substringAfterLast('/').substringAfterLast('\\')
                        if (fileName.equals(targetAssetName, ignoreCase = true)) {
                            return hex
                        }
                    }
                    continue
                }
                val bsd = SHA256_BSD_LINE.matchEntire(line)
                if (bsd != null && targetAssetName != null) {
                    val fileName = bsd.groupValues[1].trim().substringAfterLast('/').substringAfterLast('\\')
                    val hex = bsd.groupValues[2].lowercase(Locale.US)
                    if (fileName.equals(targetAssetName, ignoreCase = true)) {
                        return hex
                    }
                }
            }
            return bareFallback
        }
    }
}
