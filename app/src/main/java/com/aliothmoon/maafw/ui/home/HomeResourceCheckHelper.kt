package com.aliothmoon.maafw.ui.home

import android.content.Context
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.ModelHotfixManager
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.ui.settings.formatHotfixCheckFailure
import com.aliothmoon.maafw.update.resolveEffectiveHotfixVersionAndSource
import com.aliothmoon.maafw.update.resolveEffectiveModelHotfixVersionAndSource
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
    val (installedHotfixVersion, installedModelMeta) = withContext(Dispatchers.IO) {
        val hotfixVer = runCatching { HotfixOverlayManager.readInstalledMeta()?.hotfixVersion }.getOrNull()
        val modelMeta = runCatching { ModelHotfixManager.readInstalledMeta() }.getOrNull()
        hotfixVer to modelMeta
    }
    val hotfixTarget = resolveEffectiveHotfixVersionAndSource(
        appSettings = appSettings,
        projectVersion = projectVersion,
        installedHotfixVersion = installedHotfixVersion,
    )
    val modelTarget = resolveEffectiveModelHotfixVersionAndSource(
        appSettings = appSettings,
        projectVersion = projectVersion,
        installedMeta = installedModelMeta,
    )

    val hotfixDeferred = async {
        hotfixUpdateService.checkForHotfix(
            HotfixCheckRequest(
                source = hotfixTarget.source,
                currentVersion = hotfixTarget.effectiveVersion,
                channel = channel,
                githubRepository = githubRepository,
                mirrorchyanHotfixRid = hotfixTarget.mirrorchyanRid,
            ),
        )
    }
    val modelsDeferred = async {
        modelUpdateService.checkModelUpdates(
            githubRepository = githubRepository,
            channel = channel,
            source = modelTarget.source,
            mirrorchyanModelRid = modelTarget.mirrorchyanRid,
            currentVersion = modelTarget.effectiveVersion,
        )
    }

    val hotfixResult = hotfixDeferred.await()
    val modelResult = modelsDeferred.await()

    val hotfixCount = if (hotfixResult is HotfixCheckResult.Available) 1 else 0
    val modelCount = when (modelResult) {
        is ModelUpdateCheckResult.Ready -> {
            val itemUpdates = modelResult.report.items.count { it.status == ModelUpdateStatus.UPDATE_AVAILABLE }
            val bundleUpdate = if (modelResult.report.mirrorBundle?.isUpdateAvailable == true) 1 else 0
            itemUpdates + bundleUpdate
        }

        is ModelUpdateCheckResult.Failed -> 0
    }
    val totalUpdates = hotfixCount + modelCount
    if (totalUpdates > 0) {
        return@coroutineScope BuiltinResourceCheckOutcome.UpdatesAvailable(totalUpdates)
    }

    // 当用户显式配置了 Mirror酱 模型 RID 却检查失败时，不以配置热更成功掩盖该模型源错误
    if (modelTarget.source == UpdateSource.MIRRORCHYAN && modelResult is ModelUpdateCheckResult.Failed) {
        return@coroutineScope BuiltinResourceCheckOutcome.Failed(
            reason = modelResult.reason.message,
            detail = modelResult.detail,
        )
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
