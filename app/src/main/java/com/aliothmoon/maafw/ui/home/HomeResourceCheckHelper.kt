package com.aliothmoon.maafw.ui.home

import android.content.Context
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.ui.settings.formatHotfixCheckFailure
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.ModelUpdateCheckResult
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.resolveEffectiveHotfixVersion
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.withContext

internal sealed interface BuiltinResourceCheckOutcome {
    data class UpdatesAvailable(val count: Int) : BuiltinResourceCheckOutcome
    data object UpToDate : BuiltinResourceCheckOutcome
    data class Failed(val reason: UiText, val detail: UiText?) : BuiltinResourceCheckOutcome
}

/**
 * 首页「内置资源 → 检查更新」聚合探测：固定通过 GitHub Releases 并发检查配置热更与 AI 模型清单。
 * 仅在至少一路成功且均无可用更新时报告最新，避免离线或限流失败时误报「已是最新版本」。
 */
internal suspend fun checkHomeBuiltinResourceUpdates(
    hotfixUpdateService: HotfixUpdateService,
    modelUpdateService: ModelHotfixUpdateService,
    projectVersion: String?,
    githubRepository: String?,
    channel: UpdateChannel,
): BuiltinResourceCheckOutcome = coroutineScope {
    val installedHotfixVersion = withContext(Dispatchers.IO) {
        runCatching { HotfixOverlayManager.readInstalledMeta()?.hotfixVersion }.getOrNull()
    }
    val effectiveHotfixVersion = resolveEffectiveHotfixVersion(
        projectVersion = projectVersion,
        installedHotfixVersion = installedHotfixVersion,
    )

    val hotfixDeferred = async {
        hotfixUpdateService.checkForHotfix(
            HotfixCheckRequest(
                currentVersion = effectiveHotfixVersion,
                channel = channel,
                githubRepository = githubRepository,
            ),
        )
    }
    val modelsDeferred = async {
        modelUpdateService.checkModelUpdates(
            githubRepository = githubRepository,
            channel = channel,
        )
    }

    val hotfixResult = hotfixDeferred.await()
    val modelResult = modelsDeferred.await()

    val hotfixCount = if (hotfixResult is HotfixCheckResult.Available) 1 else 0
    val modelCount = when (modelResult) {
        is ModelUpdateCheckResult.Ready ->
            modelResult.report.items.count { it.status == ModelUpdateStatus.UPDATE_AVAILABLE }

        is ModelUpdateCheckResult.Failed -> 0
    }
    val totalUpdates = hotfixCount + modelCount
    if (totalUpdates > 0) {
        return@coroutineScope BuiltinResourceCheckOutcome.UpdatesAvailable(totalUpdates)
    }

    if (hotfixResult !is HotfixCheckResult.Failed || modelResult is ModelUpdateCheckResult.Ready) {
        return@coroutineScope BuiltinResourceCheckOutcome.UpToDate
    }

    BuiltinResourceCheckOutcome.Failed(
        reason = hotfixResult.reason.message,
        detail = hotfixResult.detail,
    )
}

internal fun formatBuiltinResourceCheckFailure(
    context: Context,
    failure: BuiltinResourceCheckOutcome.Failed,
): String = formatHotfixCheckFailure(context, failure.reason, failure.detail)
