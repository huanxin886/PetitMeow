package com.aliothmoon.maafw.domain

import com.aliothmoon.maafw.constant.DisplayMode

enum class RunMode(val displayMode: Int) {
    FOREGROUND(DisplayMode.PRIMARY),
    BACKGROUND(DisplayMode.BACKGROUND),
    ;

    companion object {
        fun resolve(raw: String, foregroundAllowed: Boolean): RunMode =
            if (foregroundAllowed) runCatching { valueOf(raw) }.getOrDefault(BACKGROUND) else BACKGROUND
    }
}

/**
 * 有效运行模式单一真源：
 * - [RemoteBackend.ACCESSIBILITY] 无法创建系统虚拟屏，恒折算为 [RunMode.FOREGROUND]；
 * - Root / Shizuku 在 [foregroundAllowed] 为 true 时遵循用户请求的 [requested]，
 *   禁用前台的配方则一律折回 [RunMode.BACKGROUND]。
 */
object EffectiveRunModeResolver {
    fun resolve(
        requested: RunMode,
        backend: RemoteBackend,
        foregroundAllowed: Boolean = true,
    ): RunMode = when {
        backend == RemoteBackend.ACCESSIBILITY -> RunMode.FOREGROUND
        !foregroundAllowed -> RunMode.BACKGROUND
        else -> requested
    }
}
