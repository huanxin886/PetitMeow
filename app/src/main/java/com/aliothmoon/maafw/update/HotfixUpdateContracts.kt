package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.HotfixInstallResult
import com.aliothmoon.maafw.project.HotfixRejectionCode

/** 在线轻量热更检查请求；仅在用户主动触发或显式开启开关时发起，绝不静默联网。 */
data class HotfixCheckRequest(
    val source: UpdateSource,
    val currentVersion: String,
    val channel: UpdateChannel = UpdateChannel.STABLE,
    val githubRepository: String? = null,
    val mirrorchyanHotfixRid: String? = null,
)

/** 在线轻量热更候选版本与下载摘要信息。 */
data class HotfixUpdateCandidate(
    val source: UpdateSource,
    val version: String,
    val assetName: String,
    val downloadUrl: String?,
    val sha256: String?,
    val releaseNotes: String? = null,
    val releaseNotesUrl: String? = null,
    /** 为 true 表示由 `petitmeow-resource-*-lite.zip` 回退匹配得到，而非专用 `petitmeow-hotfix-*.zip`。 */
    val isLiteFallback: Boolean = false,
    /** 为 true 表示远端未提供合法 64 位 SHA-256 校验值；禁止自动/在线安装。 */
    val digestMissing: Boolean = false,
)

/** 在线轻量热更检查结果。 */
sealed interface HotfixCheckResult {
    data class Available(val candidate: HotfixUpdateCandidate) : HotfixCheckResult

    data class UpToDate(
        val source: UpdateSource,
        val latestVersion: String,
    ) : HotfixCheckResult

    data class Failed(
        val source: UpdateSource,
        val reason: UpdateCheckFailure,
        val detail: UiText? = null,
    ) : HotfixCheckResult
}

/** 在线热更下载、校验与安装闭环结果。 */
sealed interface HotfixInstallOutcome {
    data class Installed(val result: HotfixInstallResult) : HotfixInstallOutcome

    data class DownloadFailed(
        val failure: UpdateDownloadFailure,
        val detail: UiText? = null,
    ) : HotfixInstallOutcome

    data class ValidationFailed(
        val code: HotfixRejectionCode,
        val detail: String,
    ) : HotfixInstallOutcome

    data class Failed(val message: UiText) : HotfixInstallOutcome
}
