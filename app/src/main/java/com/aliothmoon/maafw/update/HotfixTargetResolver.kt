package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.BuildConfig

/**
 * 统一推导配置热更基线版本（固定使用 GitHub Releases 源）：
 * 优先取已安装热更版本，其次项目定义版本，最后回退 App 版本。
 */
internal fun resolveEffectiveHotfixVersion(
    projectVersion: String?,
    installedHotfixVersion: String? = null,
    fallbackVersion: String = BuildConfig.VERSION_NAME,
): String = installedHotfixVersion?.trim()?.takeIf(String::isNotEmpty)
    ?: projectVersion?.trim()?.takeIf(String::isNotEmpty)
    ?: fallbackVersion
