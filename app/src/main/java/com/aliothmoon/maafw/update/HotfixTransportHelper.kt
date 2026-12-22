package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelPackManifestEntry
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import kotlinx.coroutines.CancellationException
import timber.log.Timber
import java.io.File
import java.util.Locale

/** Mirror酱 下载端点解析结果。 */
internal sealed interface MirrorResolveOutcome {
    data class Ready(val update: ResolvedUpdate) : MirrorResolveOutcome
    data class CheckFailed(val reason: UpdateCheckFailure, val detail: UiText? = null) : MirrorResolveOutcome
    data class DownloadFailed(val failure: UpdateDownloadFailure, val detail: UiText? = null) : MirrorResolveOutcome
}

/** 统一下载并在空闲闸门内落盘的结果。 */
internal sealed interface StagedDownloadOutcome<out T> {
    data class Installed<T>(val value: T) : StagedDownloadOutcome<T>
    data class DownloadFailed(val failure: UpdateDownloadFailure, val detail: UiText? = null) : StagedDownloadOutcome<Nothing>
}

/**
 * 配置热更新（[HotfixUpdateService]）与 AI 模型热更新（[ModelHotfixUpdateService]）共享传输辅助层：
 * - Mirror酱 架构无关（`AndroidAbi.UNIVERSAL`）RID 校验、最新版本探测与 CDK 下载地址解析；
 * - GitHub Release 伴随 `.sha256` 校验文件拉取与 GNU/BSD 严格（fail-closed）解析；
 * - 统一临时下载缓存目录、安全文件名 slug 与「下载 -> 空闲闸门落盘 -> `finally` 清理临时文件」骨架。
 */
internal object HotfixTransportHelper {

    private val SHA256_GNU_LINE = Regex("""^([0-9a-fA-F]{64})(?:\s+\*?(.+))?$""")
    private val SHA256_BSD_LINE = Regex("""^SHA256\s*\((.+)\)\s*=\s*([0-9a-fA-F]{64})$""", RegexOption.IGNORE_CASE)
    private val HOTFIX_RID_PATTERN = Regex("""^[A-Za-z0-9._-]{1,64}$""")
    private val UNSAFE_FILE_CHARS = Regex("""[^A-Za-z0-9._-]""")

    fun isValidHotfixRid(rid: String): Boolean =
        HOTFIX_RID_PATTERN.matches(rid) && rid != "." && rid != ".."

    fun safeFileSlug(
        raw: String,
        maxLen: Int = 36,
        fallback: String = "item",
    ): String = raw.replace(UNSAFE_FILE_CHARS, "_").take(maxLen).ifBlank { fallback }

    fun resolveDownloadCacheDir(
        downloadCacheDir: File?,
        baseDir: File,
        fallbackSubdir: String,
    ): File = downloadCacheDir ?: runCatching { AppPaths.UPDATES_CACHE_DIR }
        .getOrElse { File(baseDir, fallbackSubdir) }

    fun formatFailureUiText(reason: UpdateCheckFailure, detail: UiText?): UiText =
        detail?.let { uiTextOf(R.string.update_fail_with_detail, reason.message, it) }
            ?: reason.message

    /**
     * 通过 Mirror酱 `/api/resources/{rid}/latest` 按 `AndroidAbi.UNIVERSAL` 查询资源版本与元数据。
     * 先在发请求前拦截空白或非法 RID，防止路径注入与无效联网。
     */
    suspend fun queryMirrorChyanLatest(
        mirrorApi: MirrorChyanLatestApi,
        rawRid: String?,
        channel: UpdateChannel,
        currentVersion: String,
        cdk: String?,
        logTag: String,
    ): UpdateSourceOutcome<MirrorChyanLatestApi.Latest> {
        val rid = rawRid?.trim()?.takeIf(String::isNotBlank)
            ?: return UpdateSourceOutcome.Failed(UpdateCheckFailure.MISSING_CONFIGURATION)
        if (!isValidHotfixRid(rid)) {
            Timber.tag(logTag).w("Rejected illegal MirrorChyan RID syntax")
            return UpdateSourceOutcome.Failed(UpdateCheckFailure.INVALID_RESPONSE)
        }
        return try {
            mirrorApi.latest(
                rid = rid,
                channel = channel,
                abi = AndroidAbi.UNIVERSAL,
                currentVersion = currentVersion,
                cdk = cdk,
            )
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(logTag).w(e, "MirrorChyan latest query failed")
            UpdateSourceOutcome.Failed(UpdateCheckFailure.NETWORK)
        }
    }

