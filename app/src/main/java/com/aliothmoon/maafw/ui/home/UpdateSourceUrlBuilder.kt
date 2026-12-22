package com.aliothmoon.maafw.ui.home

import com.aliothmoon.maafw.update.UpdateChannel
import java.util.Locale

internal const val DEFAULT_MIRRORCHYAN_RID = "PetitMeow"
internal const val DEFAULT_GITHUB_REPOSITORY = "huanxin886/PetitMeow"

/**
 * 拼装 Mirror酱 项目详情页链接：按更新通道与安装包 ABI 自动附带 `arch` 参数。
 *
 * 架构解析顺序与更新下载器保持一致：优先采用构建期注入的 [packageAbi]（`BuildConfig.MAFW_PACKAGE_ABI`），
 * 仅在其为空白时回退至设备首个可用 ABI（[supportedAbis]）；声明为 `universal` / `all` 或无法识别时省略 `arch`，
 * 避免引导通用包用户下错单架构包。
 */
internal fun buildMirrorChyanProjectUrl(
    channel: UpdateChannel,
    packageAbi: String,
    supportedAbis: Array<String>,
    rid: String = DEFAULT_MIRRORCHYAN_RID,
): String {
    val effectiveRid = rid.trim().ifEmpty { DEFAULT_MIRRORCHYAN_RID }
    val channelParam = when (channel) {
        UpdateChannel.BETA -> "beta"
        UpdateChannel.STABLE -> "stable"
    }
    val archParam = resolveMirrorChyanArchParam(
        packageAbi = packageAbi,
        supportedAbis = supportedAbis,
    )
    return "https://mirrorchyan.com/zh/projects?rid=$effectiveRid&channel=$channelParam&os=android$archParam"
}

/**
 * 拼装 GitHub Releases 链接：正式通道直达 `releases/latest`，公测通道直达全部 `releases` 列表。
 */
internal fun buildGitHubReleasesUrl(
    channel: UpdateChannel,
    repository: String = DEFAULT_GITHUB_REPOSITORY,
): String {
    val effectiveRepo = repository.trim().trim('/').ifEmpty { DEFAULT_GITHUB_REPOSITORY }
    return when (channel) {
        UpdateChannel.STABLE -> "https://github.com/$effectiveRepo/releases/latest"
        UpdateChannel.BETA -> "https://github.com/$effectiveRepo/releases"
    }
}

private fun resolveMirrorChyanArchParam(
    packageAbi: String,
    supportedAbis: Array<String>,
): String {
    val rawAbi = packageAbi.trim().ifEmpty {
        supportedAbis.firstOrNull { it.isNotBlank() }?.trim().orEmpty()
    }
    return when (rawAbi.lowercase(Locale.ROOT)) {
        "arm64-v8a" -> "&arch=arm64"
        "x86_64" -> "&arch=amd64"
        "armeabi-v7a" -> "&arch=arm"
        "universal", "all", "" -> ""
        else -> ""
    }
}
