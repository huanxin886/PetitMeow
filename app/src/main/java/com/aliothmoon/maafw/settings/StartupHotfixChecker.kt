package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.UpdateSource
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.flow.filterIsInstance
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 启动期轻量资源热更静默自检：
 * - 严格遵守零静默联网红线：仅当用户显式开启 `autoCheckHotfix`（默认 `"false"`）时在启动期检查一次；
 * - 仅将可用候选暴露到状态与轻提示，绝不自动下载、安装或弹出阻塞错误窗。
 */
internal suspend fun checkStartupHotfixIfEnabled(
    hotfixUpdateService: HotfixUpdateService,
    appSettings: AppSettingsGateway,
    projectRepository: ProjectRepository,
    fallbackVersion: String,
    ioDispatcher: CoroutineDispatcher,
    installedHotfixVersionProvider: () -> String? = {
        runCatching { HotfixOverlayManager.readInstalledMeta()?.hotfixVersion }.getOrNull()
    },
    onAvailable: (HotfixUpdateCandidate) -> Unit,
) {
    appSettings.loaded.first { it }
    if (!appSettings.autoCheckHotfix.value) return
    val ready = projectRepository.state.filterIsInstance<ProjectState.Ready>().first()
    val installedVer = withContext(ioDispatcher) { installedHotfixVersionProvider() }
    val defVer: String? = ready.definition.version
    val effectiveVersion = installedVer?.trim()?.takeIf(String::isNotEmpty)
        ?: defVer?.trim()?.takeIf(String::isNotEmpty)
        ?: fallbackVersion
    val rid = appSettings.mirrorchyanHotfixRid.value.trim().takeIf(String::isNotEmpty)
    val source = if (rid != null) UpdateSource.MIRRORCHYAN else UpdateSource.GITHUB
    val result = hotfixUpdateService.checkForHotfix(
        HotfixCheckRequest(
            source = source,
            currentVersion = effectiveVersion,
            channel = appSettings.updateChannel.value,
            githubRepository = ready.definition.metadata.githubRepository,
            mirrorchyanHotfixRid = rid,
        ),
    )
    when (result) {
        is HotfixCheckResult.Available -> onAvailable(result.candidate)
        is HotfixCheckResult.UpToDate, is HotfixCheckResult.Failed -> {
            Timber.tag("HotfixCheck").d("startup hotfix check ended silently: %s", result)
        }
    }
}
