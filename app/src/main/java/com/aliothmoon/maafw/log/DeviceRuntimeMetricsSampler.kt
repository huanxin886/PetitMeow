package com.aliothmoon.maafw.log

import android.annotation.SuppressLint
import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.Build
import android.os.PowerManager
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import java.util.Locale

/**
 * 零轮询按需采样的设备运行态健康指标快照（供 [DeviceInfoCollector] 与遥测运行报告共用）。
 *
 * 任何未能观测到的字段均保持 `null`，绝不伪造 `0` 或兜底枚举。
 */
data class DeviceRuntimeMetricsSnapshot(
    val batteryPct: Int? = null,
    val charging: Boolean? = null,
    val batteryTempC: Float? = null,
    val thermalStatus: String? = null,
    val availMemMb: Long? = null,
    val lowMemory: Boolean? = null,
)

/**
 * 零后台轮询、按需单次读取设备电量、温控与可用内存指标。
 *
 * - 电量与电池温度单次读取系统 sticky [Intent.ACTION_BATTERY_CHANGED]，无轮询且无需额外权限；
 * - 电池温度缺失时复用 [LiveThermalStatusBus] 实时状态兜底；
 * - [PowerManager.getCurrentThermalStatus] 严格收口在 `Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q` 内，
 *   防止 API 28 设备触发 `NoSuchMethodError`；
 * - 每项读取均独立容错，绝不抛出异常中断日志导出或任务收口。
 */
object DeviceRuntimeMetricsSampler {

    private const val BYTES_PER_MIB = 1024L * 1024L
    private const val MAX_VALID_TEMP_TENTHS_C = 1500
    private const val MAX_VALID_TEMP_C = 150.0f

    fun computeBatteryPct(level: Int, scale: Int): Int? {
        if (level < 0 || scale <= 0) return null
        return ((level.toLong() * 100L) / scale.toLong()).toInt().coerceIn(0, 100)
    }

    fun parseCharging(status: Int, plugged: Int): Boolean? = when {
        status == BatteryManager.BATTERY_STATUS_CHARGING -> true
        plugged > 0 -> true
        status == BatteryManager.BATTERY_STATUS_FULL && plugged != 0 -> true
        status == BatteryManager.BATTERY_STATUS_DISCHARGING ||
            status == BatteryManager.BATTERY_STATUS_NOT_CHARGING ||
            plugged == 0 -> false
        else -> null
    }

    fun parseBatteryTempC(tenthsCelsius: Int): Float? {
        if (tenthsCelsius <= 0 || tenthsCelsius > MAX_VALID_TEMP_TENTHS_C) return null
        return tenthsCelsius / 10.0f
    }

    /** 将 Android Q+ [PowerManager] 热状态整型枚举映射为可读稳定标识；未知值返回 `null`。 */
    @SuppressLint("InlinedApi")
    fun mapThermalStatus(status: Int): String? = when (status) {
        PowerManager.THERMAL_STATUS_NONE -> "NONE"
        PowerManager.THERMAL_STATUS_LIGHT -> "LIGHT"
        PowerManager.THERMAL_STATUS_MODERATE -> "MODERATE"
        PowerManager.THERMAL_STATUS_SEVERE -> "SEVERE"
        PowerManager.THERMAL_STATUS_CRITICAL -> "CRITICAL"
        PowerManager.THERMAL_STATUS_EMERGENCY -> "EMERGENCY"
        PowerManager.THERMAL_STATUS_SHUTDOWN -> "SHUTDOWN"
        else -> null
    }

