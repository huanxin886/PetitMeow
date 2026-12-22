package com.aliothmoon.maafw.ui.home

import android.content.Context
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.ModelUpdateCheckResult
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateSource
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
 * 首页「内置资源 → 检查更新」聚合探测：并发检查配置热更与 AI 模型清单。
 * 仅在至少一路成功且均无可用更新时报告最新，避免离线或限流失败时误报「已是最新版本」。
 */
internal suspend fun checkHomeBuiltinResourceUpdates(
    hotfixUpdateService: HotfixUpdateService,
    modelUpdateService: ModelHotfixUpdateService,
    appSettings: AppSettingsGateway,
    projectVersion: String?,
    githubRepository: String?,
    channel: UpdateChannel,
): BuiltinResourceCheckOutcome = coroutineScope {
    val installedHotfixVersion = withContext(Dispatchers.IO) {
        runCatching { HotfixOverlayManager.readInstalledMeta()?.hotfixVersion }.getOrNull()
    }
    val effectiveVersion = installedHotfixVersion?.trim()?.takeIf { it.isNotEmpty() }
        ?: projectVersion?.trim()?.takeIf { it.isNotEmpty() }
        ?: BuildConfig.VERSION_NAME
    val hotfixRid = appSettings.mirrorchyanHotfixRid.value.trim().ifEmpty { null }
    val hotfixSource = if (hotfixRid != null) UpdateSource.MIRRORCHYAN else UpdateSource.GITHUB

    val hotfixDeferred = async {
        hotfixUpdateService.checkForHotfix(
            HotfixCheckRequest(
                source = hotfixSource,
                currentVersion = effectiveVersion,
                channel = channel,
                githubRepository = githubRepository,
                mirrorchyanHotfixRid = hotfixRid,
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
        is ModelUpdateCheckResult.Ready -> modelResult.report.items.count {
            it.status == ModelUpdateStatus.UPDATE_AVAILABLE
        }
        is ModelUpdateCheckResult.Failed -> 0
    }
    val totalUpdates = hotfixCount + modelCount
    if (totalUpdates > 0) {
        return@coroutineScope BuiltinResourceCheckOutcome.UpdatesAvailable(totalUpdates)
    }

    val hotfixSucceeded = hotfixResult !is HotfixCheckResult.Failed
    val modelSucceeded = modelResult is ModelUpdateCheckResult.Ready
    if (hotfixSucceeded || modelSucceeded) {
        return@coroutineScope BuiltinResourceCheckOutcome.UpToDate
    }

    val hotfixFailed = hotfixResult as HotfixCheckResult.Failed
    BuiltinResourceCheckOutcome.Failed(
        reason = hotfixFailed.reason.message,
        detail = hotfixFailed.detail,
    )
}

internal fun formatBuiltinResourceCheckFailure(
    context: Context,
    failure: BuiltinResourceCheckOutcome.Failed,
): String {
    val detailText = failure.detail?.resolve(context)
    return if (!detailText.isNullOrBlank()) {
        context.getString(
            R.string.update_fail_with_detail,
            failure.reason.resolve(context),
            detailText,
        )
    } else {
        failure.reason.resolve(context)
    }
}
