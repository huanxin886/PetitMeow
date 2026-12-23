package com.aliothmoon.maafw.telemetry

import android.content.Context
import android.content.pm.PackageManager
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.runner.ResolutionPreset

/**
 * 每轮开跑时刷新的运行环境标签（不含个人隐私或本地路径）。
 *
 * `resolution` 采集口径：
 * - 后台虚拟屏模式（[RunMode.BACKGROUND]）：上报预设 ID（如 `1280x720@240`）；
 * - 前台主屏模式（[RunMode.FOREGROUND]）：不采集真实物理屏分辨率（防设备指纹泄露），
 *   也不把后台虚拟屏预设误标为前台分辨率。
 */
internal object TelemetryRunTags {

    fun resolveResolutionTag(runMode: RunMode, preset: ResolutionPreset): String? =
        if (runMode == RunMode.BACKGROUND) preset.id else null

    fun collect(
        context: Context,
        runMode: RunMode,
        preset: ResolutionPreset,
        targetPackage: String?,
    ): Map<String, String> = buildMap {
        put("run_mode", runMode.name.lowercase())
        resolveResolutionTag(runMode, preset)?.let { put("resolution", it) }
        targetPackage?.let { put("target.version", targetVersion(context, it)) }
    }

    private fun targetVersion(context: Context, packageName: String): String = try {
        context.packageManager.getPackageInfo(packageName, 0).versionName ?: UNKNOWN
    } catch (_: PackageManager.NameNotFoundException) {
        "not_installed"
    }

    private const val UNKNOWN = "unknown"
}