    /** 纯函数聚合原始传感器读数，便于纯 JVM 单测覆盖所有映射与缺失分支。 */
    fun resolveSnapshot(
        batteryLevel: Int? = null,
        batteryScale: Int? = null,
        batteryStatus: Int? = null,
        batteryPlugged: Int? = null,
        batteryTempTenthsC: Int? = null,
        liveThermalTempC: Float? = null,
        thermalStatusCode: Int? = null,
        availMemBytes: Long? = null,
        totalMemBytes: Long? = null,
        lowMemory: Boolean? = null,
    ): DeviceRuntimeMetricsSnapshot {
        val batteryPct = if (batteryLevel != null && batteryScale != null) {
            computeBatteryPct(batteryLevel, batteryScale)
        } else {
            null
        }
        val charging = if (batteryStatus != null || batteryPlugged != null) {
            parseCharging(batteryStatus ?: -1, batteryPlugged ?: -1)
        } else {
            null
        }
        val stickyTempC = batteryTempTenthsC?.let(::parseBatteryTempC)
        val busTempC = liveThermalTempC?.takeIf { it.isFinite() && it > 0f && it <= MAX_VALID_TEMP_C }
        val batteryTempC = stickyTempC ?: busTempC
        val thermalStatus = thermalStatusCode?.let(::mapThermalStatus)
        val hasMemoryReading = (totalMemBytes != null && totalMemBytes > 0L) ||
            (availMemBytes != null && availMemBytes > 0L)
        val availMemMb = if (hasMemoryReading && availMemBytes != null && availMemBytes >= 0L) {
            availMemBytes / BYTES_PER_MIB
        } else {
            null
        }
        val effectiveLowMemory = if (hasMemoryReading || lowMemory == true) lowMemory else null
        return DeviceRuntimeMetricsSnapshot(
            batteryPct = batteryPct,
            charging = charging,
            batteryTempC = batteryTempC,
            thermalStatus = thermalStatus,
            availMemMb = availMemMb,
            lowMemory = effectiveLowMemory,
        )
    }

    /** 格式化电量摘要（例如 `82% (charging, 36.5C)`）；无任何可观测字段时返回 `null`。 */
    fun formatBatterySummary(snapshot: DeviceRuntimeMetricsSnapshot): String? {
        val details = buildList {
            snapshot.charging?.let { add(if (it) "charging" else "discharging") }
            snapshot.batteryTempC?.takeIf { it.isFinite() && it > 0f }?.let { temp ->
                add("%.1fC".format(Locale.US, temp))
            }
        }
        val pct = snapshot.batteryPct
        return when {
            pct != null && details.isNotEmpty() -> "$pct% (${details.joinToString(", ")})"
            pct != null -> "$pct%"
            details.isNotEmpty() -> details.joinToString(", ")
            else -> null
        }
    }

    /** 格式化温控摘要（例如 `MODERATE (41.2C)`）；无任何可观测字段时返回 `null`。 */
    fun formatThermalSummary(snapshot: DeviceRuntimeMetricsSnapshot): String? {
        val status = snapshot.thermalStatus?.takeIf(String::isNotBlank)
        val temp = snapshot.batteryTempC?.takeIf { it.isFinite() && it > 0f }
            ?.let { "%.1fC".format(Locale.US, it) }
        return when {
            status != null && temp != null -> "$status ($temp)"
            status != null -> status
            temp != null -> temp
            else -> null
        }
    }

    /** 单次按需采集设备运行态指标；任意系统服务异常均降级为对应字段 `null`，绝不抛异常。 */
    fun sample(context: Context): DeviceRuntimeMetricsSnapshot {
        val batteryIntent = runCatching {
            context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull()

        val batteryLevel = batteryIntent?.let {
            runCatching { it.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) }.getOrNull()
        }
        val batteryScale = batteryIntent?.let {
            runCatching { it.getIntExtra(BatteryManager.EXTRA_SCALE, -1) }.getOrNull()
        }
        val batteryStatus = batteryIntent?.let {
            runCatching { it.getIntExtra(BatteryManager.EXTRA_STATUS, -1) }.getOrNull()
        }
        val batteryPlugged = batteryIntent?.let {
            runCatching { it.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1) }.getOrNull()
        }
        val batteryTempTenths = batteryIntent?.let {
            runCatching { it.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1) }.getOrNull()
        }

        val liveThermalTempC = runCatching {
            LiveThermalStatusBus.state.value.temperatureCelsius
        }.getOrNull()

        val thermalStatusCode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            runCatching {
                val pm = context.getSystemService(Context.POWER_SERVICE) as? PowerManager
                pm?.currentThermalStatus
            }.getOrNull()
        } else {
            null
        }

        val memInfo = runCatching {
            val am = context.getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager
                ?: return@runCatching null
            ActivityManager.MemoryInfo().also { am.getMemoryInfo(it) }
        }.getOrNull()

        return resolveSnapshot(
            batteryLevel = batteryLevel,
            batteryScale = batteryScale,
            batteryStatus = batteryStatus,
            batteryPlugged = batteryPlugged,
            batteryTempTenthsC = batteryTempTenths,
            liveThermalTempC = liveThermalTempC,
            thermalStatusCode = thermalStatusCode,
            availMemBytes = memInfo?.availMem,
            totalMemBytes = memInfo?.totalMem,
            lowMemory = memInfo?.lowMemory,
        )
    }
}
