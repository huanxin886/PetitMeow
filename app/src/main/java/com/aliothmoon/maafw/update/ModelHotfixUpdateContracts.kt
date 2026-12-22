package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.InstalledHotfixModelEntry
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelHotfixRejectionCode

/** 单个模型与远端清单的对比状态。 */
enum class ModelUpdateStatus {
    UP_TO_DATE,
    UPDATE_AVAILABLE,
    INCOMPATIBLE_ABI,
}

/** 当前设备上生效模型文件的来源位置。 */
enum class ModelLocalSource {
    MODEL_HOTFIX,
    BUNDLED,
    MISSING,
}

/** 分批更新逐项进度阶段。 */
enum class ModelBatchPhase {
    DOWNLOADING,
    VERIFYING,
    INSTALLING,
    DONE,
    FAILED,
}

/** 单条远端模型更新条目（融合本机生效 SHA-256 与可下载端点）。 */
data class RemoteModelUpdateItem(
    val id: String,
    val role: String,
    val group: ModelHotfixGroup,
    val relativePath: String,
    val precision: String,
    val version: String,
    val sizeBytes: Long,
    val remoteSha256: String,
    val localSha256: String?,
    val localSource: ModelLocalSource,
    val minAgentAbiRev: Long,
    val status: ModelUpdateStatus,
    val directDownloadUrl: String? = null,
    val groupPackAssetName: String? = null,
    val groupPackDownloadUrl: String? = null,
    val groupPackSha256: String? = null,
) {
    val isDownloadable: Boolean
        get() = status == ModelUpdateStatus.UPDATE_AVAILABLE &&
            (directDownloadUrl != null || (groupPackDownloadUrl != null && groupPackSha256 != null))
}

/** 远端模型清单检查汇总报告（含按 4 组归类视图）。 */
data class ModelUpdateCheckReport(
    val releaseVersion: String,
    val manifestAssetName: String,
    val items: List<RemoteModelUpdateItem>,
    val itemsByGroup: Map<ModelHotfixGroup, List<RemoteModelUpdateItem>>,
)

/** 检查模型更新结果。 */
sealed interface ModelUpdateCheckResult {
    data class Ready(val report: ModelUpdateCheckReport) : ModelUpdateCheckResult

    data class Failed(
        val reason: UpdateCheckFailure,
        val detail: UiText? = null,
    ) : ModelUpdateCheckResult
}

/** 单模型在线更新结果。 */
sealed interface SingleModelUpdateOutcome {
    data class Installed(val entry: InstalledHotfixModelEntry) : SingleModelUpdateOutcome

    data class DownloadFailed(
        val failure: UpdateDownloadFailure,
        val detail: UiText? = null,
    ) : SingleModelUpdateOutcome

    data class ValidationFailed(
        val code: ModelHotfixRejectionCode,
        val detail: String,
    ) : SingleModelUpdateOutcome

    data class Failed(val message: UiText) : SingleModelUpdateOutcome
}

/** 分批更新进度回调载荷。 */
data class ModelBatchProgress(
    val done: Int,
    val total: Int,
    val modelId: String,
    val phase: ModelBatchPhase,
)
