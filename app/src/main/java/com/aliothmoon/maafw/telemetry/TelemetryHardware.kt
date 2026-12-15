package com.aliothmoon.maafw.telemetry

import android.app.ActivityManager
import android.content.Context
import android.os.Build

/** 基础硬件与系统摘要，供通道 2 `contexts.hardware` 与通道 1 `client` 元数据共用 */
internal object TelemetryHardware {

    internal data class HardwareMeta(
        val soc: String,
        val cpuCores: Int,
        val memoryTotalMb: Long?,
        val osApi: Int,
        val osVersion: String,
        val abi: String,
        val supportedAbis: String,
        val deviceModel: String,
    )

    fun collectMeta(context: Context?): HardwareMeta {
        val abis = runCatching { Build.SUPPORTED_ABIS?.filter { it.isNotBlank() }.orEmpty() }.getOrDefault(emptyList())
        val primaryAbi = abis.firstOrNull() ?: "unknown"
        val osVersion = runCatching { Build.VERSION.RELEASE.orEmpty() }.getOrDefault("")
        val manufacturer = runCatching { Build.MANUFACTURER.orEmpty() }.getOrDefault("")
        val model = runCatching { Build.MODEL.orEmpty() }.getOrDefault("")
        val deviceModel = "$manufacturer $model".trim().ifEmpty { "unknown" }
        return HardwareMeta(
            soc = cpu().ifBlank { "unknown" },
            cpuCores = Runtime.getRuntime().availableProcessors().coerceAtLeast(1),
            memoryTotalMb = context?.let(::memoryTotalMb),
            osApi = runCatching { Build.VERSION.SDK_INT }.getOrDefault(0),
            osVersion = osVersion,
            abi = primaryAbi,
            supportedAbis = abis.joinToString(","),
            deviceModel = deviceModel,
        )
    }

    fun collect(context: Context): Map<String, Any> = buildMap {
        val meta = collectMeta(context)
        put("cpu", meta.soc)
        put("cpu_cores", meta.cpuCores)
        meta.memoryTotalMb?.let { put("memory_total_mb", it) }
        put("os", "Android ${meta.osVersion} (API ${meta.osApi})")
        put("device", meta.deviceModel)
        put("abi", meta.supportedAbis)
    }

    private fun cpu(): String {
        val sdkInt = runCatching { Build.VERSION.SDK_INT }.getOrDefault(0)
        if (sdkInt >= Build.VERSION_CODES.S) {
            val soc = runCatching { "${Build.SOC_MANUFACTURER.orEmpty()} ${Build.SOC_MODEL.orEmpty()}".trim() }
                .getOrDefault("")
            if (soc.isNotBlank() && !soc.equals("unknown unknown", ignoreCase = true)) return soc
        }
        return runCatching { Build.HARDWARE.orEmpty() }.getOrDefault("")
    }

    private fun memoryTotalMb(context: Context): Long? = runCatching {
        val manager = context.getSystemService(ActivityManager::class.java) ?: return null
        val info = ActivityManager.MemoryInfo().also(manager::getMemoryInfo)
        info.totalMem / 1024 / 1024
    }.getOrNull()
}
