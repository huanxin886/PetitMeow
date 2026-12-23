package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelPackManifestEntry
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.readBody
import io.github.huanxin886.petitmeow.core.crypto.normalizeSha256Hex
import kotlinx.coroutines.CancellationException
import timber.log.Timber
import java.io.File
import java.util.Locale

/** 统一下载并在空闲闸门内落盘的结果。 */
internal sealed interface StagedDownloadOutcome<out T> {
    data class Installed<T>(val value: T) : StagedDownloadOutcome<T>
    data class DownloadFailed(val failure: UpdateDownloadFailure, val detail: UiText? = null) : StagedDownloadOutcome<Nothing>
}

/**
 * 配置热更新（[HotfixUpdateService]）与 AI 模型热更新（[ModelHotfixUpdateService]）共享传输辅助层：
 * - GitHub Release 伴随 `.sha256` 校验文件拉取与 GNU/BSD 严格（fail-closed）解析；
 * - 统一临时下载缓存目录、安全文件名 slug 与「下载 -> 空闲闸门落盘 -> `finally` 清理临时文件」骨架。
 */
internal object HotfixTransportHelper {

    private val SHA256_GNU_LINE = Regex("""^([0-9a-fA-F]{64})(?:\s+\*?(.+))?$""")
    private val SHA256_BSD_LINE = Regex("""^SHA256\s*\((.+)\)\s*=\s*([0-9a-fA-F]{64})$""", RegexOption.IGNORE_CASE)
    private val UNSAFE_FILE_CHARS = Regex("""[^A-Za-z0-9._-]""")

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
     * 消除配置热更、单模型直链、单模型组包与分批组包 4 处重复样板。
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