    /**
     * 解析 Mirror酱 架构无关（`AndroidAbi.UNIVERSAL`）下载地址与 64 位 SHA-256：
     * - 若检查阶段已拿到合法 URL 与 SHA-256 则直接复用；
     * - 否则前置校验 RID 与非空 CDK 后调用 `mirrorApi.latest`，并强制要求返回合法 SHA-256。
     */
    suspend fun resolveMirrorChyanDownload(
        mirrorApi: MirrorChyanLatestApi,
        candidateVersion: String,
        rawRid: String?,
        channel: UpdateChannel,
        currentVersion: String,
        rawCdk: String?,
        existingUrl: String?,
        existingSha256: String?,
        logTag: String,
    ): MirrorResolveOutcome {
        val cleanUrl = existingUrl?.trim()?.takeIf(String::isNotBlank)
        val cleanSha = normalizeSha256Hex(existingSha256)
        if (cleanUrl != null && cleanSha != null) {
            return MirrorResolveOutcome.Ready(
                ResolvedUpdate(
                    source = UpdateSource.MIRRORCHYAN,
                    version = candidateVersion,
                    downloadUrl = cleanUrl,
                    sha256 = cleanSha,
                ),
            )
        }

        val rid = rawRid?.trim()?.takeIf(String::isNotBlank)
            ?: return MirrorResolveOutcome.CheckFailed(UpdateCheckFailure.MISSING_CONFIGURATION)
        if (!isValidHotfixRid(rid)) {
            Timber.tag(logTag).w("Rejected illegal MirrorChyan RID syntax during resolve")
            return MirrorResolveOutcome.CheckFailed(UpdateCheckFailure.INVALID_RESPONSE)
        }
        val cdk = rawCdk?.trim()?.takeIf(String::isNotBlank)
            ?: return MirrorResolveOutcome.CheckFailed(UpdateCheckFailure.CDK_REQUIRED)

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
                is UpdateSourceOutcome.Failed -> MirrorResolveOutcome.CheckFailed(outcome.reason, outcome.detail)
                is UpdateSourceOutcome.Ok -> {
                    val resolvedVer = outcome.value.version.trim()
                    val candidateClean = candidateVersion.trim()
                    val parsedResolved = UpdateVersion.parse(resolvedVer)
                    val parsedCandidate = UpdateVersion.parse(candidateClean)
                    val versionMatches = when {
                        parsedResolved != null && parsedCandidate != null -> parsedResolved == parsedCandidate
                        else -> resolvedVer == candidateClean
                    }
                    if (!versionMatches) {
                        Timber.tag(logTag).w(
                            "MirrorChyan resolve version drift: expected=%s got=%s",
                            candidateClean,
                            resolvedVer,
                        )
                        return MirrorResolveOutcome.CheckFailed(UpdateCheckFailure.NO_MATCHING_ASSET)
                    }
                    val url = outcome.value.url?.trim()?.takeIf(String::isNotBlank)
                        ?: return MirrorResolveOutcome.CheckFailed(UpdateCheckFailure.NO_MATCHING_ASSET)
                    val sha = normalizeSha256Hex(outcome.value.sha256) ?: cleanSha
                        ?: return MirrorResolveOutcome.DownloadFailed(UpdateDownloadFailure.INVALID_DIGEST)
                    MirrorResolveOutcome.Ready(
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
            Timber.tag(logTag).w(e, "MirrorChyan download resolve failed")
            MirrorResolveOutcome.DownloadFailed(UpdateDownloadFailure.NETWORK)
        }
    }

    /** 优先取 GitHub API 返回的 `digest`，缺失时拉取同名 `.sha256` 伴随资产并按 fail-closed 规则解析。 */
    suspend fun resolveGitHubAssetSha256(
        helper: HttpClientHelper,
        release: GitHubReleasesApi.Release,
        asset: GitHubReleasesApi.Asset,
        logTag: String,
    ): String? {
        normalizeSha256Hex(asset.sha256)?.let { return it }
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
                Timber.tag(logTag).w("Companion sha256 fetch failed: HTTP %d (%s)", response.code, companion.name)
                return null
            }
            parseSha256Text(body, asset.name)
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.tag(logTag).w(e, "Failed to fetch companion sha256 asset %s", companion.name)
            null
        }
    }

    /**
     * 解析标准 GNU/BSD `.sha256` 伴随文件文本，返回 64 位小写 hex；无法解析返回 null。
     * 带显式文件名的行若与 [targetAssetName] 不匹配必须 fail-closed 忽略，仅无文件名的纯 64 位 hex 裸摘要行允许作为 fallback。
     */
    fun parseSha256Text(raw: String, targetAssetName: String? = null): String? {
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

    /**
     * 统一下载至临时文件 -> 在空闲闸门下执行安装回调 -> `finally` 兜底删除临时文件。
     * 消除配置热更、单模型直链、单模型组包、分批组包与 Mirror酱 模型整包 5 处重复样板。
     */
    suspend fun <T> downloadAndInstallUnderIdleGate(
        downloader: OkHttpUpdateDownloader,
        update: ResolvedUpdate,
        cacheDir: File,
        tempFileName: String,
        onDownloadProgress: (downloadedBytes: Long, totalBytes: Long) -> Unit = { _, _ -> },
        onBeforeInstall: () -> Unit = {},
        runUnderIdleGate: suspend (suspend () -> T) -> T = { block -> block() },
        installLocked: suspend (downloadedFile: File) -> T,
    ): StagedDownloadOutcome<T> {
        val expectedFile = File(cacheDir, tempFileName)
        var downloadedFile: File? = null
        return try {
            when (
                val dl = downloader.downloadToFile(
                    update = update,
                    targetDir = cacheDir,
                    fileName = tempFileName,
                    onProgress = onDownloadProgress,
                )
            ) {
                is UpdateDownloadResult.Failed -> StagedDownloadOutcome.DownloadFailed(dl.reason, dl.detail)
                is UpdateDownloadResult.Downloaded -> {
                    downloadedFile = dl.update.file
                    onBeforeInstall()
                    val installed = runUnderIdleGate {
                        installLocked(dl.update.file)
                    }
                    StagedDownloadOutcome.Installed(installed)
                }
            }
        } finally {
            downloadedFile?.delete()
            if (expectedFile.exists()) expectedFile.delete()
        }
    }

    /** 将 `Unit` 返回类型的空闲闸门回调桥接为带返回值的泛型闸门。 */
    suspend inline fun <T> runInUnitIdleGate(
        crossinline runUnderIdleGate: suspend (suspend () -> Unit) -> Unit,
        crossinline block: suspend () -> T,
    ): T {
        var result: Any? = null
        var completed = false
        runUnderIdleGate {
            result = block()
            completed = true
        }
        check(completed) { "Idle gate did not execute install block" }
        @Suppress("UNCHECKED_CAST")
        return result as T
    }

    /** 解析单模型直链下载端点（优先清单 `url`，次选 `asset_name` 精确匹配，最后按标准资产名前缀匹配）。 */
    fun resolveDirectModelUrl(
        entry: ModelPackManifestEntry,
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

    /** 为指定模型与分组查找对应的 Release 打包 zip 资产（分组包 > 单模型包 > 全量兜底包）。 */
    fun findPackAssetForModel(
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
}
