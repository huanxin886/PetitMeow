package com.aliothmoon.maafw.update

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import timber.log.Timber
import java.util.Locale

/** 启动检测到更新后的自动下载策略 */
enum class AutoDownloadPolicy(@param:StringRes val labelRes: Int) {
    OFF(R.string.settings_auto_download_off),
    WIFI_ONLY(R.string.settings_auto_download_wifi_only),
    ALWAYS(R.string.settings_auto_download_always);

    fun allowsAutoDownload(isWifi: () -> Boolean): Boolean = when (this) {
        OFF -> false
        WIFI_ONLY -> isWifi()
        ALWAYS -> true
    }

    companion object {
        /** 兼容旧版布尔值（true/false）与枚举名 */
        fun fromStored(raw: String): AutoDownloadPolicy = when (raw.trim().uppercase(Locale.ROOT)) {
            "WIFI_ONLY" -> WIFI_ONLY
            "ALWAYS", "TRUE" -> ALWAYS
            "OFF", "FALSE", "" -> OFF
            else -> OFF
        }
    }
}

/** 显式校验当前默认网络是否具备 Wi-Fi 传输类型（读不到或非 Wi-Fi 按 false 保守处理，防蜂窝流量误下载） */
fun isActiveNetworkWifi(context: Context): Boolean {
    val cm = context.getSystemService(ConnectivityManager::class.java) ?: return false
    return runCatching {
        val network = cm.activeNetwork ?: return@runCatching false
        cm.getNetworkCapabilities(network)?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true
    }
        .onFailure { Timber.w(it, "Failed to read active network Wi-Fi transport; treating as non-Wi-Fi") }
        .getOrDefault(false)
}
