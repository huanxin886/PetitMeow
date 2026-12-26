package com.aliothmoon.maafw.constant

import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

/**
 * 后台虚拟屏状态快照；走 JSON 过 binder 而非 Parcelable，
 * 避免 App 升级后旧特权进程仍存活时解包错位
 */
@Serializable
data class VirtualDisplayStatus(
    val displayId: Int = DefaultDisplayConfig.DISPLAY_NONE,
    val usingVdm: Boolean = false,
    val flagTier: Int = -1,
    val displayGroupId: Int = -1,
    val hasOwnFocus: Boolean = false,
    val effTrusted: Boolean? = null,
) {
    /** 当前活跃后台虚拟屏是否处于无独立焦点/降档兼容态（!effTrusted || displayGroupId == 0）。 */
    val isUntrustedOrSharedGroup: Boolean
        get() = isUntrustedOrSharedGroup(displayId, effTrusted, displayGroupId)

    fun toWireJson(): String = wireJson.encodeToString(serializer(), this)

    companion object {
        private val wireJson = Json {
            ignoreUnknownKeys = true
            encodeDefaults = true
        }

        /**
         * 统一判定活跃虚拟屏是否为非受信任或落入主屏显示组 0 的降档兼容屏。
         * 未建屏（displayId <= 0）与高版本可信独立显示组（effTrusted == true && displayGroupId > 0）均返回 false。
         */
        fun isUntrustedOrSharedGroup(
            displayId: Int,
            effTrusted: Boolean?,
            displayGroupId: Int,
        ): Boolean = displayId > 0 && (effTrusted == false || displayGroupId == 0)

        fun fromWireJson(raw: String?): VirtualDisplayStatus? {
            if (raw.isNullOrBlank()) return null
            return runCatching { wireJson.decodeFromString(serializer(), raw) }.getOrNull()
        }
    }
}
