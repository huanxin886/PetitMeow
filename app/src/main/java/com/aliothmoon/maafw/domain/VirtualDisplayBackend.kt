package com.aliothmoon.maafw.domain

import com.aliothmoon.maafw.constant.VirtualDisplayBackendMode
import java.util.Locale

/**
 * 后台模式虚拟屏建屏方式：
 * - [AUTO]：默认推荐；优先尝试 Legacy（DisplayManager），Android 14+ 失败时自动回退 VDM 独立显示组；
 * - [LEGACY]：固定走 Legacy（DisplayManager），不自动切换 VDM；
 * - [VDM]：严格走 Android 14+ VirtualDevice 独立显示组，失败不回退 Legacy。
 */
enum class VirtualDisplayBackend(val aidlMode: Int) {
    AUTO(VirtualDisplayBackendMode.AUTO),
    LEGACY(VirtualDisplayBackendMode.LEGACY),
    VDM(VirtualDisplayBackendMode.VDM),
    ;

    companion object {
        fun resolve(raw: String): VirtualDisplayBackend =
            runCatching { valueOf(raw.trim().uppercase(Locale.ROOT)) }.getOrDefault(AUTO)
    }
}
