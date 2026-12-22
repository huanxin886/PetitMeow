package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.ModelHotfixInstalledMeta
import com.aliothmoon.maafw.settings.AppSettingsGateway

/** 热更新检查推导出的有效版本、目标来源与选填 Mirror酱 RID。 */
internal data class EffectiveHotfixTarget(
    val effectiveVersion: String,
    val source: UpdateSource,
    val mirrorchyanRid: String?,
)

/**
 * 统一推导配置热更基线版本与来源：
 * - 版本优先取已安装热更版本，其次项目定义版本，最后回退 App 版本；
 * - RID 非空时走 Mirror酱 源，留空时走 GitHub 源。
 */
internal fun resolveEffectiveHotfixVersionAndSource(
    appSettings: AppSettingsGateway,
    projectVersion: String?,
    installedHotfixVersion: String? = null,
    overrideRid: String? = null,
    fallbackVersion: String = BuildConfig.VERSION_NAME,
): EffectiveHotfixTarget {
    val effectiveVersion = installedHotfixVersion?.trim()?.takeIf(String::isNotEmpty)
        ?: projectVersion?.trim()?.takeIf(String::isNotEmpty)
        ?: fallbackVersion
    val rawRid = overrideRid ?: appSettings.mirrorchyanHotfixRid.value
    val rid = rawRid.trim().takeIf(String::isNotEmpty)
    val source = if (rid != null) UpdateSource.MIRRORCHYAN else UpdateSource.GITHUB
    return EffectiveHotfixTarget(effectiveVersion, source, rid)
}

/** 推导 AI 模型热更检查基线版本与来源（优先已装 Mirror酱 模型最高语义版本，其次项目版本，最后 App 版本）。 */
internal fun resolveEffectiveModelHotfixVersionAndSource(
    appSettings: AppSettingsGateway,
    projectVersion: String?,
    installedMeta: ModelHotfixInstalledMeta? = null,
    overrideRid: String? = null,
    fallbackVersion: String = BuildConfig.VERSION_NAME,
): EffectiveHotfixTarget {
    val projectClean = projectVersion?.trim()?.takeIf(String::isNotEmpty)
    val projectSemver = projectClean?.let(UpdateVersion::parse)
    val latestMirrorInstalled = installedMeta?.installedModels?.values
        ?.filter { it.source == HotfixSource.MIRRORCHYAN.wire }
        ?.mapNotNull { entry -> UpdateVersion.parse(entry.version)?.let { it to entry.version } }
        ?.maxByOrNull { it.first }
    val effectiveVersion = when {
        latestMirrorInstalled != null && (projectSemver == null || latestMirrorInstalled.first >= projectSemver) ->
            latestMirrorInstalled.second
        projectClean != null -> projectClean
        else -> fallbackVersion
    }
    val rawRid = overrideRid ?: appSettings.mirrorchyanModelRid.value
    val rid = rawRid.trim().takeIf(String::isNotEmpty)
    val source = if (rid != null) UpdateSource.MIRRORCHYAN else UpdateSource.GITHUB
    return EffectiveHotfixTarget(effectiveVersion, source, rid)
}
